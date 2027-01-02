//
// Copyright 2025 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// MQTT over WebSocket dosen't enjoy same security fix and performance
// enhancement as tls/tcp. This could be brought down by malformed packets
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

static void wstran_pipe_send_start(ws_pipe *p);
static void wstran_pipe_fini(void *arg);

// Safe parser for MQTT Remaining Length (variable byte integer).
// `pos` is the offset where Remaining Length starts (usually 1).
// On success, returns 0. If more bytes are needed, sets *need_more = true and
// returns 0 without reading out-of-bounds. On malformed varint, returns NNG_EMSGSIZE.
static int
ws_parse_remaining_length(const uint8_t *buf, size_t avail, uint8_t *pos,
    uint64_t *len, bool *need_more)
{
	uint64_t result     = 0;
	uint32_t multiplier = 1;
	uint8_t  p          = *pos;

	*need_more = false;
	*len       = 0;

	// MQTT Remaining Length uses up to 4 bytes.
	for (int i = 0; i < 4; i++) {
		if ((size_t) p >= avail) {
			*need_more = true;
			return 0;
		}
		uint8_t encoded = buf[p++];
		result += (uint64_t) (encoded & 0x7f) * multiplier;
		if ((encoded & 0x80) == 0) {
			*pos = p;
			*len = result;
			return 0;
		}
		multiplier *= 128;
	}

	// More than 4 bytes means malformed Remaining Length.
	return NNG_EMSGSIZE;
}

struct ws_listener {
	uint16_t             peer; // remote protocol
	conf                *conf;
	char                *mount_point; // per-listener topic prefix, may be NULL
	int                  peer_cert_as_username; // conf_tls value
	nni_list             aios;
	nni_mtx              mtx;
	nni_aio             *accaio;
	nng_stream_listener *listener;
	bool                 started;
};

struct ws_pipe {
	nni_mtx     mtx;
	uint8_t     txlen[NANO_MIN_PACKET_LEN];
	uint8_t    *qos_buf; // msg trunk for qos & V4/V5 conversion
	uint16_t    peer;
	uint8_t     count;
	size_t      gotrxhead;
	size_t      qlength; // length of qos_buf
	size_t      wantrxhead;
	nni_lmq     recvlmq;
	nni_lmq     rslmq;	// Only for QoS msg ack cache
	conf       *conf;
	char       *mount_point; // borrowed from ws_listener->mount_point, may be NULL
	int         peer_cert_as_username; // copied from ws_listener
	nni_msg    *tmp_msg;	// Serving as recv buffer, convergence all msg from nng ws
	nni_aio    *user_txaio;
	nni_aio    *user_rxaio;
	nni_aio    *ep_aio;
	nni_aio    *txaio;
	nni_aio    *rxaio;
	nni_aio    *qsaio;
	uint8_t     txaio_cmd; // WS consumes the message before the callback
	uint8_t     qsaio_cmd; // type of the ack in flight on qsaio
	nni_pipe   *npipe;
	conn_param *ws_param;
	nng_stream *ws;
	// must be atomic
	nni_atomic_bool closed;
	// MQTT V5
	// Receive Maximum quota for inbound QoS 1/2 PUBLISH (MQTT v5).
	// Taken when one arrives, given back when its PUBACK/PUBCOMP is sent.
	uint16_t    qrecv_quota;
	uint32_t    qsend_quota;
	reason_code err_code; // work with closed flag
	// Deferred teardown for a pipe that died before nng took ownership.
	nni_reap_node reap;
};

// A connection that completes the WebSocket handshake and then goes away
// before a MQTT CONNECT arrives dies while p->ep_aio still points at the
// listener's accept aio -- i.e. before nng turned the ws_pipe into an
// nni_pipe.  The accept aio must be finished with NNG_ECONNABORTED so the
// listener keeps listening, but that error also means wstran_pipe_init()
// never runs and no one will ever call wstran_pipe_fini().  wstran_pipe_recv_cb
// reaps such an orphan pipe through this list instead: wstran_pipe_fini()
// waits on p->rxaio, which is the very aio whose callback would be running,
// so the free has to happen on the reaper thread.
static nni_reap_list ws_pipe_reap_list = {
	.rl_offset = offsetof(ws_pipe, reap),
	.rl_func   = wstran_pipe_fini,
};

static void wstran_pipe_close(void *arg);

static void
wstran_pipe_send_cb(void *arg)
{
	int rv;
	ws_pipe *p = arg;
	nni_aio *taio;
	nni_aio *uaio;

	nni_mtx_lock(&p->mtx);
	taio = p->txaio;
	uaio = p->user_txaio;
	rv   = nni_aio_result(taio);
	if (nni_aio_result(taio) != 0) {
		log_warn(" send aio error %s", nng_strerror(rv));
		nni_msg_free(nni_aio_get_msg(taio));
		nni_aio_set_msg(taio, NULL);
	}
	p->user_txaio = NULL;
	if (uaio != NULL) {
		if (nni_atomic_get_bool(&p->closed)){
			nni_msg_free(nni_aio_get_msg(taio));
			nni_aio_set_msg(taio, NULL);
			nni_aio_finish_error(uaio, p->err_code);
			nni_mtx_unlock(&p->mtx);
			return;
		}
		if (rv != 0) {
			nni_aio_finish_error(uaio, rv);
		} else if (p->txaio_cmd == CMD_DISCONNECT) {
			// Match TCP/TLS. Let the protocol close the pipe after sending.
			nni_aio_finish_error(uaio, NNG_ECLOSED);
		} else {
			nni_aio_finish(uaio, 0, 0);
		}
	} else if (p->npipe == NULL) {
		// A refusal is the only send before the pipe is handed off.
		nni_mtx_unlock(&p->mtx);
		nni_reap(&ws_pipe_reap_list, p);
		return;
	}
	nni_mtx_unlock(&p->mtx);
}

// Sends a broker-generated QoS ack (PUBACK/PUBREC/PUBREL/PUBCOMP) on qsaio.
// The WebSocket stream frees the msg once it is written, before
// wstran_pipe_qos_send_cb runs, so remember its type here.
// Caller holds p->mtx and has checked that qsaio is idle.
static void
wstran_pipe_qos_send(ws_pipe *p, nni_msg *qmsg)
{
	nni_iov iov[2];

	iov[0].iov_len = nni_msg_header_len(qmsg);
	iov[0].iov_buf = nni_msg_header(qmsg);
	iov[1].iov_len = nni_msg_len(qmsg);
	iov[1].iov_buf = nni_msg_body(qmsg);
	p->qsaio_cmd   = nni_msg_cmd_type(qmsg);
	nni_aio_set_msg(p->qsaio, qmsg);
	nni_aio_set_iov(p->qsaio, 2, iov);
	nng_stream_send(p->ws, p->qsaio);
}

static void
wstran_pipe_qos_send_cb(void *arg)
{
	int rv;
	nni_msg *qmsg;
	ws_pipe *p     = arg;
	nni_aio *qsaio = p->qsaio;

	rv = nni_aio_result(qsaio);
	if (rv != 0) {
		log_warn(" send aio error %s", nng_strerror(rv));
	}

	nni_mtx_lock(&p->mtx);
	// The ack ends an inbound QoS 1/2 flow: give its quota back. Use the
	// type recorded at send time, as the stream has already freed the msg.
	if (rv == 0 && p->ws_param != NULL &&
	    p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5 &&
	    (p->qsaio_cmd == CMD_PUBACK || p->qsaio_cmd == CMD_PUBCOMP) &&
	    p->qrecv_quota < NANO_MAX_QOS_PACKET) {
		p->qrecv_quota++;
	}
	p->qsaio_cmd = 0;
	if ((qmsg = nni_aio_get_msg(qsaio)) != NULL) {
		nni_aio_set_msg(qsaio, NULL);
		nni_msg_free(qmsg);
	}

	if (rv == 0 && nni_lmq_get(&p->rslmq, &qmsg) == 0) {
		wstran_pipe_qos_send(p, qmsg);
	} else if (p->txaio_cmd == CMD_DISCONNECT && p->user_txaio != NULL) {
		// Only a deferred DISCONNECT belongs to this callback. Its
		// message is still on the user AIO, and txaio has not started.
		if (rv == 0) {
			wstran_pipe_send_start(p);
		} else {
			nni_aio *aio = p->user_txaio;
			p->user_txaio = NULL;
			nni_aio_finish_error(aio, rv);
		}
	}
	nni_mtx_unlock(&p->mtx);
	return;
}

// Caller holds p->mtx. qsaio_cmd tracks the active ACK through its callback.
static void
wstran_pipe_submit_ack(ws_pipe *p, nni_msg *ack)
{
	if (p->txaio_cmd == CMD_DISCONNECT) {
		// A receive already in flight cannot extend the final ACK batch.
		nni_msg_free(ack);
		return;
	}
	if (p->qsaio_cmd == 0) {
		wstran_pipe_qos_send(p, ack);
		return;
	}
	if (nni_lmq_full(&p->rslmq)) {
		size_t cap = nni_lmq_cap(&p->rslmq);
		if (cap <= NANO_MAX_QOS_PACKET) {
			if (nni_lmq_resize(&p->rslmq, cap * 2) != 0) {
				log_warn("QoS Ack msg lost!");
				nni_msg_free(ack);
				return;
			}
		} else {
			nni_msg *old;
			(void) nni_lmq_get(&p->rslmq, &old);
			log_warn("QoS Ack msg lost!");
			nni_msg_free(old);
		}
	}
	if (nni_lmq_put(&p->rslmq, ack) != 0) {
		nni_msg_free(ack);
	}
}

static int
wstran_append_fragment(nni_msg **bufp, const void *data, size_t len)
{
	nni_msg *buf = *bufp;
	nni_msg *joined;
	size_t   buffered = nni_msg_len(buf);
	size_t   cap;
	int      rv;

	if (len > SIZE_MAX - buffered || buffered + len > PTRDIFF_MAX) {
		return NNG_EMSGSIZE;
	}
	// Growing a trimmed message would retain every consumed packet as
	// headroom. Only append in place when there is enough tail space.
	cap = buffered + len;
	if (cap <= nni_msg_capacity(buf)) {
		return nni_msg_append(buf, data, len);
	}

	// Copy only live bytes. Grow geometrically for a single packet
	// split over many small WebSocket messages.
	if (len < buffered && buffered <= PTRDIFF_MAX / 2) {
		cap = 2 * buffered;
	}
	if ((rv = nni_msg_alloc(&joined, cap)) != 0) {
		return rv;
	}
	uint8_t *body = nni_msg_body(joined);
	memcpy(body, nni_msg_body(buf), buffered);
	memcpy(body + buffered, data, len);
	nni_msg_chop(joined, cap - buffered - len);
	// wantrxhead can already be set for a fragmented CONNECT.
	nni_msg_set_cmd_type(joined, nni_msg_cmd_type(buf));
	nni_msg_free(buf);
	*bufp = joined;
	return 0;
}

#ifdef NNG_TEST_LIB
int
nni_mqttws_test_append(nni_msg **bufp, const void *data, size_t len)
{
	return wstran_append_fragment(bufp, data, len);
}
#endif

static void
wstran_pipe_recv_cb(void *arg)
{
	bool     need_more = false;
	bool     orphan    = false;
	ws_pipe *p = arg;
	int      rv = 0;
	uint8_t  pos = 1;
	uint8_t *ptr;
	uint64_t len = 0;
	nni_msg *smsg = NULL, *msg = NULL, *conn_msg = NULL;
	nni_msg **msg_vec = NULL;
	size_t    ack_count = 0;
	nni_aio *raio = p->rxaio;
	nni_aio *uaio = NULL;

	nni_mtx_lock(&p->mtx);
	p->err_code = MQTT_SUCCESS;
	// only sets uaio at first time
	if (p->user_rxaio != NULL) {
		uaio = p->user_rxaio;
	}
	// A local continuation has no new stream message.
	msg = nni_aio_get_msg(raio);
	nni_aio_set_msg(raio, NULL);
	if ((rv = nni_aio_result(raio)) != 0) {
		log_warn(" recv aio error %s", nng_strerror(rv));
		p->err_code = UNSPECIFIED_ERROR;
		goto reset;
	}
	if (nni_atomic_get_bool(&p->closed)) {
		rv = NNG_ECLOSED;
		goto reset;
	}
	if (msg != NULL) {
		// CONNECT is received alone. Bound its accumulated bytes before
		// growing tmp_msg, including when the fixed header is fragmented.
		if (p->ws_param == NULL) {
			size_t buffered = p->tmp_msg == NULL ? 0 :
			    nni_msg_len(p->tmp_msg);
			uint64_t max = p->conf->max_packet_size;
			if (buffered > max || nni_msg_len(msg) > max - buffered) {
				rv = NNG_EMSGSIZE;
				p->err_code = PACKET_TOO_LARGE;
				goto reset;
			}
		}
		if (p->tmp_msg == NULL) {
			p->tmp_msg = msg;
			msg = NULL;
		} else if ((rv = wstran_append_fragment(&p->tmp_msg,
		                nni_msg_body(msg), nni_msg_len(msg))) != 0) {
			p->err_code = rv == NNG_EMSGSIZE
			    ? PACKET_TOO_LARGE : SERVER_UNAVAILABLE;
			goto reset;
		}
	}
	p->gotrxhead = p->tmp_msg == NULL ? 0 : nni_msg_len(p->tmp_msg);
	if (p->gotrxhead == 0) {
		goto recv;
	}
	ptr = nni_msg_body(p->tmp_msg);

	if (p->wantrxhead == 0) {
		if (p->gotrxhead == 1) {
			goto recv;
		}
		pos = 1;
		need_more = false;
		len = 0;
		rv = ws_parse_remaining_length(ptr, p->gotrxhead, &pos, &len, &need_more);
		if (rv != 0) {
			p->err_code = MALFORMED_PACKET;
			goto reset;
		}
		if (need_more) {
			// continue to next byte of remaining length
			if (p->gotrxhead >= NNI_NANO_MAX_HEADER_SIZE) {
				// length error
				rv = NNG_EMSGSIZE;
				p->err_code = MALFORMED_PACKET;
				goto reset;
			}
			goto recv;
		}
		// Fixed header finished; sanity check size and overflow before storing.
		if (len > (uint64_t) SIZE_MAX - (size_t) pos) {
			rv = NNG_EMSGSIZE;
			p->err_code = PROTOCOL_ERROR;
			goto reset;
		}
		p->wantrxhead = (size_t) len + (size_t) pos;
		if (p->wantrxhead > p->conf->max_packet_size) {
			rv = NNG_EMSGSIZE;
			p->err_code = PACKET_TOO_LARGE;
			goto reset;
		}
		nni_msg_set_cmd_type(p->tmp_msg, *ptr & 0xf0);
	}
	if (p->wantrxhead > p->gotrxhead)
		goto recv;

	// Parse as many complete MQTT packets as possible from tmp_msg without
	// trusting Remaining Length blindly (prevents OOB reads).
	size_t  index    = 0;
	// Negotiation shall be processed alone
	if ((*ptr & 0xF0) == CMD_CONNECT) {
		if (p->ws_param != NULL) {
			p->err_code = PROTOCOL_ERROR;
			goto reset;
		}
		conn_msg = p->tmp_msg;
		p->tmp_msg = NULL;
		p->gotrxhead = 0;
		p->wantrxhead = 0;
		goto done;
	}

	// Reject non-CONNECT traffic before allocating a packet batch.
	if (p->ws_param == NULL || p->npipe == NULL) {
		p->err_code = MALFORMED_PACKET;
		goto reset;
	}
	// Reserve one direct delivery plus the available receive queue slots.
	const size_t recv_slots = 1 + nni_lmq_cap(&p->recvlmq) -
	    nni_lmq_len(&p->recvlmq);

	uint8_t *baseptr         = ptr;
	bool     pending_filters = false;
	// At least one msg is ready when we got here.
	while (index < p->gotrxhead) {
		size_t avail = p->gotrxhead - index;
		if (avail < 2) {
			// Need at least 1 byte fixed header + 1 byte Remaining Length.
			break;
		}
		uint8_t cmd          = baseptr[index] & 0xf0;
		bool    terminal_ack = cmd == CMD_PUBACK || cmd == CMD_PUBCOMP;
		if (terminal_ack && pending_filters) {
			// A rejected filter discards the rest of the frame. Leave
			// this ACK buffered until we know it can update the QoS DB.
			break;
		}
		pos = 1;
		need_more = false;
		len = 0;
		rv = ws_parse_remaining_length(baseptr + index, avail, &pos, &len, &need_more);
		if (rv != 0) {
			log_error("Malformed Remaining Length!");
			p->err_code = MALFORMED_PACKET;
			goto reset;
		}
		if (need_more) {
			// Wait for more bytes of Remaining Length.
			break;
		}
		if (len > (uint64_t) SIZE_MAX - (size_t) pos) {
			rv = NNG_EMSGSIZE;
			p->err_code = PROTOCOL_ERROR;
			goto reset;
		}
		size_t pkt_len = (size_t) len + (size_t) pos;
		if (pkt_len > p->conf->max_packet_size) {
			rv = NNG_EMSGSIZE;
			p->err_code = PACKET_TOO_LARGE;
			goto reset;
		}
		if (pkt_len > avail) {
			// Packet not fully received yet.
			break;
		}

		if (cvector_size(msg_vec) >= recv_slots) {
			// Leave this packet buffered until the receive queue drains.
			break;
		}

		// The split point and body length have already been validated.
		// Allocate the final body size and copy the packet just once.
		nni_msg *new;
		if ((rv = nni_msg_alloc(&new, (size_t) len)) != 0) {
			p->err_code = SERVER_UNAVAILABLE;
			goto reset;
		}
		p->count++;
		if ((rv = nni_msg_header_append(new, baseptr + index, pos)) != 0) {
			nni_msg_free(new);
			p->err_code = SERVER_UNAVAILABLE;
			goto reset;
		}
		memcpy(nni_msg_body(new), baseptr + index + pos, (size_t) len);
		nni_msg_set_cmd_type(new, cmd);
		nni_msg_set_conn_param(new, p->ws_param);
		// Filter terminal ACKs before they consume a reserved delivery slot.
		if (terminal_ack) {
			uint16_t packet_id;
			uint8_t reason_code;
			property *prop = NULL;
			if ((rv = nni_mqtt_pubres_decode(new, &packet_id,
			         &reason_code, &prop, p->ws_param->pro_ver)) !=
			    0) {
				log_warn(
				    "decode PUBACK or PUBCOMP variable header "
				    "failed!");
				p->err_code = PROTOCOL_ERROR;
				nni_msg_free(new);
				goto reset;
			}
			// MQTT V5 flow control
			if (p->ws_param->pro_ver == 5) {
				property_free(prop);
				p->qsend_quota++;
			}
			uint8_t *ptr = nni_msg_body(new);
			uint16_t ackid;
			NNI_GET16(ptr, ackid);
			nni_msg *qos_msg;
			if ((qos_msg = nni_qos_db_get(p->conf->sqlite.enable,
			         p->npipe->nano_qos_db, p->npipe->p_id, ackid)) != NULL) {
				nni_qos_db_remove_msg(p->conf->sqlite.enable,
				    p->npipe->nano_qos_db, qos_msg);
				nni_qos_db_remove(p->conf->sqlite.enable,
				    p->npipe->nano_qos_db, p->npipe->p_id, ackid);
			} else {
				log_warn("ACK failed! qos msg %d not found!", ackid);
				nni_msg_free(new);
				index += pkt_len;
				continue;
			}
		} else if (cmd == CMD_SUBSCRIBE || cmd == CMD_UNSUBSCRIBE) {
			pending_filters = true;
		}
		cvector_push_back(msg_vec, new);
		index += pkt_len;
	}

	// Keep unread bytes in place until the next fragment needs space.
	(void) nni_msg_trim(p->tmp_msg, index);
	p->gotrxhead = nni_msg_len(p->tmp_msg);
	p->wantrxhead = 0;
	if (p->gotrxhead == 0) {
		nni_msg_free(p->tmp_msg);
		p->tmp_msg = NULL;
	}
	goto done;
recv:
	nni_msg_free(msg);
	msg = NULL;
	nng_stream_recv(p->ws, raio);
	nni_mtx_unlock(&p->mtx);
	return;
done:
	nni_msg_free(msg);
	msg = NULL;
	if (uaio == NULL) {
		// Processing CONNECT
		uaio = p->ep_aio;
	}
	if (uaio == NULL) {
		log_warn("No AIO waitting, Application error!");
		p->err_code = SERVER_UNAVAILABLE;
		goto reset;
	}
	if (conn_msg != NULL && nni_msg_cmd_type(conn_msg) == CMD_CONNECT) {
		// end of nego
		if (p->ws_param == NULL) {
			if ((rv = conn_param_alloc(&p->ws_param)) != 0) {
				p->err_code = SERVER_UNAVAILABLE;
				goto reset;
			}
		}
		// CONNECT shall be sent & decode alone, or is a bug from Client
		rv = conn_handler(nni_msg_body(conn_msg), p->ws_param,
		    nni_msg_len(conn_msg));
		if (rv != 0) {
			nni_atomic_set_bool(&p->closed, true);
			p->err_code = PROTOCOL_ERROR;
			if (p->ep_aio == NULL ||
			    p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
				goto reset;
			}
			size_t size = nni_mqtt_connack_refusal(
			    p->txlen, p->ws_param->pro_ver, rv);
			nni_msg_clear(conn_msg);
			if (size == 0 ||
			    nni_msg_append(conn_msg, p->txlen, size) != 0) {
				goto reset;
			}
			// Resume accepting immediately. The send callback reaps
			// this orphan once the reused CONNECT buffer is sent.
			p->ep_aio = NULL;
			nni_aio_finish_error(uaio, NNG_ECONNABORTED);
			nni_aio_set_msg(p->txaio, conn_msg);
			nni_aio_set_timeout(p->txaio, 15000);
			nng_stream_send(p->ws, p->txaio);
			nni_mtx_unlock(&p->mtx);
			return;
		}
		log_trace("MQTT Clientid is %s", p->ws_param->clientid.body);
		conn_param_apply_mount_point(p->ws_param, p->mount_point);
		conn_param_clone(p->ws_param);
		if (p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
			p->qsend_quota = p->ws_param->rx_max;
			if (p->ws_param->properties == NULL) {
				p->ws_param->properties = property_alloc();
			}
		}
		if (p->ws_param->max_packet_size == 0) {
			// set default max packet size for client
			p->ws_param->max_packet_size =
			    p->conf->client_max_packet_size;
		}
		log_info("max_packet_size of %.*s is %d",
				p->ws_param->clientid.len, p->ws_param->clientid.body,
				p->ws_param->max_packet_size);
		nni_msg_free(conn_msg);
		conn_msg = NULL;
		nni_aio_set_output(uaio, 0, p);
		// pipe_start_cb send CONNACK
		nni_aio_finish(uaio, 0, 0);
		nni_mtx_unlock(&p->mtx);
		return;
	}
	// CONNECT shall always be first msg
	if (p->ws_param == NULL) {
		log_warn("Malformed Packet!");
		p->err_code = MALFORMED_PACKET;
		goto reset;
	}
	for (size_t i = 0; i < cvector_size(msg_vec); i++) {
		nni_msg  *vmsg = msg_vec[i];
		uint8_t   qos_pac;
		property *prop        = NULL;
		uint8_t   reason_code = 0;
		uint8_t   ack_cmd     = 0;
		uint16_t  packet_id   = 0;
		uint8_t   cmd         = nni_msg_cmd_type(vmsg);
		if (cmd == CMD_PUBLISH) {
			// timestamp at receipt, mirroring broker_tcp/broker_tls:
			// the qos db's retry age gate relies on it to age
			// stored msgs
			nni_msg_set_timestamp(vmsg, nng_clock());
			qos_pac = nni_msg_get_pub_qos(vmsg);
			if (qos_pac > 0) {
				// flow control, check rx_max
				// recv_quota as length of lmq
				if (p->ws_param->pro_ver == 5) {
					if (p->qrecv_quota > 0) {
						p->qrecv_quota--;
					} else {
						rv = NNG_ECLOSED;
						p->err_code = QUOTA_EXCEEDED;
						goto reset;
					}
				}

				if (qos_pac == 1) {
					ack_cmd = CMD_PUBACK;
				} else if (qos_pac == 2) {
					ack_cmd = CMD_PUBREC;
				} else {
					log_warn("Wrong QoS level!");
					rv = NNG_ECLOSED;
					p->err_code = PROTOCOL_ERROR;
					goto reset;
				}
				if ((packet_id = nni_msg_get_pub_pid(vmsg)) ==
				    0) {
					log_warn("0 Packet ID in QoS Message!");
					rv = NNG_ECLOSED;
					p->err_code = PROTOCOL_ERROR;
					goto reset;
				}
			}
		} else if (cmd == CMD_PUBREC) {
			if ((rv = nni_mqtt_pubres_decode(vmsg, &packet_id, &reason_code, &prop,
			        p->ws_param->pro_ver)) != 0) {
				log_warn("decode PUBREC variable header failed!");
				p->err_code = PROTOCOL_ERROR;
				goto reset;
			}
			ack_cmd = CMD_PUBREL;
		} else if (cmd == CMD_PUBREL) {
			if ((rv = nni_mqtt_pubres_decode(vmsg, &packet_id, &reason_code, &prop,
			        p->ws_param->pro_ver)) != 0) {
				log_warn("decode PUBREL variable header failed!");
				p->err_code = PROTOCOL_ERROR;
				goto reset;
			}
			ack_cmd = CMD_PUBCOMP;
		} else if (cmd == CMD_SUBSCRIBE || cmd == CMD_UNSUBSCRIBE) {
			nni_list *list = p->npipe->subinfol;
			uint8_t   ver  = p->ws_param->pro_ver;
			int count = cmd == CMD_SUBSCRIBE
			    ? nmq_subinfo_decode(vmsg, list, ver)
			    : nmq_unsubinfo_decode(vmsg, list, ver);
			if (count < 0) {
				p->err_code = PROTOCOL_ERROR;
				if (smsg == NULL) {
					goto reset;
				}
				// Commit only the valid prefix. Report the error on
				// the first receive after its queue has drained.
				for (; i < cvector_size(msg_vec); i++) {
					nni_msg_free(msg_vec[i]);
				}
				// A partial packet or a full queue can leave more of this
				// frame buffered. A cached session must not retain it.
				nni_msg_free(p->tmp_msg);
				p->tmp_msg = NULL;
				p->gotrxhead = 0;
				break;
			}
		}

		// Transfer this packet to its provisional receive slot.
		if (smsg == NULL) {
			smsg = vmsg;
		} else if ((rv = nni_lmq_put(&p->recvlmq, vmsg)) != 0) {
			// The vector still owns vmsg.
			property_free(prop);
			p->err_code = SERVER_UNAVAILABLE;
			goto reset;
		}
		msg_vec[i] = NULL;
		if (ack_cmd != 0) {
			nni_msg *qmsg;
			bool id_only = reason_code == 0 && prop == NULL;
			if ((rv = nni_msg_alloc(&qmsg, id_only ? 2 : 0)) != 0) {
				property_free(prop);
				log_error("ERROR: OOM in WebSocket");
				p->err_code = SERVER_UNAVAILABLE;
				goto reset;
			}
			nni_msg_set_cmd_type(qmsg, ack_cmd);
			if (id_only) {
				uint8_t *body = nni_msg_body(qmsg);
				NNI_PUT16(body, packet_id);
			} else {
				nni_mqtt_msgack_encode(qmsg, packet_id, reason_code,
				    prop, p->ws_param->pro_ver);
				property_free(prop);
			}
			nni_mqtt_pubres_header_encode(qmsg, ack_cmd);
			// Reuse the processed vector slots for ACKs. On failure reset
			// frees these alongside the unprocessed inbound packets.
			msg_vec[ack_count++] = qmsg;
		}
	}

	if (smsg == NULL) {
		// Retain user_rxaio and its cancellation handler while filtering.
		cvector_free(msg_vec);
		nng_stream_recv(p->ws, raio);
		nni_mtx_unlock(&p->mtx);
		return;
	}
	// Return the first accepted msg this time.
	nni_aio_set_msg(uaio, smsg);
	// Release ownership of the user recv aio before finishing it, so a
	// concurrent wstran_pipe_recv_cancel sees user_rxaio != aio and does
	// not finish it a second time (mirrors wstran_pipe_send_cb).
	if (uaio == p->user_rxaio) {
		p->user_rxaio = NULL;
	}
	nni_aio_set_output(uaio, 0, p);
	nni_aio_finish(uaio, 0, 0);
	// The first packet is handed off and the rest are committed to
	// recvlmq. It drains before another batch can enter this callback.
	for (size_t i = 0; i < ack_count; i++) {
		wstran_pipe_submit_ack(p, msg_vec[i]);
	}
	nni_mtx_unlock(&p->mtx);
	cvector_free(msg_vec);
	return;
reset:
	p->gotrxhead  = 0;
	p->wantrxhead = 0;
	nni_lmq_flush(&p->recvlmq);
	if (p->ep_aio != NULL) {
	// If the connection is closed during MQTT Connect, we need to pass back a fixed
	// error code to nng_listener which is NNG_ECONNABORTED. Otherwise it is confused 
	// with the accept file descriptor being closed.
	// listener will treat this errorcode as TCP err. so NNG_ECLOSED shall not be used.
		rv = NNG_ECONNABORTED;
		nni_aio_finish_error(p->ep_aio, rv);
		// That error means nng never takes this pipe: wstran_pipe_init()
		// never runs, so wstran_pipe_fini() is never called either and the
		// stream (hence the socket) leaks.  Reap it ourselves below.  See
		// the ep_aio note on ws_pipe_reap_list.
		orphan = true;
	} else if (uaio != NULL) {
		if (uaio == p->user_rxaio) {
			p->user_rxaio = NULL;
		}
		nni_aio_set_msg(uaio, NULL);
		nni_aio_finish_error(uaio,
		    p->err_code == MQTT_SUCCESS ? rv : (int) p->err_code);
	} else {
		// Let protocol layer do the close first.
		nng_stream_close(p->ws);
	}
	nni_msg_free(p->tmp_msg);
	p->tmp_msg = NULL;
	nni_mtx_unlock(&p->mtx);
	if (smsg != NULL)
		nni_msg_free(smsg);
	if (msg_vec) {
		for (size_t i = 0; i < cvector_size(msg_vec); i++) {
			if (msg_vec[i] != NULL)
				nni_msg_free(msg_vec[i]);
		}
		cvector_free(msg_vec);
	}
	if (msg != NULL)
		nni_msg_free(msg);
	nni_msg_free(conn_msg);
	// Last: the reaper may free p as soon as this is queued.
	if (orphan) {
		nni_reap(&ws_pipe_reap_list, p);
	}
	return;
}

static void
wstran_pipe_recv_cancel(nni_aio *aio, void *arg, int rv)
{
	ws_pipe *p = arg;
	nni_mtx_lock(&p->mtx);
	if (p->user_rxaio != aio) {
		nni_mtx_unlock(&p->mtx);
		return;
	}
	p->user_rxaio = NULL;
	nni_aio_abort(p->rxaio, rv);
	nni_mtx_unlock(&p->mtx);
	// The rxaio-completion path finishes the user recv aio only while
	// p->user_rxaio still points at it; we just cleared it, so complete it
	// here.  Otherwise its task_busy never drains and a later
	// nni_aio_stop(&p->aio_recv) during pipe teardown -- run on the single
	// nng reap thread -- blocks forever, halting all pipe reaping.
	nni_aio_finish_error(aio, rv);
}

static void
wstran_pipe_recv(void *arg, nni_aio *aio)
{
	nni_msg *msg = NULL;
	ws_pipe *p = arg;
	int      rv;

	if (nni_aio_begin(aio) != 0) {
		return;
	}
	nni_mtx_lock(&p->mtx);
	// Get msg from recv lmq
	if (nni_lmq_get(&p->recvlmq, &msg) == 0) {
		nni_aio_set_msg(aio, msg);
		nni_mtx_unlock(&p->mtx);
		nni_aio_finish(aio, 0, nni_msg_len(msg));
		return;
	}
	if (p->err_code != NNG_MQTT_SUCCESS) {
		rv = p->err_code;
		nni_mtx_unlock(&p->mtx);
		nni_aio_finish_error(aio, rv);
		return;
	}
	if ((rv = nni_aio_schedule(aio, wstran_pipe_recv_cancel, p)) != 0) {
		nni_mtx_unlock(&p->mtx);
		nni_aio_finish_error(aio, rv);
		return;
	}
	p->user_rxaio = aio;
	if (p->tmp_msg != NULL) {
		// Parse buffered packets before requesting more network data.
		if ((rv = nni_aio_begin(p->rxaio)) != 0) {
			p->user_rxaio = NULL;
			nni_aio_finish_error(aio, rv);
		} else {
			nni_aio_finish(p->rxaio, 0, 0);
		}
	} else {
		nng_stream_recv(p->ws, p->rxaio);
	}
	nni_mtx_unlock(&p->mtx);
}
static void
wstran_pipe_send_cancel(nni_aio *aio, void *arg, int rv)
{
	ws_pipe *p = arg;
	nni_mtx_lock(&p->mtx);
	if (p->user_txaio != aio) {
		nni_mtx_unlock(&p->mtx);
		return;
	}
	p->user_txaio = NULL;
	if (p->txaio_cmd != CMD_DISCONNECT || p->qsaio_cmd == 0) {
		nni_aio_abort(p->txaio, rv);
	}
	nni_mtx_unlock(&p->mtx);
	// See wstran_pipe_recv_cancel: the send-completion path only finishes
	// the user tx aio while p->user_txaio still points at it, so finish it
	// here now that we cleared it, otherwise nni_aio_stop() on it hangs.
	nni_aio_finish_error(aio, rv);
}

// Both live and cached deliveries match listener-local subscription filters.
// Keep the full broker topic in the message for storage and retransmission.
static inline size_t
wstran_mount_prefix_len(const ws_pipe *p, const char *topic, size_t len)
{
	const char *mp = p->mount_point;
	size_t      n  = mp == NULL ? 0 : strlen(mp);

	return n != 0 && len > n && topic[n] == '/' && memcmp(topic, mp, n) == 0
	    ? n + 1
	    : 0;
}

static inline void
wstran_pipe_send_start_v4(ws_pipe *p, nni_msg *msg, nni_aio *aio)
{
	nni_msg  *smsg = NULL;
	int       niov;
	nni_iov   iov[8];
	nni_pipe *pipe = p->npipe;
	uint8_t   qos = 0;

	if (nni_msg_get_type(msg) != CMD_PUBLISH)
		goto send;

	int           len_offset = 0;
	uint8_t      *body, *header, qos_pac, prop_bytes = 0;
	uint16_t      pid;
	uint32_t      property_len = 0;
	size_t        tlen, rlen, mlen, qlength, plength;
	bool          is_sqlite = p->conf->sqlite.enable;
	bool          saved = false;

	body    = nni_msg_body(msg);
	header  = nni_msg_header(msg);
	niov    = 0;
	qlength = 0;
	plength = 0;
	mlen    = nni_msg_len(msg);
	qos_pac = nni_msg_get_pub_qos(msg);
	NNI_GET16(body, tlen);

	char  *topic     = (char *) (body + 2);
	size_t strip_len = wstran_mount_prefix_len(p, topic, tlen);
	char  *eff_topic = topic + strip_len;
	size_t eff_tlen  = tlen - strip_len;

	subinfo *info, *tinfo = NULL;
	nni_msg_alloc(&smsg, 0);

	if (nni_msg_cmd_type(msg) == CMD_PUBLISH_V5) {
		if (qos_pac > 0) {
			property_len =
			    get_var_integer(body + 4 + tlen, &prop_bytes);
		} else {
			property_len =
			    get_var_integer(body + 2 + tlen, &prop_bytes);
		}
		plength = property_len + prop_bytes;
	}

	NNI_LIST_FOREACH (p->npipe->subinfol, info) {
		if (tinfo != NULL && info != tinfo) {
			continue;
		}
		tinfo      = NULL;
		len_offset = 0;

		char *sub_topic = info->topic;
		if (sub_topic[0] == '$') {
			if (0 == strncmp(sub_topic, "$share/", strlen("$share/"))) {
				sub_topic = strchr(sub_topic, '/');
				sub_topic != NULL ? sub_topic++ : NULL;
				sub_topic = strchr(sub_topic, '/');
				sub_topic != NULL ? sub_topic++ : NULL;
			}
		}

		if (false == topic_filtern(sub_topic, eff_topic, eff_tlen)) {
			continue;
		}

		uint8_t pos = 1, var_extra[2], fixheader, tmp[4] = { 0 };
		qos       = info->qos;
		fixheader = *header;

		if (qos_pac == 0) {
			fixheader &= ~(1 << 3);
		}

		if (info->rap == 0 && !nni_mqtt_msg_get_sub_retain_bool(msg)) {
			fixheader &= 0xFE;
		}

		qos = qos_pac > qos ? qos : qos_pac;

		// DUP belongs to this delivery, not the incoming PUBLISH.
		// A nonzero provider packet ID marks a broker retransmission.
		fixheader &= ~0x08;
		if (qos > 0 && nni_aio_get_prov_data(aio) != NULL) {
			fixheader |= 0x08;
		}

		if (qos_pac > qos) {
			if (qos == 1) {
				fixheader = fixheader & 0xF9;
				fixheader = fixheader | 0x02;
			} else {
				fixheader  = fixheader & 0xF9;
				len_offset = len_offset - 2;
			}
		}

		rlen = put_var_integer(tmp,
		    get_var_integer(header, &pos) + len_offset - plength - strip_len);
		*(p->qos_buf + qlength) = fixheader;
		memcpy(p->qos_buf + qlength + 1, tmp, rlen);

		if (strip_len > 0) {
			uint16_t new_tlen = (uint16_t) eff_tlen;
			NNI_PUT16(p->qos_buf + qlength + 1 + rlen, new_tlen);

			// IOV 0: [Fixed Header + Remaining Length + Topic Length 2B]
			iov[niov].iov_buf = p->qos_buf + qlength;
			iov[niov].iov_len = 1 + rlen + 2;
			niov++;
			qlength += 1 + rlen + 2;

			iov[niov].iov_buf = eff_topic;
			iov[niov].iov_len = eff_tlen;
			niov++;
		} else {
			iov[niov].iov_buf = p->qos_buf + qlength;
			iov[niov].iov_len = 1 + rlen;
			niov++;
			qlength += 1 + rlen;

			iov[niov].iov_buf = body;
			iov[niov].iov_len = tlen + 2;
			niov++;
		}

		len_offset = 0;
		if (qos > 0) {
			len_offset = 2;
			nni_msg *old;
			pid = (uint16_t) (size_t) nni_aio_get_prov_data(aio);
			if (pid == 0) {
				pid = nni_pipe_inc_packetid(pipe);
				if (!saved) {
					nni_msg_clone(msg);
					if ((old = nni_qos_db_get(is_sqlite,
					         pipe->nano_qos_db, pipe->p_id, pid)) != NULL) {
						log_warn("packet id duplicates in nano_qos_db");
						nni_qos_db_remove_msg(is_sqlite, pipe->nano_qos_db, old);
					}
					old = msg;
					nni_qos_db_set(is_sqlite, pipe->nano_qos_db,
					    pipe->p_id, pid, old);
					nni_qos_db_remove_oldest(is_sqlite,
					    pipe->nano_qos_db,
					    p->conf->sqlite.disk_cache_size);
					saved = true;
				}
			}
			NNI_PUT16(var_extra, pid);
			memcpy(p->qos_buf + qlength, var_extra, 2);

			// IOV 2: Packet ID
			iov[niov].iov_buf = p->qos_buf + qlength;
			iov[niov].iov_len = 2;
			niov++;
			qlength += 2;
		} else if (qos_pac > 0) {
			len_offset += 2;
		}

		if (mlen > 2 + tlen + len_offset + plength) {
			iov[niov].iov_buf = body + 2 + tlen + len_offset + plength;
			iov[niov].iov_len = mlen - 2 - len_offset - tlen - plength;
			niov++;
		}

		for (int i = 0; i < niov; i++) {
			nni_msg_append(smsg, iov[i].iov_buf, iov[i].iov_len);
		}
		niov    = 0;
		qlength = 0;
	}

	nni_msg_free(msg);
	msg = smsg;

	if (nni_msg_len(msg) == 0) {
		nni_msg_free(msg);
		nni_aio_set_msg(aio, NULL);
		p->user_txaio = NULL;
		nni_aio_finish(aio, 0, 0);
		return;
	}

send:
	nni_aio_set_msg(p->txaio, msg);
	nni_aio_set_msg(aio, NULL);

	if (p->txaio_cmd == CMD_CONNACK) {
		uint8_t *header_ptr = nni_msg_header(msg);
		if (*(header_ptr + 3) != 0x00) {
			nni_atomic_set_bool(&p->closed, true);
			p->err_code = NOT_AUTHORIZED;
		}
	}
	nng_stream_send(p->ws, p->txaio);
}

static inline void
wstran_pipe_send_start_v5(ws_pipe *p, nni_msg *msg, nni_aio *aio)
{
	nni_msg  *smsg = NULL;
	int       niov;
	nni_iov   iov[8];
	nni_pipe *pipe = p->npipe;
	uint8_t   qos = 0;

	if (nni_msg_get_type(msg) != CMD_PUBLISH)
		goto send;

	uint8_t      *body, *header, qos_pac, tprop_bytes = 0, prop_bytes = 0;
	target_prover target_prover;
	int           len_offset = 0, sub_id = 0;
	uint16_t      pid;
	uint32_t      id_bytes = 0, property_len = 0;
	size_t        tlen, rlen, mlen, hlen, qlength, plength;
	bool          is_sqlite = p->conf->sqlite.enable;
	bool          saved = false;

	body    = nni_msg_body(msg);
	header  = nni_msg_header(msg);
	niov    = 0;
	qlength = 0;
	plength = 0;
	mlen    = nni_msg_len(msg);
	hlen    = nni_msg_header_len(msg);
	qos_pac = nni_msg_get_pub_qos(msg);
	NNI_GET16(body, tlen);

	// === 1. MountPoint topic strip ===
	char  *topic     = (char *) (body + 2);
	size_t strip_len = wstran_mount_prefix_len(p, topic, tlen);
	char  *eff_topic = topic + strip_len;
	size_t eff_tlen  = tlen - strip_len;

	uint32_t total_len = mlen + hlen;
	if (total_len > p->ws_param->max_packet_size) {
		log_warn("msg dropped due to exceed max packet size %ld %ld!",
		    total_len, p->ws_param->max_packet_size);
		nni_msg_free(msg);
		nni_aio_set_msg(aio, NULL);
		nni_aio_list_remove(aio);
		p->user_txaio = NULL;
		nni_aio_finish(aio, 0, 0);
		return;
	}

	if (nni_msg_cmd_type(msg) == CMD_PUBLISH_V5) {
		if (qos_pac > 0) {
			property_len =
			    get_var_integer(body + 4 + tlen, &prop_bytes);
		} else {
			property_len =
			    get_var_integer(body + 2 + tlen, &prop_bytes);
		}
		target_prover = MQTTV5;
		plength       = property_len + prop_bytes;
	}

	subinfo *info = NULL;
	nni_msg_alloc(&smsg, 0);

	NNI_LIST_FOREACH (p->npipe->subinfol, info) {
		if (info->no_local == 1 &&
		    p->npipe->p_id == nni_msg_get_pipe(msg)) {
			continue;
		}
		len_offset = 0;

		char *sub_topic = info->topic;
		if (sub_topic[0] == '$') {
			if (0 == strncmp(sub_topic, "$share/", strlen("$share/"))) {
				sub_topic = strchr(sub_topic, '/');
				sub_topic != NULL ? sub_topic++ : NULL;
				sub_topic = strchr(sub_topic, '/');
				sub_topic != NULL ? sub_topic++ : NULL;
			}
		}

		// === 2. find the matched & striped topic ===
		if (topic_filtern(sub_topic, eff_topic, eff_tlen)) {
			uint8_t pos = 1, var_extra[2], fixheader, tmp[4] = { 0 };
			uint8_t proplen[4] = { 0 }, var_subid[5] = { 0 };
			sub_id    = info->subid;
			qos       = info->qos;
			fixheader = *header;

			if (qos_pac == 0) {
				fixheader &= ~(1 << 3);
			}

			if (nni_msg_cmd_type(msg) == CMD_PUBLISH) {
				target_prover = MQTTV4_V5;
				prop_bytes    = 1;
				tprop_bytes   = 1;
				len_offset    = 1;
			}

			if (info->rap == 0 && !nni_mqtt_msg_get_sub_retain_bool(msg)) {
				fixheader = fixheader & 0xFE;
			}

			if (sub_id != 0) {
				var_subid[0] = 0x0B;
				id_bytes     = put_var_integer(var_subid + 1, sub_id);
				tprop_bytes  = put_var_integer(proplen, property_len + 1 + id_bytes);
				len_offset  += (tprop_bytes - prop_bytes + 1 + id_bytes);
			}

			qos = qos_pac > qos ? qos : qos_pac;

			// DUP belongs to this delivery, not the incoming PUBLISH.
			// A nonzero provider packet ID marks a broker retransmission.
			fixheader &= ~0x08;
			if (qos > 0 && nni_aio_get_prov_data(aio) != NULL) {
				fixheader |= 0x08;
			}

			if (qos_pac > qos) {
				if (qos == 1) {
					fixheader = fixheader & 0xF9;
					fixheader = fixheader | 0x02;
				} else {
					fixheader  = fixheader & 0xF9;
					len_offset = len_offset - 2;
				}
			}

			// Match TCP: charge each QoS transmission, including retries.
			if (qos > 0) {
				if (p->qsend_quota == 0) {
					continue;
				}
				p->qsend_quota--;
			}
			// === 3. Remaining Length - strip_len ===
			pos  = 1;
			rlen = put_var_integer(
			    tmp, get_var_integer(header, &pos) + len_offset - strip_len);

			*(p->qos_buf + qlength) = fixheader;
			memcpy(p->qos_buf + qlength + 1, tmp, rlen);

			// === 4. Fixed Header & Topic Length merged as one IOV ===
			if (strip_len > 0) {
				uint16_t new_tlen = (uint16_t) eff_tlen;
				NNI_PUT16(p->qos_buf + qlength + 1 + rlen, new_tlen);

				// IOV 0: [Fixed Header + Remaining Length + Topic Length 2B]
				iov[niov].iov_buf = p->qos_buf + qlength;
				iov[niov].iov_len = 1 + rlen + 2;
				niov++;
				qlength += 1 + rlen + 2;

				// IOV 1: [valid topic str]
				iov[niov].iov_buf = eff_topic;
				iov[niov].iov_len = eff_tlen;
				niov++;
			} else {
				iov[niov].iov_buf = p->qos_buf + qlength;
				iov[niov].iov_len = 1 + rlen;
				niov++;
				qlength += 1 + rlen;

				iov[niov].iov_buf = body;
				iov[niov].iov_len = tlen + 2;
				niov++;
			}

			len_offset = 0;
			plength    = 0;
			if (qos > 0) {
				len_offset = 2;
				nni_msg *old;
				pid = (uint16_t) (size_t) nni_aio_get_prov_data(aio);
				if (pid == 0) {
					pid = nni_pipe_inc_packetid(pipe);
					if (!saved) {
						nni_msg_clone(msg);
						if ((old = nni_qos_db_get(is_sqlite,
						         pipe->nano_qos_db, pipe->p_id, pid)) != NULL) {
							log_warn("ERROR: packet id duplicates in nano_qos_db");
							nni_qos_db_remove_msg(is_sqlite, pipe->nano_qos_db, old);
						}
						old = msg;
						nni_qos_db_set(is_sqlite, pipe->nano_qos_db,
						    pipe->p_id, pid, old);
						nni_qos_db_remove_oldest(is_sqlite,
						    pipe->nano_qos_db,
						    p->conf->sqlite.disk_cache_size);
						saved = true;
					}
				}
				NNI_PUT16(var_extra, pid);
				memcpy(p->qos_buf + qlength, var_extra, 2);
				qlength += 2;
				plength += 2;
			} else if (qos_pac > 0) {
				len_offset += 2;
			}

			if (sub_id != 0) {
				memcpy(p->qos_buf + qlength, proplen, tprop_bytes);
				qlength += tprop_bytes;
				plength += tprop_bytes;
				memcpy(p->qos_buf + qlength, var_subid, id_bytes + 1);
				qlength += id_bytes + 1;
				plength += id_bytes + 1;
				if (target_prover == MQTTV5)
					len_offset += prop_bytes;
			} else {
				if (target_prover == MQTTV4_V5) {
					memcpy(p->qos_buf + qlength, proplen, tprop_bytes);
					qlength += tprop_bytes;
					plength += tprop_bytes;
				}
			}

			// IOV 2: Packet ID + Properties
			if (plength > 0) {
				iov[niov].iov_buf = p->qos_buf + qlength - plength;
				iov[niov].iov_len = plength;
				niov++;
			}

			// IOV 3: Payload
			size_t payload_len = mlen - 2 - len_offset - tlen;
			if (payload_len > 0) {
				iov[niov].iov_buf = body + 2 + tlen + len_offset;
				iov[niov].iov_len = payload_len;
				niov++;
			}

			// === 5. append all packets to smsg，reset niov & index ===
			for (int i = 0; i < niov; i++) {
				nni_msg_append(smsg, iov[i].iov_buf, iov[i].iov_len);
			}
			niov    = 0;
			qlength = 0;
		}
	}

	nni_msg_free(msg);
	msg = smsg;

	// nothing to send
	if (nni_msg_len(msg) == 0) {
		nni_msg_free(msg);
		nni_aio_set_msg(aio, NULL);
		p->user_txaio = NULL;
		nni_aio_finish(aio, 0, 0);
		return;
	}

send:
	nni_aio_set_msg(aio, msg);
	nni_aio_set_msg(p->txaio, msg);
	nni_aio_set_msg(aio, NULL);

	if (p->txaio_cmd == CMD_CONNACK) {
		uint8_t *header_ptr = nni_msg_header(msg);
		if (*(header_ptr + 3) != 0x00) {
			nni_atomic_set_bool(&p->closed, true);
			p->err_code = NOT_AUTHORIZED;
		}
	}
	nng_stream_send(p->ws, p->txaio);
}

static void
wstran_pipe_send_start(ws_pipe *p)
{
	nni_msg *msg;
	nng_aio *aio = p->user_txaio;
	msg          = nni_aio_get_msg(aio);

	if (msg == NULL || p->ws_param == NULL || nni_atomic_get_bool(&p->closed)) {
		// The protocol reclaims the unsent message on failure.
		p->user_txaio = NULL;
		nni_aio_finish_error(aio, NNG_ECANCELED);
		return;
	}
	if (p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v311 ||
	    p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v31) {
		wstran_pipe_send_start_v4(p, msg, aio);
		return;
	} else if (p->ws_param->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
		wstran_pipe_send_start_v5(p, msg, aio);
		return;
	}

}

static void
wstran_pipe_send(void *arg, nni_aio *aio)
{
	ws_pipe *p = arg;
	int      rv;

	if ((rv = nni_aio_begin(aio)) != 0) {
		log_error("MQTT WebSocket transport send aio begin error %d!", rv);
		nni_msg_free(nni_aio_get_msg(aio));
		nni_aio_set_msg(aio, NULL);
		return;
	}
	nni_mtx_lock(&p->mtx);
	nni_msg *msg = nni_aio_get_msg(aio);
	if (msg == NULL || p->ws_param == NULL || nni_atomic_get_bool(&p->closed)) {
		log_error("sending NULL msg or pipe is invalid!");
		nni_mtx_unlock(&p->mtx);
		if(msg) {
			nni_aio_set_msg(aio, NULL);
			nni_msg_free(msg);
		}
		nni_aio_finish(aio, NNG_ECANCELED, 0);
		return;
	}
	if (nni_atomic_get_bool(&p->npipe->cache)) {
		// Cache writes use their own AIO. A final wire send can still
		// own user_txaio while the closed session is being cached.
		uint16_t   tlen_pac = 0;
		uint8_t    qos_pac = 0, qos = 0;
		uint16_t   packetid;
		char      *pld_pac  = NULL;

		if (nni_msg_get_type(msg) == CMD_PUBLISH) {
			qos_pac = nni_msg_get_pub_qos(msg);
			pld_pac = nni_msg_get_pub_topic(msg, &tlen_pac);
			size_t strip_len =
			    wstran_mount_prefix_len(p, pld_pac, tlen_pac);
			pld_pac += strip_len;
			tlen_pac -= (uint16_t) strip_len;
		} else {
			log_warn("Invalid msg type to a cached session");
			nni_msg_free(msg);
			nni_mtx_unlock(&p->mtx);
			nni_aio_set_msg(aio, NULL);
			nni_aio_finish(aio, 0, 0);
			return;
		}
		subinfo *info = NULL;

		if (p->npipe->subinfol != NULL) {
			NNI_LIST_FOREACH(p->npipe->subinfol, info) {
				// SQLite does not store the publisher's pipe ID.
				if (info->no_local &&
				    p->npipe->p_id == nni_msg_get_pipe(msg)) {
					continue;
				}
				if (topic_filtern(shared_filter_skip(info->topic),
				        pld_pac, tlen_pac)) {
					// keep the strongest matching subscription:
					// an overlapping QoS>0 filter must not be
					// shadowed by a QoS0 one matching first
					uint8_t eff =
					    qos_pac > info->qos ? info->qos : qos_pac;
					if (eff > qos)
						qos = eff;
				}
			}
		} else {
			nni_msg_free(msg);
			nni_mtx_unlock(&p->mtx);
			nni_aio_set_msg(aio, NULL);
			nni_aio_finish(aio, 0, 0);
			return;
		}

		if (qos > 0 && p->npipe->nano_qos_db != NULL) {
			packetid = nni_pipe_inc_packetid(p->npipe);
			nni_msg *tmsg;
			if ((tmsg = nni_qos_db_get(p->conf->sqlite.enable, p->npipe->nano_qos_db,
									   p->npipe->p_id, packetid)) != NULL) {
					log_error("packet id duplicates while caching msg");
					nni_qos_db_remove_msg(p->conf->sqlite.enable,
										  p->npipe->nano_qos_db, tmsg);
				}
			nni_qos_db_set(p->conf->sqlite.enable, p->npipe->nano_qos_db,
			    p->npipe->p_id, packetid, msg);
			nni_qos_db_remove_oldest(p->conf->sqlite.enable,
			    p->npipe->nano_qos_db,
			    p->conf->sqlite.disk_cache_size);
			log_debug("msg cached for session");
		} else {
			// only cache QoS messages
			log_info("Drop msg due to qos == 0");
			nni_msg_free(msg);
		}
		// nni_msg_free(msg);
		nni_mtx_unlock(&p->mtx);
		nni_aio_set_msg(aio, NULL);
		nni_aio_finish(aio, 0, 0);
		return;
	}

	if ((rv = nni_aio_schedule(aio, wstran_pipe_send_cancel, p)) != 0) {
		nni_mtx_unlock(&p->mtx);
		nni_aio_finish_error(aio, rv);
		return;
	}
	p->user_txaio = aio;
	p->txaio_cmd  = nni_msg_cmd_type(msg);
	// qsaio has its own queue. Drain the ACKs already accepted before
	// handing the last MQTT packet to the WebSocket stream.
	if (p->txaio_cmd != CMD_DISCONNECT || p->qsaio_cmd == 0) {
		wstran_pipe_send_start(p);
	}

	nni_mtx_unlock(&p->mtx);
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
	ws_pipe *p            = arg;
	// sth wrong with negotiation, close it
	log_trace(" ************ wstran_pipe_init [%p] ************ ", arg);
	nni_pipe_set_conn_param(pipe, p->ws_param);
	p->npipe      = pipe;

	p->gotrxhead  = 0;
	p->wantrxhead = 0;
	p->ep_aio     = NULL;

	nni_atomic_init_bool(&p->closed);
	p->qos_buf = nng_zalloc(16 + NNI_NANO_MAX_PACKET_SIZE);
	p->npipe->subinfol = nni_zalloc(sizeof(nni_list));
	if (p->npipe->subinfol == NULL) {
		return (NNG_ENOMEM);
	}
	NNI_LIST_INIT(p->npipe->subinfol, struct subinfo, node);
	nni_lmq_init(&p->recvlmq, 1024);
	nni_lmq_init(&p->rslmq, 1024);
	// the size limit of qos_buf reserve 1 byte for property length
	p->qlength = 16 + NNI_NANO_MAX_PACKET_SIZE;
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
	// We have to free msg here for a failed send
	// due to the messy design of NNG WebSocket
	nni_msg_free(p->tmp_msg);
	nni_lmq_flush(&p->recvlmq);
	nng_free(p->qos_buf, 16 + NNI_NANO_MAX_PACKET_SIZE);
	// must free nano_qos_db in fini for safety
	void *nano_qos_db = NULL;
	if (p->npipe != NULL) {
		nano_qos_db = p->npipe->nano_qos_db;
	}
	if (p->npipe != NULL && p->conf != NULL &&
		!p->conf->sqlite.enable && nano_qos_db != NULL) {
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
	nni_aio_wait(p->qsaio);
	nni_aio_free(p->qsaio);
	nni_mtx_fini(&p->mtx);
	nni_lmq_fini(&p->recvlmq);
	nni_lmq_fini(&p->rslmq);
	log_trace(" ************ wstran_pipe_fini [%p] ************ ", p);
	NNI_FREE_STRUCT(p);
}

static void
wstran_pipe_close_cached(void *arg)
{
	ws_pipe *p = arg;
	nng_stream_close(p->ws);
}

static void
wstran_pipe_close(void *arg)
{
	ws_pipe *p = arg;
	nni_atomic_set_bool(&p->closed, true);
	nni_mtx_lock(&p->mtx);
	if (p->npipe->subinfol != NULL) {
		nni_mqtt_subinfo_clear(p->npipe->subinfol);
		nni_free(p->npipe->subinfol, sizeof(nni_list));
		p->npipe->subinfol = NULL;
	}

	nni_lmq_flush(&p->rslmq);
	nni_mtx_unlock(&p->mtx);
	nng_stream_close(p->ws);
	nni_aio_close(p->rxaio);
	nni_aio_abort(p->qsaio, NNG_ECANCELED);
	nni_aio_close(p->qsaio);
	nni_aio_close(p->txaio);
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

static int
wstran_pipe_get_peer_cert_as_username(
    void *arg, void *buf, size_t *szp, nni_type t)
{
	ws_pipe *p = arg;
	return (nni_copyout_int(p->peer_cert_as_username, buf, szp, t));
}

static const nni_option ws_pipe_options[] = {
	{
	    .o_name = NANO_PEER_CERT_AS_USERNAME,
	    .o_get  = wstran_pipe_get_peer_cert_as_username,
	},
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
	.p_close_cached = wstran_pipe_close_cached,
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
	p->mount_point = l->mount_point;
	p->peer_cert_as_username = l->peer_cert_as_username;
	nni_atomic_set_bool(&p->closed, false);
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

static int
wstran_ep_set_mount_point(void *arg, const void *v, size_t sz, nni_type t)
{
	ws_listener *l = arg;
	NNI_ARG_UNUSED(sz);
	NNI_ARG_UNUSED(t);
	nni_mtx_lock(&l->mtx);
	l->mount_point = (char *) v;
	nni_mtx_unlock(&l->mtx);
	return 0;
}

static int
wstran_ep_set_peer_cert_as_username(
    void *arg, const void *v, size_t sz, nni_type t)
{
	ws_listener *l = arg;
	int          mode;
	int          rv;

	if ((rv = nni_copyin_int(&mode, v, sz, PEER_CERT_AS_USERNAME_DISABLE,
	         PEER_CERT_AS_USERNAME_DN, t)) == 0) {
		nni_mtx_lock(&l->mtx);
		l->peer_cert_as_username = mode;
		nni_mtx_unlock(&l->mtx);
	}
	return (rv);
}

static const nni_option wstran_ep_opts[] = {
	{
	    .o_name = NANO_CONF,
	    .o_set  = wstran_ep_set_conf,
	},
	{
	    .o_name = NANO_MOUNT_POINT,
	    .o_set  = wstran_ep_set_mount_point,
	},
	{
	    .o_name = NANO_PEER_CERT_AS_USERNAME,
	    .o_set  = wstran_ep_set_peer_cert_as_username,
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
