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

// Matches share the source PUBLISH, but the packet ID, options and DUP
// state belong to each individual delivery.
typedef struct {
	nni_list_node node;
	nni_time      sent_at;
	uint32_t      subid;
	uint16_t      id;
	uint16_t      cache_id;
	uint16_t      cache_refs; // deliveries using this ID's cache row
	uint8_t       qos;
	bool          retain;
	bool          active;
} ws_delivery;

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
	uint8_t         txaio_cmd; // The stream consumes the message before completion.
	nni_aio        *rxaio;
	nni_aio        *qsaio;
	nni_msg        *tmp_msg; // unconsumed WebSocket bytes
	nni_lmq         recvlmq; // complete MQTT packets from one batch
	uint16_t        qrecv_quota;
	nni_id_map      recv_qos2; // inbound IDs awaiting PUBREL
	nni_id_map      deliveries;
	nni_list        order;    // session deliveries in publication order
	nni_list        unmatched; // inherited rows awaiting a subscription
	ws_delivery    *pending;  // first delivery outside this connection's window
	bool            cache_loaded;
	uint16_t        inflight;
	uint16_t        refunds;   // slots released by the current ACK write
	bool            ack_busy;
	bool            rx_busy;
	int             rx_error;
	nni_atomic_bool closed;
	reason_code     err_code;
	nni_reap_node   reap;
};

// Failed CONNECTs have no nni_pipe to own them. Finalization waits for
// both negotiation AIOs, so run it outside their callbacks.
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
	int         rv = conn_handler(nni_msg_body(msg), cp, nni_msg_len(msg));
	if (rv != 0) {
		uint8_t reply[5];
		size_t  size;
		if (cp->pro_ver == MQTT_PROTOCOL_VERSION_v5 ||
		    (size = nni_mqtt_connack_refusal(reply, cp->pro_ver, rv)) == 0) {
			return PROTOCOL_ERROR;
		}
		nni_msg_clear(msg);
		if (nni_msg_append(msg, reply, size) != 0) {
			return SERVER_UNAVAILABLE;
		}
		// Release the accept AIO now. The send callback reaps this pipe
		// only after the version or client ID refusal has gone out.
		p->ep_aio  = NULL;
		p->tmp_msg = NULL;
		nni_aio_finish_error(aio, NNG_ECONNABORTED);
		nni_aio_set_msg(p->txaio, msg);
		nni_aio_set_timeout(p->txaio, 15000);
		nng_stream_send(p->ws, p->txaio);
		return MQTT_SUCCESS;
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

static bool
wstran_window_full(ws_pipe *p)
{
	return p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5 &&
	    p->inflight >= p->ws_param->rx_max;
}

static void
wstran_queue_delivery(ws_pipe *p, ws_delivery *d)
{
	nni_list_append(&p->order, d);
	if (p->pending == NULL) {
		p->pending = d;
	}
}

static void
wstran_requeue_unmatched(ws_pipe *p)
{
	ws_delivery *d;
	while ((d = nni_list_first(&p->unmatched)) != NULL) {
		nni_list_remove(&p->unmatched, d);
		wstran_queue_delivery(p, d);
	}
}

static int
wstran_track(ws_pipe *p, uint16_t id, ws_delivery **match)
{
	ws_delivery *d = NNI_ALLOC_STRUCT(d);
	int          rv;
	if (d == NULL) {
		return NNG_ENOMEM;
	}
	if ((rv = nni_id_set(&p->deliveries, id, d)) != 0) {
		NNI_FREE_STRUCT(d);
		return rv;
	}
	if (match != NULL) {
		*d = **match;
		*match = d;
	}
	d->id         = id;
	d->cache_id   = id;
	d->cache_refs = 1;
	wstran_queue_delivery(p, d);
	return 0;
}

static int
wstran_restore_id(void *arg, uint16_t id)
{
	ws_pipe *p = arg;

	// A previous attempt may have stopped after a partial allocation.
	if (id == 0 || nni_id_get(&p->deliveries, id) != NULL) {
		return 0;
	}
	// QoS zero marks an inherited row whose subscription is resolved
	// when the existing retry path fetches the publication.
	return wstran_track(p, id, NULL);
}

static int
wstran_load_cache(ws_pipe *p)
{
	if (!p->cache_loaded) {
		// The protocol installs the session DB after transport init.
		// Import just the IDs before the first QoS allocation or retry.
		int rv = nni_qos_db_foreach_id(p->conf->sqlite.enable,
		    p->npipe->nano_qos_db, p->npipe->p_id, wstran_restore_id, p);
		if (rv != 0) {
			return rv;
		}
		p->cache_loaded = true;
	}
	return 0;
}

static void
wstran_remove_publish(ws_pipe *p, ws_delivery *d, nni_msg *msg)
{
	uint16_t id = d->cache_id;

	if (p->pending == d) {
		p->pending = nni_list_next(&p->order, d);
	}
	if (d->active) {
		p->inflight--;
		d->active = false;
	}
	nni_list_remove(&p->order, d);
	// Offline SQLite matches share one row. Keep its ID reserved in
	// the map even if the corresponding delivery finishes first.
	if (d->id != id) {
		nni_id_remove(&p->deliveries, d->id);
		NNI_FREE_STRUCT(d);
		d = nni_id_get(&p->deliveries, id);
	}
	if (--d->cache_refs != 0) {
		nni_msg_free(msg); // owned SQLite lookup, if any
		return;
	}
	nni_id_remove(&p->deliveries, id);
	NNI_FREE_STRUCT(d);
	nni_qos_db_remove_delivery(p->conf->sqlite.enable,
	    p->npipe->nano_qos_db, p->npipe->p_id, id, msg);
}

static bool
wstran_expired(nni_msg *msg)
{
	uint32_t seconds;
	// Inspect the wire properties without attaching decoded data to a
	// shared source message. This also works for deserialized SQLite rows.
	return nni_msg_cmd_type(msg) == CMD_PUBLISH_V5 &&
	    nni_mqtt_msg_read_expiry(msg, &seconds) &&
	    nni_clock() > nni_msg_get_timestamp(msg) + (nni_time) seconds * 1000;
}

static bool
wstran_match(ws_pipe *p, nni_msg *msg, subinfo *info, char *topic, int tlen,
    uint8_t source, ws_delivery *d)
{
	if ((p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5 &&
	        info->no_local && p->npipe->p_id == nni_msg_get_pipe(msg)) ||
	    !topic_filtern(shared_filter_skip(info->topic), topic, tlen)) {
		return false;
	}
	d->qos    = source < info->qos ? source : info->qos;
	d->subid  = info->subid;
	d->retain = (*(uint8_t *) nni_msg_header(msg) & 1) &&
	    (info->rap || nni_mqtt_msg_get_sub_retain_bool(msg));
	return true;
}

static bool
wstran_bind_delivery(ws_pipe *p, ws_delivery *d, nni_msg *msg)
{
	uint16_t tlen;
	char    *topic  = nni_msg_get_pub_topic(msg, &tlen);
	uint8_t  source = nni_msg_get_pub_qos(msg);
	subinfo *info;

	// An inherited packet ID represents a single QoS delivery.
	NNI_LIST_FOREACH (p->npipe->subinfol, info) {
		if (info->qos && wstran_match(p, msg, info, topic, tlen, source, d)) {
			d->sent_at = nni_clock(); // retain the cache retry DUP flag
			return true;
		}
	}
	// A preset session may subscribe later. Skip this row until then
	// without delaying the next eligible packet by another timer tick.
	p->pending = nni_list_next(&p->order, d);
	nni_list_remove(&p->order, d);
	nni_list_append(&p->unmatched, d);
	return false;
}

// Return one owned reference in either cache mode. New deliveries have
// priority when there is room. Only retransmissions wait for the timer.
static nni_msg *
wstran_next_publish(ws_pipe *p, uint16_t *id)
{
	nni_pipe *pipe   = p->npipe;
	bool      sqlite = p->conf->sqlite.enable;
	void     *db     = pipe->nano_qos_db;
	nni_msg  *msg;

	if (wstran_load_cache(p) != 0) {
		return NULL;
	}
	for (;;) {
		ws_delivery *d = p->pending;
		bool         ready = d != NULL && !wstran_window_full(p);
		if (!ready) {
			d = nni_id_get(&p->deliveries, *id);
			if (d == NULL) {
				// The protocol advances the last retry ID by one.
				// Follow the list across gaps left by out-of-order ACKs.
				uint16_t prev = *id == 1 ? UINT16_MAX : *id - 1;
				d = nni_id_get(&p->deliveries, prev);
				if (d != NULL && d->active) {
					d = nni_list_next(&p->order, d);
				}
			}
			if (d == NULL || !d->active) {
				d = nni_list_first(&p->order);
			}
		}
		if (d == NULL || (!ready && (!d->active ||
		        nni_clock() - d->sent_at <
		            (nni_time) p->conf->qos_duration * 1250))) {
			return NULL;
		}
		*id = d->id;
		msg = nni_qos_db_get(sqlite, db, pipe->p_id, d->cache_id);
		if (msg == NULL) {
			// A bounded SQLite cache can evict older entries.
			wstran_remove_publish(p, d, NULL);
			continue;
		}
		msg = MQTT_DB_GET_MSG_POINTER(msg);
		// Expiry only applies before the first transmission. A session
		// handoff resets active, but keeps sent_at for unacknowledged IDs.
		if (!d->active && d->sent_at == 0 && wstran_expired(msg)) {
			wstran_remove_publish(p, d, msg);
			continue;
		}
		if (d->qos == 0 && !wstran_bind_delivery(p, d, msg)) {
			if (sqlite) {
				nni_msg_free(msg);
			}
			continue;
		}
		if (!sqlite) {
			nni_msg_clone(msg);
		}
		return msg;
	}
}

// Only a matching terminal ACK releases a slot. The protocol schedules
// the next send through its normal batch-resend or timer path.
static bool
wstran_publish_acked(ws_pipe *p, uint8_t cmd, uint16_t id)
{
	ws_delivery *d = nni_id_get(&p->deliveries, id);

	if (d == NULL || !d->active ||
	    cmd != (d->qos == 1 ? CMD_PUBACK : CMD_PUBCOMP)) {
		return false;
	}
	wstran_remove_publish(p, d, NULL);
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
	case CMD_SUBSCRIBE:
		if (nmq_subinfo_decode(msg, p->npipe->subinfol, ver) < 0) {
			return PROTOCOL_ERROR;
		}
		wstran_requeue_unmatched(p);
		return MQTT_SUCCESS;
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

		if (avail == 0) {
			break;
		}
		uint8_t cmd = *buf & 0xf0;
		// Reject a second handshake before releasing any buffered replies,
		// even if only its first byte arrived in this WebSocket message.
		if (p->ep_aio == NULL) {
			switch (cmd) {
			case CMD_CONNECT:
				return PROTOCOL_ERROR;
			case CMD_CONNACK:
				// Match the TCP and TLS brokers for a client CONNACK.
				return MALFORMED_PACKET;
			}
		}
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
			if (cmd != CMD_CONNECT || size != avail) {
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
		nni_msg_set_cmd_type(msg, cmd);
		nni_msg_set_conn_param(msg, p->ws_param);
		if ((rv = wstran_packet(p, msg, acks, &deliver)) != 0) {
			nni_msg_free(msg);
			if ((cmd == CMD_SUBSCRIBE || cmd == CMD_UNSUBSCRIBE) &&
			    !nni_lmq_empty(&p->recvlmq)) {
				// Deliver the valid prefix in order. No packet after the
				// rejected filter may modify this session's QoS state.
				nni_msg_free(p->tmp_msg);
				p->tmp_msg = NULL;
				p->rx_error = rv;
				break;
			}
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
		if (p->ack_busy || p->rx_busy) {
			return;
		}
		if (p->rx_error != 0) {
			wstran_recv_error(p, p->rx_error);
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
		if (p->rx_error == 0 && (p->tmp_msg == NULL ||
		        (acks == NULL && nni_lmq_empty(&p->recvlmq)))) {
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
	if (p->npipe == NULL) {
		nni_mtx_unlock(&p->mtx);
		nni_reap(&ws_pipe_reap_list, p);
		return;
	}
	if (p->err_code != MQTT_SUCCESS) {
		rv = p->err_code;
	} else if (rv == 0 && p->txaio_cmd == CMD_DISCONNECT) {
		// Match TCP and TLS: close via the protocol after the write.
		rv = NNG_ECLOSED;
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
	size_t len      = nni_msg_len(msg);
	if (len > SIZE_MAX - buffered ||
	    (p->ep_aio != NULL && len + buffered > p->conf->max_packet_size)) {
		rv = PACKET_TOO_LARGE;
		goto done;
	}
	if (p->tmp_msg == NULL) {
		p->tmp_msg = msg;
		msg = NULL;
	} else if (buffered + len <= nni_msg_capacity(p->tmp_msg)) {
		// Reuse tail space only. Growing a trimmed message would keep
		// all previously consumed packets as headroom.
		if (nni_msg_append(p->tmp_msg, nni_msg_body(msg), len) != 0) {
			rv = SERVER_UNAVAILABLE;
		}
	} else {
		// Copy only live bytes. Grow geometrically for a single packet
		// split over many small WebSocket messages.
		nni_msg *joined;
		size_t   cap = buffered + len;
		if (cap > PTRDIFF_MAX) {
			rv = PACKET_TOO_LARGE;
			goto done;
		}
		if (len < buffered && buffered <= PTRDIFF_MAX / 2) {
			cap = 2 * buffered;
		}
		if (nni_msg_alloc(&joined, cap) != 0) {
			rv = SERVER_UNAVAILABLE;
			goto done;
		}
		uint8_t *body = nni_msg_body(joined);
		memcpy(body, nni_msg_body(p->tmp_msg), buffered);
		memcpy(body + buffered, nni_msg_body(msg), len);
		nni_msg_chop(joined, cap - buffered - len);
		nni_msg_free(p->tmp_msg);
		p->tmp_msg = joined;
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

// The broker-wide SQLite limit counts rows. Charge an offline session
// once per publication, even when several subscriptions match.
static int
wstran_cache_publish(ws_pipe *p, nni_msg *msg, ws_delivery **match,
    ws_delivery **offline_row)
{
	nni_pipe    *pipe   = p->npipe;
	bool         sqlite = p->conf->sqlite.enable;
	void        *db     = pipe->nano_qos_db;
	uint16_t     id = 0;
	int          rv;

	if (db == NULL) {
		return NNG_ECLOSED;
	}
	if ((rv = wstran_load_cache(p)) != 0) {
		return rv;
	}
	// The delivery map now covers all rows, including inherited IDs.
	for (unsigned i = 0; id == 0 && i < UINT16_MAX; i++) {
		uint16_t pid = nni_pipe_inc_packetid(pipe);
		if (nni_id_get(&p->deliveries, pid) == NULL) {
			id = pid;
		}
	}
	if (id == 0) {
		return NNG_ENOSPC;
	}
	if ((rv = wstran_track(p, id, match)) != 0) {
		return rv;
	}
	if (offline_row != NULL && *offline_row != NULL) {
		(*match)->cache_id = (*offline_row)->id;
		(*offline_row)->cache_refs++;
	} else {
		nni_msg_clone(msg);
		nni_qos_db_set(sqlite, db, pipe->p_id, id, msg);
		nni_qos_db_remove_oldest(
		    sqlite, db, p->conf->sqlite.disk_cache_size);
		if (offline_row != NULL) {
			*offline_row = *match;
		}
	}
	return 0;
}

// All matches share the topic and payload slices of the source PUBLISH.
typedef struct {
	nni_msg     *msg;
	size_t       prefix;
	uint8_t     *tail;
	size_t       tail_len;
	uint32_t     props;
	ws_delivery *offline_row;
} ws_publish;

static int
wstran_publish_one(ws_pipe *p, ws_publish *pub, ws_delivery *delivery,
    bool offline, nni_msg **out)
{
	bool     v5    = p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5;
	uint8_t  qos   = delivery->qos;
	uint32_t subid = v5 ? delivery->subid : 0;
	size_t   extra = subid ? 1 + byte_number_for_variable_length(subid) : 0;
	size_t   len   = pub->prefix + (qos ? 2 : 0) + pub->tail_len;
	int      rv;

	if (v5) {
		len += byte_number_for_variable_length(pub->props + extra) + extra;
	}
	size_t size = 1 + byte_number_for_variable_length(len) + len;
	if (len > NANO_MAX_PACKET_SIZE ||
	    (!offline && v5 && size > p->ws_param->max_packet_size)) {
		// A smaller limit on reconnect must not block later deliveries.
		if (delivery->id != 0) {
			wstran_remove_publish(p, delivery, NULL);
		}
		return 0;
	}
	if (qos && !nni_list_node_active(&delivery->node)) {
		ws_delivery **row = offline && p->conf->sqlite.enable
		    ? &pub->offline_row : NULL;
		if ((rv = wstran_cache_publish(p, pub->msg, &delivery, row)) != 0) {
			return rv;
		}
	}
	if (offline || (qos && !delivery->active &&
	        (delivery != p->pending || wstran_window_full(p)))) {
		return 0;
	}

	uint8_t *dst = wstran_append_packet(out, size);
	if (dst == NULL) {
		return NNG_ENOMEM;
	}
	// The first transmission of a deferred delivery is not a duplicate.
	*dst++ = CMD_PUBLISH | (qos << 1) | delivery->retain |
	    (delivery->sent_at != 0 ? 0x08 : 0);
	dst += put_var_integer(dst, len);
	memcpy(dst, nni_msg_body(pub->msg), pub->prefix);
	dst += pub->prefix;
	if (qos) {
		if (!delivery->active) {
			p->pending       = nni_list_next(&p->order, delivery);
			delivery->active = true;
			p->inflight++;
		}
		delivery->sent_at = nni_clock();
		NNI_PUT16(dst, delivery->id);
		dst += 2;
	}
	if (v5) {
		dst += put_var_integer(dst, pub->props + extra);
		if (subid) {
			*dst++ = SUBSCRIPTION_IDENTIFIER;
			dst += put_var_integer(dst, subid);
		}
	}
	memcpy(dst, pub->tail, pub->tail_len);
	return 0;
}

static int
wstran_publish(ws_pipe *p, nni_msg *msg, uint16_t retry, bool offline,
    nni_msg **out)
{
	uint8_t   *body   = nni_msg_body(msg);
	uint8_t    source = nni_msg_get_pub_qos(msg);
	uint16_t   tlen;
	char      *topic  = nni_msg_get_pub_topic(msg, &tlen);
	ws_publish pub    = { .msg = msg, .prefix = 2 + tlen };
	size_t     offset = pub.prefix + (source ? 2 : 0);
	subinfo   *info;

	if (offset > nni_msg_len(msg)) {
		return NNG_EPROTO;
	}
	struct pos_buf tail = { body + offset, body + nni_msg_len(msg) };
	if (nni_msg_cmd_type(msg) == CMD_PUBLISH_V5) {
		if (read_variable_integer(&tail, &pub.props) != 0 ||
		    pub.props > (size_t) (tail.endpos - tail.curpos)) {
			return NNG_EPROTO;
		}
		if (p->ws_param->pro_ver != MQTT_PROTOCOL_VERSION_v5) {
			tail.curpos += pub.props;
		}
	}
	pub.tail     = tail.curpos;
	pub.tail_len = tail.endpos - tail.curpos;

	// A retry belongs to exactly one delivery, even after a resubscribe.
	if (retry != 0) {
		ws_delivery *saved = nni_id_get(&p->deliveries, retry);
		// An ACK can race the interval between GET_QOS_RESEND and send.
		if (saved == NULL || !nni_list_node_active(&saved->node)) {
			return 0;
		}
		return wstran_publish_one(p, &pub, saved, offline, out);
	}
	NNI_LIST_FOREACH (p->npipe->subinfol, info) {
		ws_delivery delivery = { 0 };
		if (!wstran_match(p, msg, info, topic, tlen, source, &delivery)) {
			continue;
		}
		int rv = wstran_publish_one(p, &pub, &delivery, offline, out);
		if (rv != 0) {
			return rv;
		}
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
	p->txaio_cmd = nni_msg_cmd_type(msg);
	if (p->txaio_cmd == CMD_CONNACK &&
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

	p->npipe = pipe;
	nni_pipe_set_conn_param(pipe, p->ws_param);
	if ((pipe->subinfol = nni_zalloc(sizeof(nni_list))) == NULL) {
		return (NNG_ENOMEM);
	}
	NNI_LIST_INIT(pipe->subinfol, struct subinfo, node);

	nni_id_map_init(&p->recv_qos2, 1, UINT16_MAX, false);
	nni_id_map_init(&p->deliveries, 1, UINT16_MAX, false);
	NNI_LIST_INIT(&p->order, ws_delivery, node);
	NNI_LIST_INIT(&p->unmatched, ws_delivery, node);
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
	// A shared row can outlive the first delivery in the order list.
	uint32_t cursor = 0;
	void    *entry;
	while (nni_id_visit(&p->deliveries, NULL, &entry, &cursor)) {
		NNI_FREE_STRUCT((ws_delivery *) entry);
	}
	nni_id_map_fini(&p->deliveries);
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
		nni_mqtt_subinfo_clear(p->npipe->subinfol);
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
	nni_pipe *npipe, *cpipe;
	ws_pipe  *p = arg;

	cpipe = p->npipe;                  // current (old) pipe
	npipe = (nni_pipe *) cpipe->tpipe; // target pipe
	nni_mtx_lock(&p->mtx);
	if (npipe == NULL || cpipe->subinfol == NULL || npipe->subinfol == NULL) {
		nni_mtx_unlock(&p->mtx);
		return NNG_ECLOSED;
	}
	nni_mqtt_subinfo_move(&npipe->subinfol, &cpipe->subinfol);

	// replace nano_qos_db and pid with old one.
	npipe->packet_id = cpipe->packet_id;
	npipe->nano_qos_db = cpipe->nano_qos_db;
	if (npipe->p_tran_ops.p_peer == wstran_pipe_peer) {
		// Preserve delivery identities and order. The new connection
		// starts with its own Receive Maximum and no occupied slots.
		ws_pipe *next = npipe->p_tran_data;
		next->deliveries = p->deliveries;
		next->cache_loaded = p->cache_loaded;
		nni_id_map_init(&p->deliveries, 1, UINT16_MAX, false);
		wstran_requeue_unmatched(p);
		while (!nni_list_empty(&p->order)) {
			ws_delivery *d = nni_list_first(&p->order);
			d->active = false;
			nni_list_remove(&p->order, d);
			nni_list_append(&next->order, d);
		}
		next->pending = nni_list_first(&next->order);
		p->pending = NULL;
	}

	nni_atomic_set_bool(&p->closed, true);
	// set event of old pipe to false and discard it.
	nni_atomic_swap_bool(&cpipe->cache, false);
	cpipe->nano_qos_db = NULL;
	nni_mtx_unlock(&p->mtx);
	return 0;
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
		nmq_req *req = buf;
		nni_mtx_lock(&p->mtx);
		req->msg = wstran_next_publish(p, &req->packet_id);
		req->transport_sets_dup = true;
		nni_mtx_unlock(&p->mtx);
		return req->msg == NULL ? NNG_ENOENT : 0;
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
