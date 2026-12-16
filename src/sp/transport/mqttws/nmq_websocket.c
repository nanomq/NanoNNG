//
// Copyright 2025 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// MQTT broker transport over WebSocket.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>

#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "supplemental/websocket/websocket.h"

#include "nng/transport/mqttws/nmq_websocket.h"
#include "nng/protocol/mqtt/mqtt.h"
#include "nng/protocol/mqtt/mqtt_parser.h"

#include "nng/supplemental/tls/tls.h"
#include "nng/supplemental/nanolib/mqtt_db.h"
#include "nng/supplemental/nanolib/conf.h"
#include "supplemental/mqtt/mqtt_qos_db_api.h"
#include "supplemental/mqtt/mqtt_msg.h"

typedef struct ws_listener ws_listener;
typedef struct ws_pipe     ws_pipe;

static void wstran_pipe_fini(void *);

struct ws_listener {
	uint16_t             peer;
	conf                *conf;
	nni_list             aios;
	nni_mtx              mtx;
	nni_aio             *accaio;
	nng_stream_listener *listener;
	bool                 started;
};

struct ws_pipe {
	nni_mtx         mtx;
	uint16_t        peer;
	conf           *conf;
	nni_pipe       *npipe;
	conn_param     *ws_param;
	nng_stream     *ws;
	nni_aio        *ep_aio;
	nni_aio        *user_txaio;
	nni_aio        *user_rxaio;
	nni_aio        *txaio;
	nni_aio        *rxaio;
	nni_aio        *qsaio;
	nni_msg        *tmp_msg; // unconsumed WebSocket bytes
	nni_lmq         recvlmq; // complete MQTT packets from one batch
	uint16_t        qrecv_quota;
	nni_id_map      recv_qos2; // inbound IDs awaiting PUBREL
	nni_id_map      sent_qos;  // outbound IDs occupying the peer's receive window
	uint16_t        refunds;   // slots released by the current ACK write
	bool            ack_busy;
	bool            rx_busy;
	int             rx_error;
	nni_atomic_bool closed;
	reason_code     err_code;
	nni_reap_node   reap;
};

// Failed CONNECTs have no nni_pipe to own them. Finalization waits for
// rxaio, so it must run outside the receive callback.
static nni_reap_list ws_pipe_reap_list = {
	.rl_offset = offsetof(ws_pipe, reap),
	.rl_func   = wstran_pipe_fini,
};

static int
wstran_connect(ws_pipe *p)
{
	nni_msg *msg = p->tmp_msg;
	nni_aio *aio = p->ep_aio;

	if (conn_param_alloc(&p->ws_param) != 0) {
		return SERVER_UNAVAILABLE;
	}
	conn_param *cp = p->ws_param;
	if (conn_handler(nni_msg_body(msg), cp, nni_msg_len(msg)) != 0) {
		return PROTOCOL_ERROR;
	}
	if (cp->pro_ver == MQTT_PROTOCOL_VERSION_v5 && cp->properties == NULL &&
	    (cp->properties = property_alloc()) == NULL) {
		return SERVER_UNAVAILABLE;
	}
	if (cp->max_packet_size == 0) {
		cp->max_packet_size = p->conf->client_max_packet_size;
	}
	conn_param_clone(cp);
	nni_msg_free(msg);
	p->tmp_msg = NULL;
	p->ep_aio  = NULL; // The listener may reuse it as soon as we finish.
	nni_aio_set_output(aio, 0, p);
	nni_aio_finish(aio, 0, 0);
	return MQTT_SUCCESS;
}

// Only the ACK that removes a cached delivery should advance batch resend.
static bool
wstran_publish_acked(ws_pipe *p, uint8_t cmd, uint16_t id)
{
	nni_pipe *pipe   = p->npipe;
	bool      sqlite = p->conf->sqlite.enable;
	void     *db     = pipe->nano_qos_db;
	nni_msg  *msg;

	uintptr_t expected = (uintptr_t) nni_id_get(&p->sent_qos, id);
	if (expected != 0) {
		if (expected != cmd) {
			return false;
		}
		nni_id_remove(&p->sent_qos, id);
	}
	if ((msg = nni_qos_db_get(sqlite, db, pipe->p_id, id)) == NULL) {
		return false;
	}
	nni_qos_db_remove_msg(sqlite, db, msg);
	nni_qos_db_remove(sqlite, db, pipe->p_id, id);
	return true;
}

// Reserve a complete MQTT packet in a WebSocket message. Grow geometrically
// when a batch contains many small packets.
static uint8_t *
wstran_append_packet(nni_msg **batch, size_t size)
{
	if (*batch == NULL) {
		return nni_msg_alloc(batch, size) == 0
		    ? nni_msg_body(*batch) : NULL;
	}
	size_t pos = nni_msg_len(*batch);
	size_t cap = nni_msg_capacity(*batch);
	if (pos + size > cap && pos + size < 2 * cap) {
		(void) nni_msg_reserve(*batch, 2 * cap);
	}
	if (nni_msg_append(*batch, NULL, size) != 0) {
		return NULL;
	}
	return (uint8_t *) nni_msg_body(*batch) + pos;
}

static int
wstran_packet(ws_pipe *p, nni_msg *msg, nni_msg **acks, bool *deliver)
{
	uint8_t   ver = p->ws_param->pro_ver;
	bool      v5  = ver == MQTT_PROTOCOL_VERSION_v5;
	uint8_t   cmd = nni_msg_cmd_type(msg);
	uint8_t   reply, reason = 0;
	uint16_t  id;
	property *prop = NULL;
	size_t    len = 2; // Most replies contain only the packet ID.

	switch (cmd) {
	case CMD_CONNECT:
	case CMD_CONNACK:
		return PROTOCOL_ERROR;
	case CMD_SUBSCRIBE:
		return nmq_subinfo_decode(msg, p->npipe->subinfol, ver) < 0
		    ? PROTOCOL_ERROR : MQTT_SUCCESS;
	case CMD_UNSUBSCRIBE:
		return nmq_unsubinfo_decode(msg, p->npipe->subinfol, ver) < 0
		    ? PROTOCOL_ERROR : MQTT_SUCCESS;
	case CMD_PUBLISH: {
		uint8_t qos = nni_msg_get_pub_qos(msg);
		nni_msg_set_timestamp(msg, nng_clock());
		if (qos == 0) {
			return nni_msg_len(msg) == 0 ? MALFORMED_PACKET : MQTT_SUCCESS;
		}
		if (qos > 2 || (id = nni_msg_get_pub_pid(msg)) == 0) {
			return PROTOCOL_ERROR;
		}
		reply = qos == 1 ? CMD_PUBACK : CMD_PUBREC;
		if (!v5) {
			break;
		}
		if (qos == 2 && nni_id_get(&p->recv_qos2, id) != NULL) {
			*deliver = false;
			break;
		}
		if (p->qrecv_quota == 0) {
			return RECEIVE_MAXIMUM_EXCEEDED;
		}
		if (qos == 2 && nni_id_set(&p->recv_qos2, id, p) != 0) {
			return SERVER_UNAVAILABLE;
		}
		p->qrecv_quota--;
		if (qos == 1) {
			p->refunds++;
		}
		break;
	}
	case CMD_PUBACK:
	case CMD_PUBCOMP:
	case CMD_PUBREC:
	case CMD_PUBREL:
		if ((cmd == CMD_PUBREL &&
		        *(uint8_t *) nni_msg_header(msg) != (CMD_PUBREL | 0x02)) ||
		    nni_mqtt_pubres_decode(msg, &id, &reason, &prop, ver) != 0) {
			return PROTOCOL_ERROR;
		}
		if (cmd == CMD_PUBACK || cmd == CMD_PUBCOMP) {
			property_free(prop);
			*deliver = wstran_publish_acked(p, cmd, id);
			return MQTT_SUCCESS;
		}
		reply = cmd == CMD_PUBREC ? CMD_PUBREL : CMD_PUBCOMP;
		// Claim once in receive order, even if the ID is reused before
		// the queued PUBCOMP is written.
		if (v5 && cmd == CMD_PUBREL &&
		    nni_id_remove(&p->recv_qos2, id) == 0) {
			p->refunds++;
		}
		// All four PUB responses share the same variable header.
		if (v5 && (reason != 0 || prop != NULL)) {
			len = nni_msg_len(msg);
		}
		property_free(prop);
		break;
	default:
		return MQTT_SUCCESS;
	}

	uint8_t *dst = wstran_append_packet(
	    acks, 1 + byte_number_for_variable_length(len) + len);
	if (dst == NULL) {
		return SERVER_UNAVAILABLE;
	}
	*dst++ = reply == CMD_PUBREL ? reply | 0x02 : reply;
	dst += put_var_integer(dst, len);
	if (len == 2) {
		NNI_PUT16(dst, id);
	} else {
		memcpy(dst, nni_msg_body(msg), len);
	}
	return MQTT_SUCCESS;
}

// A partial MQTT header or body stays in tmp_msg across WebSocket messages.
static int
wstran_split(ws_pipe *p, nni_msg **acks)
{
	// One immediate delivery plus a window of buffered packets.
	size_t count = 0;
	while (p->tmp_msg != NULL && count <= NANO_MAX_QOS_PACKET) {
		uint8_t *buf   = nni_msg_body(p->tmp_msg);
		size_t   avail = nni_msg_len(p->tmp_msg);
		nni_msg *msg;
		uint32_t len;
		uint8_t  used;
		bool     deliver = true;
		int      rv;

		if (avail < 2) {
			break;
		}
		rv = mqtt_get_remaining_length(buf, avail - 1, &len, &used);
		if (rv == MQTT_ERR_PAYLOAD_SIZE) {
			break;
		}
		if (rv != MQTT_SUCCESS) {
			return MALFORMED_PACKET;
		}
		size_t hlen = 1 + used;
		size_t size = hlen + len;
		if (size > p->conf->max_packet_size) {
			return PACKET_TOO_LARGE;
		}
		if (size > avail) {
			break;
		}
		if (p->ep_aio != NULL) {
			if ((*buf & 0xf0) != CMD_CONNECT || size != avail) {
				return MALFORMED_PACKET;
			}
			return wstran_connect(p);
		}

		// Reuse a single packet's buffer, including a reassembled packet.
		if (size == avail) {
			msg = p->tmp_msg;
			p->tmp_msg = NULL;
			nni_msg_trim(msg, hlen);
		} else {
			if (nni_msg_alloc(&msg, len) != 0) {
				return SERVER_UNAVAILABLE;
			}
			memcpy(nni_msg_body(msg), buf + hlen, len);
			nni_msg_trim(p->tmp_msg, size);
		}
		nni_msg_header_append(msg, buf, hlen);
		nni_msg_set_cmd_type(msg, *buf & 0xf0);
		nni_msg_set_conn_param(msg, p->ws_param);
		if ((rv = wstran_packet(p, msg, acks, &deliver)) != 0) {
			nni_msg_free(msg);
			return rv;
		}
		// Filtered terminal ACKs leave no work to resume the batch.
		if (deliver || *acks != NULL) {
			count++;
		}
		if (!deliver) {
			nni_msg_free(msg);
			continue;
		}
		if (nni_lmq_full(&p->recvlmq) &&
		    nni_lmq_resize(&p->recvlmq,
		        2 * nni_lmq_cap(&p->recvlmq)) != 0) {
			nni_msg_free(msg);
			return SERVER_UNAVAILABLE;
		}
		nni_lmq_put(&p->recvlmq, msg);
	}
	return 0;
}

static void
wstran_recv_error(ws_pipe *p, int rv)
{
	nni_aio *aio = p->user_rxaio;

	p->user_rxaio = NULL;
	nni_msg_free(p->tmp_msg);
	p->tmp_msg = NULL;
	nni_lmq_flush(&p->recvlmq);
	nni_aio_set_msg(aio, NULL);
	nni_aio_finish_error(aio, rv);
}

// Drain the current batch while its ACKs are being written. Only start
// another batch once the previous write has completed.
static void
wstran_pipe_recv_start(ws_pipe *p, int rv)
{
	nni_aio *aio = p->user_rxaio;
	nni_msg *msg, *acks = NULL;

	if (rv != 0 || nni_atomic_get_bool(&p->closed)) {
		wstran_recv_error(p, rv != 0 ? rv : NNG_ECLOSED);
		return;
	}
	if (nni_lmq_empty(&p->recvlmq)) {
		if (p->rx_error != 0) {
			wstran_recv_error(p, p->rx_error);
			return;
		}
		if (p->ack_busy || p->rx_busy) {
			return;
		}
		if ((rv = wstran_split(p, &acks)) != 0) {
			p->refunds = 0;
			nni_msg_free(acks);
			wstran_recv_error(p, rv);
			return;
		}
		// Arm the read before replying. The peer may close immediately
		// after the ACK, while the protocol is draining this batch.
		if (p->tmp_msg == NULL || (acks == NULL && nni_lmq_empty(&p->recvlmq))) {
			p->rx_busy = true;
			nng_stream_recv(p->ws, p->rxaio);
		}
		if (acks != NULL) {
			p->ack_busy = true;
			nni_aio_set_msg(p->qsaio, acks);
			nng_stream_send(p->ws, p->qsaio);
		}
	} else if (p->user_txaio != NULL) {
		// Pace buffered deliveries against protocol writes. A large
		// batch can otherwise fill the protocol's reply queue.
		return;
	}
	if (nni_lmq_get(&p->recvlmq, &msg) == 0) {
		p->user_rxaio = NULL;
		nni_aio_set_msg(aio, msg);
		nni_aio_finish(aio, 0, nni_msg_len(msg));
	}
}

static void
wstran_pipe_send_cb(void *arg)
{
	ws_pipe *p = arg;
	nni_aio *aio;
	int      rv = nni_aio_result(p->txaio);

	nni_mtx_lock(&p->mtx);
	aio = p->user_txaio;
	p->user_txaio = NULL;
	if (rv != 0) {
		nni_msg_free(nni_aio_get_msg(p->txaio));
		nni_aio_set_msg(p->txaio, NULL);
	}
	if (p->err_code != MQTT_SUCCESS) {
		rv = p->err_code;
	}
	if (aio != NULL) {
		nni_aio_finish(aio, rv, 0);
	}
	if (p->user_rxaio != NULL && !nni_lmq_empty(&p->recvlmq)) {
		wstran_pipe_recv_start(p, rv);
	}
	nni_mtx_unlock(&p->mtx);
}

static void
wstran_pipe_qos_send_cb(void *arg)
{
	ws_pipe *p  = arg;
	int      rv = nni_aio_result(p->qsaio);

	nni_mtx_lock(&p->mtx);
	p->ack_busy = false;
	if (rv == 0) {
		// The stream already consumed the ACK buffer.
		p->qrecv_quota += p->refunds;
	} else {
		nni_msg_free(nni_aio_get_msg(p->qsaio));
		nni_aio_set_msg(p->qsaio, NULL);
		nni_atomic_set_bool(&p->closed, true);
		nng_stream_close(p->ws);
	}
	p->refunds = 0;
	if (p->user_rxaio != NULL && nni_lmq_empty(&p->recvlmq)) {
		wstran_pipe_recv_start(p, rv);
	}
	nni_mtx_unlock(&p->mtx);
}

static void
wstran_pipe_recv_cb(void *arg)
{
	ws_pipe *p = arg;
	nni_msg *msg = nni_aio_get_msg(p->rxaio);
	int      rv = nni_aio_result(p->rxaio);
	bool     orphan = false;

	nni_aio_set_msg(p->rxaio, NULL);
	nni_mtx_lock(&p->mtx);
	if (rv != 0) {
		goto done;
	}
	// CONNECT must be the only packet during negotiation.
	size_t buffered = p->tmp_msg == NULL ? 0 : nni_msg_len(p->tmp_msg);
	if (p->ep_aio != NULL &&
	    nni_msg_len(msg) > p->conf->max_packet_size - buffered) {
		rv = PACKET_TOO_LARGE;
		goto done;
	}
	if (p->tmp_msg == NULL) {
		p->tmp_msg = msg;
		msg = NULL;
	} else if (nni_msg_append(p->tmp_msg, nni_msg_body(msg),
	               nni_msg_len(msg)) != 0) {
		rv = SERVER_UNAVAILABLE;
	}
done:
	if (p->ep_aio != NULL) {
		if (rv != 0 || wstran_split(p, NULL) != 0) {
			nni_aio_finish_error(p->ep_aio, NNG_ECONNABORTED);
			orphan = true;
		} else if (p->ep_aio != NULL) {
			nng_stream_recv(p->ws, p->rxaio);
		}
	} else {
		p->rx_busy = false;
		p->rx_error = rv;
		if (p->user_rxaio != NULL && nni_lmq_empty(&p->recvlmq)) {
			wstran_pipe_recv_start(p, rv);
		}
	}
	nni_mtx_unlock(&p->mtx);
	nni_msg_free(msg);
	if (orphan) {
		nni_reap(&ws_pipe_reap_list, p);
	}
}

static void
wstran_pipe_recv_cancel(nni_aio *aio, void *arg, int rv)
{
	ws_pipe *p = arg;

	nni_mtx_lock(&p->mtx);
	if (p->user_rxaio == aio) {
		p->user_rxaio = NULL;
		// A prefetched frame belongs to the pipe, even if this user
		// receive is canceled.
		nni_aio_finish_error(aio, rv);
	}
	nni_mtx_unlock(&p->mtx);
}

static void
wstran_pipe_recv(void *arg, nni_aio *aio)
{
	ws_pipe *p = arg;
	int      rv;

	if (nni_aio_begin(aio) != 0) {
		return;
	}
	nni_mtx_lock(&p->mtx);
	if ((rv = nni_aio_schedule(aio, wstran_pipe_recv_cancel, p)) != 0) {
		nni_aio_finish_error(aio, rv);
	} else {
		p->user_rxaio = aio;
		wstran_pipe_recv_start(p, 0);
	}
	nni_mtx_unlock(&p->mtx);
}

static void
wstran_pipe_send_cancel(nni_aio *aio, void *arg, int rv)
{
	ws_pipe *p = arg;

	nni_mtx_lock(&p->mtx);
	if (p->user_txaio == aio) {
		p->user_txaio = NULL;
		nni_aio_abort(p->txaio, rv);
		nni_aio_finish_error(aio, rv);
	}
	nni_mtx_unlock(&p->mtx);
}

// The retry cache holds one copy of the source PUBLISH, even when several
// subscriptions match. Each QoS delivery still occupies its own window slot.
static void
wstran_cache_publish(ws_pipe *p, nni_msg *msg, uint16_t id)
{
	bool     sqlite = p->conf->sqlite.enable;
	void    *db     = p->npipe->nano_qos_db;
	uint32_t pipe   = p->npipe->p_id;
	nni_msg *old;

	if (db == NULL) {
		return;
	}
	if ((old = nni_qos_db_get(sqlite, db, pipe, id)) != NULL) {
		nni_qos_db_remove_msg(sqlite, db, old);
	}
	nni_msg_clone(msg);
	nni_qos_db_set(sqlite, db, pipe, id, msg);
	nni_qos_db_remove_oldest(sqlite, db, p->conf->sqlite.disk_cache_size);
}

static uint16_t
wstran_publish_id(ws_pipe *p, uint16_t id, uint8_t qos)
{
	uintptr_t ack = qos == 1 ? CMD_PUBACK : CMD_PUBCOMP;

	if (p->ws_param->pro_ver != MQTT_PROTOCOL_VERSION_v5) {
		return id != 0 ? id : nni_pipe_inc_packetid(p->npipe);
	}
	if (id != 0) {
		uintptr_t expected = (uintptr_t) nni_id_get(&p->sent_qos, id);
		if (expected != 0) {
			return expected == ack ? id : 0;
		}
	}
	if (nni_id_count(&p->sent_qos) >= p->ws_param->rx_max) {
		return 0;
	}
	if (id == 0) {
		do {
			id = nni_pipe_inc_packetid(p->npipe);
		} while (nni_id_get(&p->sent_qos, id) != NULL);
	}
	return nni_id_set(&p->sent_qos, id, (void *) ack) == 0 ? id : 0;
}

// A WebSocket message can contain several matching deliveries. Share the
// topic and payload slices between MQTT versions and write each packet once.
static int
wstran_publish(ws_pipe *p, nni_msg *msg, uint16_t retry, bool offline,
    nni_msg **out)
{
	bool      v5     = p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5;
	bool      saved  = retry != 0;
	uint8_t  *body   = nni_msg_body(msg);
	uint8_t   flags  = *(uint8_t *) nni_msg_header(msg);
	uint8_t   source = nni_msg_get_pub_qos(msg);
	uint32_t  props  = 0;
	int       tlen;
	char     *topic  = nni_msg_get_pub_topic(msg, &tlen);
	size_t    prefix = 2 + tlen;
	size_t    offset = prefix + (source ? 2 : 0);
	subinfo  *info;

	if (offset > nni_msg_len(msg)) {
		return NNG_EPROTO;
	}
	struct pos_buf tail = { body + offset, body + nni_msg_len(msg) };
	if (nni_msg_cmd_type(msg) == CMD_PUBLISH_V5) {
		if (read_variable_integer(&tail, &props) != 0 ||
		    props > (size_t) (tail.endpos - tail.curpos)) {
			return NNG_EPROTO;
		}
		if (!v5) {
			tail.curpos += props;
		}
	}
	size_t tail_len = tail.endpos - tail.curpos;

	NNI_LIST_FOREACH (p->npipe->subinfol, info) {
		uint8_t  qos = source < info->qos ? source : info->qos;
		uint16_t id  = 0;

		if ((v5 && info->no_local &&
		        p->npipe->p_id == nni_msg_get_pipe(msg)) ||
		    !topic_filtern(shared_filter_skip(info->topic), topic, tlen)) {
			continue;
		}
		if (offline) {
			if (qos != 0) {
				wstran_cache_publish(p, msg,
				    nni_pipe_inc_packetid(p->npipe));
				break;
			}
			continue;
		}

		// Insert the subscription ID before the original v5 properties.
		uint32_t subid = v5 ? info->subid : 0;
		size_t   extra = subid
		    ? 1 + byte_number_for_variable_length(subid) : 0;
		size_t   len = prefix + (qos ? 2 : 0) + tail_len;
		if (v5) {
			len += byte_number_for_variable_length(props + extra) + extra;
		}
		size_t size = 1 + byte_number_for_variable_length(len) + len;
		if (len > NANO_MAX_PACKET_SIZE ||
		    (v5 && size > p->ws_param->max_packet_size)) {
			continue;
		}
		if (qos != 0) {
			if ((id = wstran_publish_id(p, retry, qos)) == 0) {
				continue;
			}
			if (!saved) {
				wstran_cache_publish(p, msg, id);
				saved = true;
			}
		}

		uint8_t *dst = wstran_append_packet(out, size);
		if (dst == NULL) {
			return NNG_ENOMEM;
		}
		// Preserve the PUBLISH type and retain bit. DUP belongs to this hop.
		*dst = (flags & 0xf1) | (qos << 1);
		if (qos && retry) {
			*dst |= 0x08;
		}
		if (!info->rap && !nni_mqtt_msg_get_sub_retain_bool(msg)) {
			*dst &= ~0x01;
		}
		dst++;
		dst += put_var_integer(dst, len);
		memcpy(dst, body, prefix);
		dst += prefix;
		if (qos) {
			NNI_PUT16(dst, id);
			dst += 2;
		}
		if (v5) {
			dst += put_var_integer(dst, props + extra);
			if (subid) {
				*dst++ = SUBSCRIPTION_IDENTIFIER;
				dst += put_var_integer(dst, subid);
			}
		}
		memcpy(dst, tail.curpos, tail_len);
	}
	return 0;
}

static void
wstran_pipe_send(void *arg, nni_aio *aio)
{
	ws_pipe *p   = arg;
	nni_msg *msg = nni_aio_get_msg(aio);
	int      rv;

	if (nni_aio_begin(aio) != 0) {
		nni_aio_set_msg(aio, NULL);
		nni_msg_free(msg);
		return;
	}
	nni_mtx_lock(&p->mtx);
	if (nni_atomic_get_bool(&p->closed) || msg == NULL) {
		rv = NNG_ECLOSED;
		goto done;
	}
	bool offline = nni_atomic_get_bool(&p->npipe->cache);
	if (nni_msg_get_type(msg) == CMD_PUBLISH) {
		uint16_t retry =
		    (uint16_t) (uintptr_t) nni_aio_get_prov_data(aio);
		nni_msg *out = NULL;

		rv = wstran_publish(p, msg, retry, offline, &out);
		if (rv != 0) {
			nni_msg_free(out);
			goto done;
		}
		nni_msg_free(msg);
		nni_aio_set_msg(aio, out);
		msg = out;
	}
	if (offline || msg == NULL) {
		nni_msg_free(msg);
		nni_aio_set_msg(aio, NULL);
		rv = 0;
		goto done;
	}
	if ((rv = nni_aio_schedule(aio, wstran_pipe_send_cancel, p)) != 0) {
		goto done;
	}
	if (nni_msg_cmd_type(msg) == CMD_CONNACK &&
	    ((uint8_t *) nni_msg_header(msg))[3] != 0) {
		nni_atomic_set_bool(&p->closed, true);
		p->err_code = NOT_AUTHORIZED;
	}
	p->user_txaio = aio;
	nni_aio_set_msg(aio, NULL);
	nni_aio_set_msg(p->txaio, msg);
	nng_stream_send(p->ws, p->txaio);
	nni_mtx_unlock(&p->mtx);
	return;

done:
	nni_mtx_unlock(&p->mtx);
	nni_aio_finish(aio, rv, 0);
}

static void
wstran_pipe_stop(void *arg)
{
	ws_pipe *p = arg;

	nni_aio_stop(p->rxaio);
	nni_aio_stop(p->txaio);
	nni_aio_stop(p->qsaio);
}

static int
wstran_pipe_init(void *arg, nni_pipe *pipe)
{
	ws_pipe *p   = arg;
	char    *cid = (char *) conn_param_get_clientid(p->ws_param);
	uint32_t key = nanomq_siphash_32(
	    cid, conn_param_get_clientid_len(p->ws_param), NULL);

	p->npipe = pipe;
	nni_pipe_set_conn_param(pipe, p->ws_param);
	(void) nni_pipe_set_pid(pipe, key);
	if ((pipe->subinfol = nni_zalloc(sizeof(nni_list))) == NULL) {
		return (NNG_ENOMEM);
	}
	NNI_LIST_INIT(pipe->subinfol, struct subinfo, node);

	nni_id_map_init(&p->recv_qos2, 1, UINT16_MAX, false);
	nni_id_map_init(&p->sent_qos, 1, UINT16_MAX, false);
	if (!p->conf->sqlite.enable && pipe->nano_qos_db == NULL) {
		nni_qos_db_init_id_hash(pipe->nano_qos_db);
	}

	return (0);
}

static void
wstran_pipe_fini(void *arg)
{
	ws_pipe *p = arg;
	nni_mtx_lock(&p->mtx);
	nni_msg_free(p->tmp_msg);
	// must free nano_qos_db in fini for safety
	if (p->npipe != NULL && !p->conf->sqlite.enable &&
	    p->npipe->nano_qos_db != NULL) {
		void *nano_qos_db = p->npipe->nano_qos_db;
		nni_qos_db_remove_all_msg(
		    false, nano_qos_db, tran_close_unack_msg_cb);
		nni_qos_db_fini_id_hash(nano_qos_db);
		p->npipe->nano_qos_db = NULL;
	}
	if (p->ws_param) {
		conn_param_free(p->ws_param);
		p->ws_param = NULL;
	}
	nni_mtx_unlock(&p->mtx);

	nng_stream_free(p->ws);
	nni_aio_free(p->rxaio);
	nni_aio_free(p->txaio);
	nni_aio_free(p->qsaio);
	nni_mtx_fini(&p->mtx);
	nni_id_map_fini(&p->recv_qos2);
	nni_id_map_fini(&p->sent_qos);
	nni_lmq_fini(&p->recvlmq);
	log_trace(" ************ wstran_pipe_fini [%p] ************ ", p);
	NNI_FREE_STRUCT(p);
}

static void
wstran_pipe_close(void *arg)
{
	ws_pipe *p = arg;
	if (nni_atomic_get_bool(&p->npipe->cache)) {
		nng_stream_close(p->ws);
		return;
	}
	nni_atomic_set_bool(&p->closed, true);
	nni_mtx_lock(&p->mtx);
	if (p->npipe->subinfol != NULL) {
		while (!nni_list_empty(p->npipe->subinfol)) {
			subinfo *s = nni_list_last(p->npipe->subinfol);
			nni_list_remove(p->npipe->subinfol, s);
			if (s->topic != NULL) {
				nng_free(s->topic, strlen(s->topic) + 1);
			}
			nng_free(s, sizeof(*s));
		}
		nni_free(p->npipe->subinfol, sizeof(nni_list));
		p->npipe->subinfol = NULL;
	}

	nni_mtx_unlock(&p->mtx);
	nng_stream_close(p->ws);
	nni_aio_close(p->rxaio);
	nni_aio_close(p->txaio);
	nni_aio_close(p->qsaio);
}

static int
wstran_pipe_alloc(ws_pipe **pipep, void *ws)
{
	ws_pipe *p;
	int      rv;

	if ((p = NNI_ALLOC_STRUCT(p)) == NULL) {
		return (NNG_ENOMEM);
	}
	nni_mtx_init(&p->mtx);
	nni_atomic_init_bool(&p->closed);
	nni_lmq_init(&p->recvlmq, 2);

	// Initialize AIOs.
	if (((rv = nni_aio_alloc(&p->txaio, wstran_pipe_send_cb, p)) != 0) ||
	    ((rv = nni_aio_alloc(&p->qsaio, wstran_pipe_qos_send_cb, p)) != 0) ||
	    ((rv = nni_aio_alloc(&p->rxaio, wstran_pipe_recv_cb, p)) != 0)) {
		wstran_pipe_fini(p);
		return (rv);
	}
	p->ws = ws;

	*pipep = p;
	return (0);
}

// Customized NNG session/pipe peer API for MQTT Broker transport only.
static uint16_t
wstran_pipe_peer(void *arg)
{
	int rv = 0;
	subinfo  *info;
	nni_pipe *npipe, *cpipe;
	ws_pipe  *p = arg;

	cpipe = p->npipe;                  // current (old) pipe
	npipe = (nni_pipe *) cpipe->tpipe; // target pipe
	if (npipe == NULL) {
		return 2;
	}
	nni_mtx_lock(&p->mtx);
	if (cpipe->subinfol != NULL && npipe->subinfol != NULL) {
		NNI_LIST_FOREACH(cpipe->subinfol, info) {
			if (!info) {
				log_error("got error topic from subinfol!");
				break;
			}
			char           *topic;
			struct subinfo *sn = NULL;
			if ((sn = nng_zalloc(sizeof(struct subinfo))) == NULL) {
				nni_mtx_unlock(&p->mtx);
				return (1);
			}
			log_info("log_topic_info len: [%d] qos: [%d]", (int)strlen(info->topic), info->qos,
				strlen(info->topic));
			if ((topic = nng_zalloc(strlen(info->topic) + 1)) == NULL) {
				nng_free(sn, sizeof(struct subinfo));
				nni_mtx_unlock(&p->mtx);
				return (1);
			}
			memcpy(topic, info->topic, strlen(info->topic) + 1);
			log_info("copy topic len: [%d] qos: [%d]", (int)strlen(topic), sn->qos);
			sn->topic           = topic;
			sn->qos             = info->qos;
			sn->subid           = info->subid;
			sn->no_local        = info->no_local;
			sn->rap             = info->rap;
			sn->retain_handling = info->retain_handling;
			NNI_LIST_NODE_INIT(&sn->node);
			nni_list_append(npipe->subinfol, sn);
		}
	} else {
		rv = 2;
	}

	// replace nano_qos_db and pid with old one.
	npipe->packet_id = cpipe->packet_id;
	npipe->nano_qos_db = cpipe->nano_qos_db;

	nni_atomic_set_bool(&p->closed, true);
	// set event of old pipe to false and discard it.
	nni_atomic_swap_bool(&cpipe->cache, false);
	cpipe->nano_qos_db = NULL;
	nni_mtx_unlock(&p->mtx);
	return rv;
}

static int
ws_listener_bind(void *arg)
{
	ws_listener *l = arg;
	int          rv;

	if ((rv = nng_stream_listener_listen(l->listener)) == 0) {
		l->started = true;
	}
	return (rv);
}

static void
ws_listener_cancel(nni_aio *aio, void *arg, int rv)
{
	ws_listener *l = arg;

	nni_mtx_lock(&l->mtx);
	if (nni_aio_list_active(aio)) {
		nni_aio_list_remove(aio);
		nni_aio_finish_error(aio, rv);
	}
	nni_mtx_unlock(&l->mtx);
}

static void
wstran_listener_accept(void *arg, nni_aio *aio)
{
	ws_listener *l = arg;
	int          rv;

	// We already bound, so we just need to look for an available
	// pipe (created by the handler), and match it.
	// Otherwise we stick the AIO in the accept list.
	if (nni_aio_begin(aio) != 0) {
		return;
	}
	nni_mtx_lock(&l->mtx);
	if ((rv = nni_aio_schedule(aio, ws_listener_cancel, l)) != 0) {
		nni_mtx_unlock(&l->mtx);
		nni_aio_finish_error(aio, rv);
		return;
	}
	nni_list_append(&l->aios, aio);
	if (aio == nni_list_first(&l->aios)) {
		nng_stream_listener_accept(l->listener, l->accaio);
	}
	nni_mtx_unlock(&l->mtx);
}

static const nni_option ws_pipe_options[] = {
	// terminate list
	{
	    .o_name = NULL,
	}
};
static int
wstran_pipe_getopt(void *arg, const char *name, void *buf, size_t *szp, nni_type t)
{
	ws_pipe *p = arg;
	int      rv;

	if (strcmp(name, NMQ_OPT_MQTT_GET_QOS_RESEND) == 0) {
		if (buf == NULL || szp == NULL || *szp < sizeof(nmq_req)) {
			return NNG_EINVAL;
		}
		nmq_req *req = (nmq_req *)buf;
		nni_msg *msg = NULL;
		uint16_t pid = req->packet_id;
		bool is_sqlite = false;

		nni_mtx_lock(&p->mtx);
		is_sqlite = p->conf->sqlite.enable;
		uint32_t qos_duration = p->conf->qos_duration;
		while (1) {
			msg = nni_qos_db_get_one(is_sqlite,
			    p->npipe->nano_qos_db, p->npipe->p_id, &pid);

			if (msg == NULL) {
				break;
			}

			// sqlite's get_one returns a QoS-tagged pointer; strip the
			// tag before any nni_msg use (broker rows carry tag 0 today,
			// but the invariant should not depend on that)
			msg = MQTT_DB_GET_MSG_POINTER(msg);

			nni_msg       *rmsg = msg;
			property      *prop = NULL;
			property_data *data = NULL;

			if (p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
				if (nni_msg_get_proto_data(rmsg) != NULL)
					prop = nni_mqtt_msg_get_publish_property(rmsg);
			}
			if (prop) {
				data = property_get_value(prop, MESSAGE_EXPIRY_INTERVAL);
			}
			nni_time ntime = nni_clock();
			nni_time mtime = nni_msg_get_timestamp(rmsg);
			if (data && ntime > mtime + (nni_time)((uint64_t)data->p_value.u32 * 1000)) {
				log_info("QoS msg id %u of pipe %u expired!", pid, p->npipe->p_id);
				nni_qos_db_remove_msg(is_sqlite, p->npipe->nano_qos_db, rmsg);
				nni_qos_db_remove(is_sqlite, p->npipe->nano_qos_db, p->npipe->p_id, pid);
				// sqlite get_one returns a solely-owned deserialized
				// msg; free it on the expired path like the sibling
				// branch below does, otherwise it leaks
				if (is_sqlite) {
					nni_msg_free(rmsg);
				}
				continue;
			} else if ((ntime - mtime) >= (long unsigned) qos_duration * 1250) {
				if (!is_sqlite) {
					nni_msg_clone(msg);
				}
				req->msg = msg;
				req->packet_id = pid;
				nni_mtx_unlock(&p->mtx);
				return 0;
			} else {
				if (is_sqlite) {
					nni_msg_free(msg);
				}
				break;
			}
		}
		nni_mtx_unlock(&p->mtx);
		return NNG_ENOENT;
	}

	if ((rv = nni_stream_get(p->ws, name, buf, szp, t)) == NNG_ENOTSUP) {
		rv = nni_getopt(ws_pipe_options, name, p, buf, szp, t);
	}
	return (rv);
}

static nni_sp_pipe_ops ws_pipe_ops = {
	.p_init   = wstran_pipe_init,
	.p_fini   = wstran_pipe_fini,
	.p_stop   = wstran_pipe_stop,
	.p_send   = wstran_pipe_send,
	.p_recv   = wstran_pipe_recv,
	.p_close  = wstran_pipe_close,
	.p_peer   = wstran_pipe_peer,
	.p_getopt = wstran_pipe_getopt,
};

static void
wstran_listener_fini(void *arg)
{
	ws_listener *l = arg;

	nni_aio_stop(l->accaio);
	nng_stream_listener_free(l->listener);
	nni_aio_free(l->accaio);
	nni_mtx_fini(&l->mtx);
	NNI_FREE_STRUCT(l);
}

static void
wstran_listener_close(void *arg)
{
	ws_listener *l = arg;

	nni_aio_close(l->accaio);
	nng_stream_listener_close(l->listener);
}

static void
ws_pipe_start(ws_pipe *pipe, nng_stream *conn, ws_listener *l)
{
	NNI_ARG_UNUSED(conn);
	ws_pipe *p = pipe;
	log_trace("ws_pipe_start!");
	p->qrecv_quota = NANO_MAX_QOS_PACKET;
	p->conf        = l->conf;
	nng_stream_recv(p->ws, p->rxaio);
}

static void
wstran_accept_cb(void *arg)
{
	ws_listener *l    = arg;
	nni_aio *    aaio = l->accaio;
	nni_aio *    uaio;
	int          rv;

	nni_mtx_lock(&l->mtx);
	uaio = nni_list_first(&l->aios);
	if ((rv = nni_aio_result(aaio)) != 0) {
		if (uaio != NULL) {
			nni_aio_list_remove(uaio);
			nni_aio_finish_error(uaio, rv);
		}
	} else {
		nng_stream *ws = nni_aio_get_output(aaio, 0);
		if (uaio != NULL) {
			ws_pipe *p;
			// Make a pipe
			nni_aio_list_remove(uaio);
			if ((rv = wstran_pipe_alloc(&p, ws)) != 0) {
				nng_stream_free(ws);
				nni_aio_finish_error(uaio, rv);
			} else {
				p->peer = l->peer;
				p->ep_aio = uaio;
				ws_pipe_start(p, p->ws, l);
			}
		} else {
			nng_stream_free(ws);
		}
	}

	if (!nni_list_empty(&l->aios)) {
		nng_stream_listener_accept(l->listener, aaio);
	}
	nni_mtx_unlock(&l->mtx);
}


// TODO proto name modify
static int
wstran_listener_init(void **lp, nng_url *url, nni_listener *listener)
{
	ws_listener *l;
	int          rv;
	nni_sock *   s = nni_listener_sock(listener);
	char         name[64];

	if ((l = NNI_ALLOC_STRUCT(l)) == NULL) {
		return (NNG_ENOMEM);
	}
	nni_mtx_init(&l->mtx);

	nni_aio_list_init(&l->aios);

	l->peer = nni_sock_peer_id(s);

	snprintf(name, sizeof(name), "mqtt");

	if (((rv = nni_ws_listener_alloc(&l->listener, url)) != 0) ||
	    ((rv = nni_aio_alloc(&l->accaio, wstran_accept_cb, l)) != 0) ||
	    ((rv = nng_stream_listener_set_bool(
	          l->listener, NNI_OPT_WS_MSGMODE, true)) != 0) ||
	    ((rv = nng_stream_listener_set_string(
	          l->listener, NNG_OPT_WS_PROTOCOL, name)) != 0)) {
		wstran_listener_fini(l);
		return (rv);
	}
	*lp = l;
	return (0);
}

static void
wstran_init(void)
{
}

static void
wstran_fini(void)
{
}

static int
wstran_ep_set_conf(void *arg, const void *v, size_t sz, nni_type t)
{
	ws_listener *l = arg;
	NNI_ARG_UNUSED(sz);
	NNI_ARG_UNUSED(t);
	nni_mtx_lock(&l->mtx);
	l->conf = (conf *) v;
	nni_mtx_unlock(&l->mtx);
	return 0;
}

static const nni_option wstran_ep_opts[] = {
	{
	    .o_name = NANO_CONF,
	    .o_set  = wstran_ep_set_conf,
	},
	// terminate list
	{
	    .o_name = NULL,
	},
};


static int
wstran_listener_get(
    void *arg, const char *name, void *buf, size_t *szp, nni_type t)
{
	ws_listener *l = arg;
	int          rv;

	rv = nni_stream_listener_get(l->listener, name, buf, szp, t);
	if (rv == NNG_ENOTSUP) {
		rv = nni_getopt(wstran_ep_opts, name, l, buf, szp, t);
	}
	return (rv);
}

static int
wstran_listener_set(
    void *arg, const char *name, const void *buf, size_t sz, nni_type t)
{
	ws_listener *l = arg;
	int          rv;

	rv = nni_stream_listener_set(l->listener, name, buf, sz, t);
	if (rv == NNG_ENOTSUP) {
		rv = nni_setopt(wstran_ep_opts, name, l, buf, sz, t);
	}
	return (rv);
}

static nni_sp_listener_ops ws_listener_ops = {
	.l_init   = wstran_listener_init,
	.l_fini   = wstran_listener_fini,
	.l_bind   = ws_listener_bind,
	.l_accept = wstran_listener_accept,
	.l_close  = wstran_listener_close,
	.l_setopt = wstran_listener_set,
	.l_getopt = wstran_listener_get,
};

static nni_sp_tran ws__tran = {
	.tran_scheme   = "nmq+ws",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran ws4__tran = {
	.tran_scheme   = "nmq+ws4",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran ws6__tran = {
	.tran_scheme   = "nmq+ws6",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran ws_tran = {
	.tran_scheme   = "nmq-ws",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran ws4_tran = {
	.tran_scheme   = "nmq-ws4",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran ws6_tran = {
	.tran_scheme   = "nmq-ws6",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

#ifndef NNG_ELIDE_DEPRECATED
int
nng_nmq_ws_register(void)
{
	return (nni_init());
}

int
nng_nmq_wss_register(void)
{
	return (nni_init());
}
#endif

void
nni_nmq_ws_register(void)
{
	nni_sp_tran_register(&ws_tran);
	nni_sp_tran_register(&ws4_tran);
	nni_sp_tran_register(&ws6_tran);
	nni_sp_tran_register(&ws__tran);
	nni_sp_tran_register(&ws4__tran);
	nni_sp_tran_register(&ws6__tran);
}

#ifdef NNG_TRANSPORT_WSS

static nni_sp_tran wss__tran = {
	.tran_scheme   = "nmq+wss",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran wss4__tran = {
	.tran_scheme   = "nmq+wss4",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran wss6__tran = {
	.tran_scheme   = "nmq+wss6",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran wss_tran = {
	.tran_scheme   = "nmq-wss",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran wss4_tran = {
	.tran_scheme   = "nmq-wss4",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

static nni_sp_tran wss6_tran = {
	.tran_scheme   = "nmq-wss6",
	.tran_dialer   = NULL,
	.tran_listener = &ws_listener_ops,
	.tran_pipe     = &ws_pipe_ops,
	.tran_init     = wstran_init,
	.tran_fini     = wstran_fini,
};

void
nni_nmq_wss_register(void)
{
	nni_sp_tran_register(&wss_tran);
	nni_sp_tran_register(&wss4_tran);
	nni_sp_tran_register(&wss6_tran);
	nni_sp_tran_register(&wss__tran);
	nni_sp_tran_register(&wss4__tran);
	nni_sp_tran_register(&wss6__tran);
}

#endif // NNG_TRANSPORT_WSS
