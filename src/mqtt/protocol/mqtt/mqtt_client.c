//
// Copyright 2024 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "sqlite_handler.h"
#include "nng/protocol/mqtt/mqtt.h"
#include "nng/supplemental/sqlite/sqlite3.h"
#include "supplemental/mqtt/mqtt_msg.h"
#include "supplemental/mqtt/mqtt_qos_db_api.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "nng/mqtt/mqtt_client.h"

// MQTT client implementation.
//
// 1. MQTT client sockets have a single implicit dialer, and cannot
//    support creation of additional dialers or listeners.
// 2. Send sends PUBLISH messages.
// 3. Receive is used to receive published data from the server.

#define NNG_MQTT_SELF 0
#define NNG_MQTT_SELF_NAME "mqtt-client"
#define NNG_MQTT_PEER 0
#define NNG_MQTT_PEER_NAME "mqtt-server"

typedef struct mqtt_sock_s mqtt_sock_t;
typedef struct mqtt_pipe_s mqtt_pipe_t;
typedef struct mqtt_ctx_s  mqtt_ctx_t;

static void mqtt_sock_init(void *arg, nni_sock *sock);
static void mqtt_sock_fini(void *arg);
static void mqtt_sock_open(void *arg);
static void mqtt_sock_send(void *arg, nni_aio *aio);
static void mqtt_sock_recv(void *arg, nni_aio *aio);
static void mqtt_send_cb(void *arg);
static void mqtt_recv_cb(void *arg);
static void mqtt_timer_cb(void *arg);

#ifdef NNG_TEST_LIB
bool nni_mqtt_client_test_cancel_unack(nng_socket);
void nni_mqtt_client_test_set_cancel_hook(nni_cb, void *);
void nni_mqtt_client_test_set_pipe_ready_hook(nni_cb, void *);

static nni_cb mqtt_test_cancel_hook;
static void  *mqtt_test_cancel_arg;
static nni_cb mqtt_test_pipe_ready_hook;
static void  *mqtt_test_pipe_ready_arg;
#endif

static int  mqtt_pipe_init(void *arg, nni_pipe *pipe, void *s);
static void mqtt_pipe_fini(void *arg);
static int  mqtt_pipe_start(void *arg);
static void mqtt_pipe_stop(void *arg);
static int  mqtt_pipe_close(void *arg);

static void mqtt_ctx_init(void *arg, void *sock);
static void mqtt_ctx_fini(void *arg);
static void mqtt_ctx_send(void *arg, nni_aio *aio);
static void mqtt_ctx_recv(void *arg, nni_aio *aio);
static void mqtt_cancel_send(nni_aio *aio, void *arg, int rv);

typedef nng_mqtt_packet_type packet_type_t;

#if defined(NNG_SUPP_SQLITE)
static void *mqtt_sock_get_sqlite_option(mqtt_sock_t *s);
#endif

// A mqtt_ctx_s is our per-ctx protocol private state.
struct mqtt_ctx_s {
	mqtt_sock_t * mqtt_sock;
	nni_aio *     saio; // send aio
	nni_aio *     raio; // recv aio
	bool          timeout_armed; // send timeout started while offline
	nni_list_node sqnode;
	nni_list_node rqnode;
};

// A mqtt_pipe_s is our per-pipe protocol private structure.
struct mqtt_pipe_s {
	nni_atomic_bool closed;			// indicates mqtt connection status
	nni_pipe *      pipe;
	mqtt_sock_t *   mqtt_sock;

	nni_id_map      recv_unack;    // recv messages unacknowledged
	nni_aio         send_aio;      // send aio to the underlying transport
	nni_aio         recv_aio;      // recv aio to the underlying transport
	nni_aio         time_aio;      // timer aio to resend unack msg
	nni_lmq         recv_messages; // recv messages queue
	nni_lmq         send_messages; // send messages queue
	uint16_t        rid;           // index of resending packet id
	bool            busy;
	uint8_t         pingcnt;
	nni_msg        *pingmsg;
#ifdef NNG_HAVE_MQTT_BROKER
	conn_param *cparam;
#endif
#if defined(NNG_SUPP_SQLITE)
	int64_t sqlite_send_row_id;
#endif
};

// A mqtt_sock_s is our per-socket protocol private structure.
struct mqtt_sock_s {
	bool            connected;	 	// a stupid tmp status of network
	bool            retry_qos_0;	// define if flush QoS 0 msg to disk
	nni_mtx         mtx;    		// more fine grained mutual exclusion
	nni_cv          send_ready;
	uint8_t         mqtt_ver;       // mqtt version.
	nni_atomic_bool closed;
	nni_atomic_int  next_packet_id; // next packet id to use
	nni_duration    retry;
	nni_duration    keepalive; // mqtt keepalive
	nni_duration    timeleft;  // left time to send next ping
	mqtt_ctx_t      master; // to which we delegate send/recv calls
	mqtt_pipe_t    *mqtt_pipe;
	nni_sock       *nsock;
	nni_list        recv_queue; // ctx pending to receive
	nni_list        send_queue; // ctx pending to send (only offline msg)
	reason_code     disconnect_code; // disconnect reason code
	property       *dis_prop;        // TODO disconnect property
	nni_id_map      sent_unack;      // send messages unacknowledged
#ifdef NNG_SUPP_SQLITE
	nni_mqtt_sqlite_option *sqlite_opt;
	nni_aio                 sqlite_aio;
	bool                    sqlite_replaying;
#endif
	// user defined option
	nni_time retry_wait;
	uint8_t  timeout_backoff;
#ifdef NNG_HAVE_MQTT_BROKER
	conf_bridge_node *bridge_conf;
#endif

#ifdef NNG_ENABLE_STATS
	nni_stat_item st_rcv_max;
	nni_stat_item mqtt_reconnect;
	nni_stat_item msg_resend;
	nni_stat_item msg_send_drop;
	nni_stat_item msg_recv_drop;
	nni_stat_item msg_bytes_cached;
	nni_stat_item msg_sqlite_cached;
#endif
};

/*
 * MQTT bridge sends use input 0 for their offline lmq. Bridge sockets may also
 * publish the bridge configuration. Preserve their legacy offline queueing
 * semantics: the send timeout starts only when the cached message is actually
 * handed to the pipe.
 */
static bool
mqtt_send_uses_bridge_queue(mqtt_sock_t *s, nni_aio *aio)
{
	nni_msg *msg = aio == NULL ? NULL : nni_aio_get_msg(aio);

	/* Only PUBLISH packets use the bridge's deferred timeout policy. */
	if (msg != NULL && nni_msg_get_proto_data(msg) != NULL &&
	    nni_mqtt_msg_get_packet_type(msg) != NNG_MQTT_PUBLISH) {
		return (false);
	}
#ifdef NNG_HAVE_MQTT_BROKER
	if (s->bridge_conf != NULL) {
		return (true);
	}
#else
	NNI_ARG_UNUSED(s);
#endif
	return (nni_aio_get_input(aio, 0) != NULL);
}

typedef struct mqtt_send_op_s mqtt_send_op_t;
struct mqtt_send_op_s {
	mqtt_sock_t *sock;
	nni_sock    *nsock;
	nni_msg     *queued_msg; // copy currently in pipe->send_messages
	uint64_t     generation;
	uint16_t      packet_id; // sent_unack key for this operation
	int64_t       sqlite_row_id;
	nni_reap_node reap_node;
};

static uint16_t
mqtt_msg_packet_id(nni_msg *msg)
{
	if (msg == NULL || nni_msg_get_proto_data(msg) == NULL) {
		return (0);
	}
	switch (nni_mqtt_msg_get_packet_type(msg)) {
	case NNG_MQTT_PUBLISH:
		if (nni_mqtt_msg_get_publish_qos(msg) == 0) {
			return (0);
		}
		return (nni_mqtt_msg_get_publish_packet_id(msg));
	case NNG_MQTT_SUBSCRIBE:
		return (nni_mqtt_msg_get_subscribe_packet_id(msg));
	case NNG_MQTT_UNSUBSCRIBE:
		return (nni_mqtt_msg_get_unsubscribe_packet_id(msg));
	default:
		return (0);
	}
}

static mqtt_send_op_t *
mqtt_aio_get_op(nni_aio *aio)
{
	mqtt_send_op_t *op;

	if (aio == NULL) {
		return (NULL);
	}
	op = nni_aio_get_prov_data(aio);
	if ((op == NULL) || (nni_aio_generation(aio) != op->generation)) {
		return (NULL);
	}
	return (op);
}

static mqtt_send_op_t *
mqtt_send_op_alloc(mqtt_sock_t *s, nni_aio *aio, bool *sock_held)
{
	mqtt_send_op_t *op = NNI_ALLOC_STRUCT(op);

	NNI_ASSERT(sock_held != NULL);
	NNI_ASSERT(*sock_held);
	if (op == NULL) {
		return (NULL);
	}
	op->sock       = s;
	op->nsock      = s->nsock;
	op->generation = nni_aio_generation(aio);
	op->packet_id  = mqtt_msg_packet_id(nni_aio_get_msg(aio));
	*sock_held     = false;
	return (op);
}

static void
mqtt_send_op_reap(void *arg)
{
	mqtt_send_op_t *op = arg;

	nni_sock_rele(op->nsock);
	NNI_FREE_STRUCT(op);
}

static nni_reap_list mqtt_send_op_reap_list = {
	.rl_offset = offsetof(mqtt_send_op_t, reap_node),
	.rl_func   = mqtt_send_op_reap,
};

static void
mqtt_send_op_cleanup(void *arg)
{
	if (arg != NULL) {
		nni_reap(&mqtt_send_op_reap_list, arg);
	}
}

static int
mqtt_aio_register_cancel(
    nni_aio *aio, mqtt_sock_t *s, bool arm_timeout, bool *sock_held)
{
	mqtt_send_op_t *op;
	int             rv;

	if ((op = mqtt_send_op_alloc(s, aio, sock_held)) == NULL) {
		return (NNG_ENOMEM);
	}
	if (arm_timeout) {
		rv = nni_aio_schedule_cleanup(
		    aio, mqtt_cancel_send, op, mqtt_send_op_cleanup);
	} else {
		rv = nni_aio_schedule_cancel(
		    aio, mqtt_cancel_send, op, mqtt_send_op_cleanup);
	}
	if (rv != 0) {
		mqtt_send_op_cleanup(op);
	} else {
		nni_aio_set_prov_data(aio, op);
	}
	return (rv);
}

static void
mqtt_untrack_queued_msg(mqtt_sock_t *s, nni_msg *msg)
{
	uint16_t        packet_id;
	nni_aio        *aio;
	mqtt_send_op_t *op;

	if ((packet_id = mqtt_msg_packet_id(msg)) == 0) {
		return;
	}
	aio = nni_id_get(&s->sent_unack, packet_id);
	op  = mqtt_aio_get_op(aio);
	if ((op != NULL) && (op->queued_msg == msg)) {
		op->queued_msg = NULL;
	}
}

static void
mqtt_remove_queued_send(mqtt_sock_t *s, mqtt_send_op_t *op)
{
	nni_msg *msg;

	if ((op == NULL) || (op->queued_msg == NULL)) {
		return;
	}
	msg            = op->queued_msg;
	op->queued_msg = NULL;
	if (s->mqtt_pipe != NULL) {
		(void) nni_lmq_remove(&s->mqtt_pipe->send_messages, msg);
	}
}

static void
mqtt_finish_aio_error(nni_aio *aio, int rv)
{
	nni_aio_set_prov_data(aio, NULL);
	nni_aio_finish_error(aio, rv);
}

static void
mqtt_evict_queued_msg(mqtt_sock_t *s, nni_msg *msg)
{
	uint16_t        packet_id = mqtt_msg_packet_id(msg);
	nni_aio        *aio;
	mqtt_send_op_t *op;

	if (packet_id == 0) {
		nni_msg_free(msg);
		return;
	}
	aio = nni_id_get(&s->sent_unack, packet_id);
	op  = mqtt_aio_get_op(aio);
	if ((op != NULL) && (op->queued_msg == msg)) {
		log_warn("Evicting queued MQTT operation %u due to full queue",
		    (unsigned) packet_id);
		op->queued_msg = NULL;
#if defined(NNG_SUPP_SQLITE)
		if (op->sqlite_row_id != 0) {
			nni_msg *orig = nni_aio_get_msg(aio);
			if (orig != NULL) {
				nni_aio_set_msg(aio, NULL);
				nni_msg_free(orig);
			}
			s->sqlite_replaying = false;
		}
#endif
		if (nni_id_remove(&s->sent_unack, packet_id) != 0) {
			log_error(
			    "removing evicted queued operation %u failed",
			    (unsigned) packet_id);
		}
		mqtt_finish_aio_error(aio, NNG_EAGAIN);
	}
	nni_msg_free(msg);
}

static void
mqtt_clear_queued_msg_cb(void *key, void *val)
{
	mqtt_send_op_t *op;

	NNI_ARG_UNUSED(key);
	if ((op = mqtt_aio_get_op(val)) != NULL) {
		op->queued_msg = NULL;
	}
}

/******************************************************************************
 *                              Sock Implementation                           *
 ******************************************************************************/

static void
mqttv5_sock_init(void *arg, nni_sock *sock)
{
	mqtt_sock_t *s = arg;
	mqtt_sock_init(arg, sock);
	s->mqtt_ver    = MQTT_PROTOCOL_VERSION_v5;
#ifdef NNG_HAVE_MQTT_BROKER
	s->bridge_conf = NULL;
#endif
}

static void
mqtt_sock_init(void *arg, nni_sock *sock)
{
	mqtt_sock_t *s = arg;

	nni_atomic_init_bool(&s->closed);
	nni_atomic_set_bool(&s->closed, false);
	nni_atomic_set(&s->next_packet_id, 1);

	// this is "semi random" start for request IDs.
	s->retry      = NNI_SECOND * 5;
	s->retry_wait = NNI_SECOND * 3;
	s->keepalive  = NNI_SECOND * 10; // default mqtt keepalive
	s->timeleft   = NNI_SECOND * 10;

	s->timeout_backoff = 1;
	s->nsock           = sock;

	nni_mtx_init(&s->mtx);
	nni_cv_init(&s->send_ready, &s->mtx);
	mqtt_ctx_init(&s->master, s);
#if defined(NNG_SUPP_SQLITE)
	nni_aio_init(&s->sqlite_aio, NULL, NULL);
	s->sqlite_replaying = false;
#endif

	s->mqtt_ver  = MQTT_PROTOCOL_VERSION_v311;
	s->mqtt_pipe = NULL;
	NNI_LIST_INIT(&s->recv_queue, mqtt_ctx_t, rqnode);
	NNI_LIST_INIT(&s->send_queue, mqtt_ctx_t, sqnode);

	nni_id_map_init(&s->sent_unack, 0x0000u, 0xffffu, true);

#ifdef NNG_ENABLE_STATS
	static const nni_stat_info mqtt_reconnect = {
		.si_name   = "mqtt_client_reconnect",
		.si_desc   = "MQTT reconnect times",
		.si_type   = NNG_STAT_COUNTER,
		.si_unit   = NNG_UNIT_EVENTS,
		.si_atomic = true,
	};
	nni_stat_init(&s->mqtt_reconnect, &mqtt_reconnect);
	static const nni_stat_info msg_resend = {
		.si_name   = "mqtt_msg_resend",
		.si_desc   = "MQTT message resend times",
		.si_type   = NNG_STAT_COUNTER,
		.si_unit   = NNG_UNIT_MESSAGES,
		.si_atomic = true,
	};
	nni_stat_init(&s->msg_resend, &msg_resend);
	static const nni_stat_info msg_send_drop = {
		.si_name   = "mqtt_msg_send_drop",
		.si_desc   = "uplink msg dropped",
		.si_type   = NNG_STAT_COUNTER,
		.si_unit   = NNG_UNIT_MESSAGES,
		.si_atomic = true,
	};
	nni_stat_init(&s->msg_send_drop, &msg_send_drop);
	static const nni_stat_info msg_recv_drop = {
		.si_name   = "mqtt_msg_recv_drop",
		.si_desc   = "downlink msg dropped",
		.si_type   = NNG_STAT_COUNTER,
		.si_unit   = NNG_UNIT_MESSAGES,
		.si_atomic = true,
	};
	nni_stat_init(&s->msg_recv_drop, &msg_recv_drop);
	static const nni_stat_info msg_bytes_cached = {
		.si_name   = "mqtt_msg_bytes_cached",
		.si_desc   = "total payload size of cached msg in memory",
		.si_type   = NNG_STAT_COUNTER,
		.si_unit   = NNG_UNIT_BYTES,
		.si_atomic = true,
	};
	nni_stat_init(&s->msg_bytes_cached, &msg_bytes_cached);
	static const nni_stat_info msg_sqlite_cached = {
		.si_name   = "mqtt_msg_sqlite_cached",
		.si_desc   = "count all cached msg in sqlite",
		.si_type   = NNG_STAT_COUNTER,
		.si_unit   = NNG_UNIT_BYTES,
		.si_atomic = true,
	};
	nni_stat_init(&s->msg_sqlite_cached, &msg_sqlite_cached);
	nni_sock_add_stat(s->nsock, &s->mqtt_reconnect);
	nni_sock_add_stat(s->nsock, &s->msg_resend);
	nni_sock_add_stat(s->nsock, &s->msg_send_drop);
	nni_sock_add_stat(s->nsock, &s->msg_recv_drop);
	nni_sock_add_stat(s->nsock, &s->msg_bytes_cached);
	nni_sock_add_stat(s->nsock, &s->msg_sqlite_cached);
#endif
}

static void
mqtt_sock_fini(void *arg)
{
	mqtt_sock_t *s = arg;
	nni_id_map_fini(&s->sent_unack);
#ifdef NNG_SUPP_SQLITE
	nni_aio_stop(&s->sqlite_aio);
	nni_aio_fini(&s->sqlite_aio);
	nni_mqtt_sqlite_db_fini(s->sqlite_opt);
	nng_mqtt_free_sqlite_opt(s->sqlite_opt);
#endif
	mqtt_ctx_fini(&s->master);
	nni_cv_fini(&s->send_ready);
	nni_mtx_fini(&s->mtx);
}

static void
mqtt_sock_open(void *arg)
{
	NNI_ARG_UNUSED(arg);
}

static int
mqtt_sock_get_disconnect_prop(void *arg, void *v, size_t *szp, nni_opt_type t)
{
	mqtt_sock_t *s = arg;
	int          rv;

	nni_mtx_lock(&s->mtx);
	rv = nni_copyout_ptr(s->dis_prop, v, szp, t);
	nni_mtx_unlock(&s->mtx);
	return (rv);
}

static int
mqtt_sock_get_disconnect_code(void *arg, void *v, size_t *sz, nni_opt_type t)
{
	NNI_ARG_UNUSED(sz);
	mqtt_sock_t *s = arg;
	int          rv;

	nni_mtx_lock(&s->mtx);
	rv = nni_copyin_int(
	    v, &s->disconnect_code, sizeof(reason_code), 0, 256, t);
	nni_mtx_unlock(&s->mtx);
	return (rv);
}

#ifdef NNG_SUPP_SQLITE
static void *
mqtt_sock_get_sqlite_option(mqtt_sock_t *s)
{
	return (s->sqlite_opt);
}
#endif

static int
mqtt_sock_set_retry_interval(void *arg, const void *v, size_t sz, nni_opt_type t)
{
	mqtt_sock_t *s = arg;
	nni_duration    tmp;
	int rv;

	if ((rv = nni_copyin_ms(&tmp, v, sz, t)) == 0) {
		s->retry = tmp > 600000 ? 360000 : tmp;
	}
	return (rv);
}

static int
mqtt_sock_set_retry_wait(void *arg, const void *v, size_t sz, nni_opt_type t)
{
	mqtt_sock_t *s = arg;
	nni_time    tmp;
	int rv;

	if ((rv = nni_copyin_u64(&tmp, v, sz, t)) == 0) {
		s->retry_wait = tmp;
	}
	return (rv);
}

static int
mqtt_sock_set_retry_qos_0(void *arg, const void *v, size_t sz, nni_opt_type t)
{
	mqtt_sock_t *s = arg;
	bool tmp;
	int rv;

	if ((rv = nni_copyin_bool(&tmp, v, sz, t)) == 0) {
		s->retry_qos_0 = tmp;
	}
	return (rv);
}

static int
mqtt_sock_get_connect_status(void *s, void *buf, size_t *szp, nni_type t)
{
	mqtt_sock_t *sock = s;
	bool status = sock->connected;
	log_trace("current status %d", status);
	return (nni_copyout_bool(status, buf, szp, t));
}

static int
mqtt_sock_set_cached_byte(void *arg, const void *buf, size_t sz, nni_type t)
{
	int len;
	int rv;
	mqtt_sock_t *s = arg;

	if ((rv = nni_copyin_int(&len, buf, sz,
			NANO_MAX_PACKET_SIZE_NEG, NANO_MAX_PACKET_SIZE, t)) == 0) {
#ifdef NNG_ENABLE_STATS
		if (len > 0) {
			nni_stat_inc(&s->msg_bytes_cached, len);
		} else if (len < 0) {
			len = -len;
			nni_stat_dec(&s->msg_bytes_cached, len);
		}
#endif
	}
	return (rv);
}

static int
mqtt_sock_set_send_drop(void *arg, const void *v, size_t sz, nni_opt_type t)
{
	mqtt_sock_t *s = arg;
	bool tmp;
	int rv = 0;
#ifdef NNG_ENABLE_STATS
	if ((rv = nni_copyin_bool(&tmp, v, sz, t)) == 0) {
		if (tmp) {
			nni_stat_inc(&s->msg_send_drop, 1);
		} else {
			nni_stat_dec(&s->msg_send_drop, 1);
		}
	}
#endif
	return (rv);
}

static int
mqtt_sock_get_pipeid(void *arg, void *buf, size_t *szp, nni_type t)
{
	// For MQTT Client, only has one pipe
	mqtt_sock_t *s = arg;
	uint32_t     pid;
	if (s->mqtt_pipe == NULL) {
		pid = 0xffffffff;
		nni_copyout_u64(pid, buf, szp, t);
		return NNG_ECLOSED;
	}

	nni_pipe *npipe = s->mqtt_pipe->pipe;
	pid = nni_pipe_id(npipe);

	return (nni_copyout_u64(pid, buf, szp, t));
}

#ifdef NNG_HAVE_MQTT_BROKER
static int
mqtt_sock_set_bridge_config(
    void *arg, const void *v, size_t sz, nni_opt_type t)
{
	NNI_ARG_UNUSED(sz);
	mqtt_sock_t *s = arg;
	if (t == NNI_TYPE_POINTER) {
		nni_mtx_lock(&s->mtx);
		s->bridge_conf = *(conf_bridge_node **) v;
		s->retry_qos_0 = s->bridge_conf->retry_qos_0;
		nni_mtx_unlock(&s->mtx);
		return (0);
	}
	return NNG_EUNREACHABLE;
}
#endif

static int
mqtt_sock_set_sqlite_option(
    void *arg, const void *v, size_t sz, nni_opt_type t)
{
	NNI_ARG_UNUSED(sz);
#if defined(NNG_SUPP_SQLITE)
	mqtt_sock_t *s = arg;
	if (t == NNI_TYPE_POINTER) {
		nni_mtx_lock(&s->mtx);
		s->sqlite_opt = *(nni_mqtt_sqlite_option **) v;
		nni_mtx_unlock(&s->mtx);
		return (0);
	}
#else
	NNI_ARG_UNUSED(arg);
	NNI_ARG_UNUSED(v);
	NNI_ARG_UNUSED(t);
#endif
	return NNG_EUNREACHABLE;
}

static void
mqtt_sock_close(void *arg)
{
	mqtt_sock_t *s = arg;
	mqtt_ctx_t * ctx;
	nni_aio *    aio;
	mqtt_send_op_t *op;
	uint16_t     packet_id = 0;

	nni_mtx_lock(&s->mtx);
	nni_atomic_set_bool(&s->closed, true);
	nni_cv_wake(&s->send_ready);
	if (s->mqtt_pipe != NULL)
		nni_atomic_set_bool(&s->mqtt_pipe->closed, true);
	// clean ctx queue when pipe was closed.
	while ((ctx = nni_list_first(&s->send_queue)) != NULL) {
		// Pipe was closed.  just push an error back to the
		// entire socket, because we only have one pipe
		nni_list_remove(&s->send_queue, ctx);
		aio       = ctx->saio;
		ctx->saio = NULL;
#ifdef NNG_ENABLE_STATS
		nni_msg *msg = nni_aio_get_msg(aio);
		if (msg != NULL) {
			nni_stat_inc(&s->msg_send_drop, 1);
			nni_stat_dec(&s->msg_bytes_cached, nni_msg_len(msg));
		}
#endif
		ctx->timeout_armed = false;
		mqtt_finish_aio_error(aio, NNG_ECLOSED);
	}
	while ((ctx = nni_list_first(&s->recv_queue)) != NULL) {
		// Pipe was closed.  just push an error back to the
		// entire socket, because we only have one pipe
		nni_list_remove(&s->recv_queue, ctx);
		aio       = ctx->raio;
		ctx->raio = NULL;
		// there should be no msg waiting
		nni_aio_finish_error(aio, NNG_ECLOSED);
	}
	/* Removing from the id map can shrink it, so re-fetch each entry. */
	while ((aio = nni_id_get_min(&s->sent_unack, &packet_id)) != NULL) {
#if defined(NNG_SUPP_SQLITE)
		op = mqtt_aio_get_op(aio);
		if ((op != NULL) && (op->sqlite_row_id != 0)) {
			nni_msg *msg = nni_aio_get_msg(aio);
			if (msg != NULL) {
				nni_aio_set_msg(aio, NULL);
				nni_msg_free(msg);
			}
			s->sqlite_replaying = false;
		}
#else
		NNI_ARG_UNUSED(op);
#endif
		(void) nni_id_remove(&s->sent_unack, packet_id);
		mqtt_finish_aio_error(aio, NNG_ECLOSED);
		packet_id++;
	}
#if defined(NNG_SUPP_SQLITE)
	if (s->mqtt_pipe != NULL) {
		s->mqtt_pipe->sqlite_send_row_id = 0;
	}
	s->sqlite_replaying = false;
#endif
	nni_mtx_unlock(&s->mtx);
}

static void
mqtt_sock_send(void *arg, nni_aio *aio)
{
	mqtt_sock_t *s = arg;
	mqtt_ctx_send(&s->master, aio);
}

static void
mqtt_sock_recv(void *arg, nni_aio *aio)
{
	mqtt_sock_t *s = arg;
	mqtt_ctx_recv(&s->master, aio);
}

/******************************************************************************
 *                              Pipe Implementation                           *
 ******************************************************************************/

static int
mqtt_pipe_init(void *arg, nni_pipe *pipe, void *s)
{
	mqtt_pipe_t *p = arg;

	nni_atomic_init_bool(&p->closed);
	nni_atomic_set_bool(&p->closed, true);
	p->pipe      = pipe;
	p->mqtt_sock = s;
	p->rid       = 1;
	p->pingcnt   = 0;
	p->pingmsg   = NULL;
#if defined(NNG_SUPP_SQLITE)
	p->sqlite_send_row_id = 0;
#endif
	nni_msg_alloc(&p->pingmsg, 0);
	if (!p->pingmsg) {
		log_error("Error in create a pingmsg");
		return NNG_ENOMEM;
	} else {
		uint8_t buf[2];
		buf[0] = 0xC0;
		buf[1] = 0x00;
		nni_msg_header_append(p->pingmsg, buf, 2);
	}

	nni_aio_init(&p->send_aio, mqtt_send_cb, p);
	nni_aio_init(&p->recv_aio, mqtt_recv_cb, p);
	nni_aio_init(&p->time_aio, mqtt_timer_cb, p);
	// Packet IDs are 16 bits
	// We start at a random point, to minimize likelihood of
	// accidental collision across restarts.
	nni_id_map_init(&p->recv_unack, 0x0000u, 0xffffu, true);
#ifdef NNG_HAVE_MQTT_BROKER
	if (p->mqtt_sock->bridge_conf != NULL) {
		nni_lmq_init(&p->recv_messages,
		    p->mqtt_sock->bridge_conf->max_recv_queue_len);
		nni_lmq_init(&p->send_messages,
		    p->mqtt_sock->bridge_conf->max_send_queue_len);
	} else {
#endif
		nni_lmq_init(&p->recv_messages, NNG_MAX_RECV_LMQ);
		nni_lmq_init(&p->send_messages, NNG_MAX_SEND_LMQ);
#ifdef NNG_HAVE_MQTT_BROKER
	}
	p->cparam = NULL;
#endif

	return (0);
}

static void
mqtt_pipe_fini(void *arg)
{
	mqtt_pipe_t *p = arg;
	nni_msg *    msg;

	if ((msg = nni_aio_get_msg(&p->recv_aio)) != NULL) {
		nni_aio_set_msg(&p->recv_aio, NULL);
		nni_msg_free(msg);
	}
	if ((msg = nni_aio_get_prov_data(&p->recv_aio)) != NULL) {
		nni_aio_set_prov_data(&p->recv_aio, NULL);
		nni_msg_free(msg);
	}
	if ((msg = nni_aio_get_msg(&p->send_aio)) != NULL) {
		nni_aio_set_msg(&p->send_aio, NULL);
		nni_msg_free(msg);
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&p->mqtt_sock->msg_send_drop, 1);
#endif
	}

	if (p->pingmsg)
		nni_msg_free(p->pingmsg);

	nni_aio_fini(&p->send_aio);
	nni_aio_fini(&p->recv_aio);
	nni_aio_fini(&p->time_aio);

	nni_id_map_fini(&p->recv_unack);
	nni_lmq_fini(&p->recv_messages);
	nni_lmq_fini(&p->send_messages);
}

static inline int
mqtt_pipe_recv_msgq_putq(mqtt_pipe_t *p, nni_msg *msg)
{
	int rv = nni_lmq_put(&p->recv_messages, msg);
	if (rv != 0) {
		// resize to ensure we do not lost messages or just let it go?
		// add option to drop messages
		// if (0 !=
		//     nni_lmq_resize(&p->recv_messages,
		//         nni_lmq_len(&p->recv_messages) * 2)) {
		// 	// drop the message when no memory available
		// 	nni_msg_free(msg);
		// 	return;
		// }
		// nni_lmq_put(&p->recv_messages, msg);
		nni_msg_free(msg);
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&p->mqtt_sock->msg_recv_drop, 1);
#endif
	}
	return rv;
}

/* Called with the socket mutex held and an idle transport. */
static void
mqtt_pipe_send_msg(mqtt_pipe_t *p, nni_msg *msg)
{
	p->busy = true;
	nni_aio_set_msg(&p->send_aio, msg);
	nni_pipe_send(p->pipe, &p->send_aio);
}

#if defined(NNG_SUPP_SQLITE)
static int
mqtt_sqlite_cache_msg(mqtt_sock_t *s, nni_aio *aio, nni_msg *msg)
{
	nni_mqtt_sqlite_option *sqlite = mqtt_sock_get_sqlite_option(s);
	int                     rv;

	if (!sqlite_is_enabled(sqlite)) {
		return (NNG_ECLOSED);
	}
	if (nni_lmq_full(&sqlite->offline_cache)) {
		if (nni_lmq_empty(&sqlite->offline_cache)) {
			/* A zero threshold disables the in-memory cache. */
			return (NNG_EAGAIN);
		}
		if ((rv = sqlite_flush_offline_cache(sqlite)) != 0) {
			log_warn("flushing MQTT offline cache failed: %s",
			    nng_strerror(rv));
			return (rv);
		}
#ifdef NNG_ENABLE_STATS
		nni_stat_set_value(&s->msg_sqlite_cached,
		    sqlite_get_cache_msg_count(sqlite));
#endif
	}
	if ((rv = nni_lmq_put(&sqlite->offline_cache, msg)) != 0) {
		return (rv);
	}
	nni_aio_set_msg(aio, NULL);
	return (0);
}

static int
mqtt_replay_op_register(mqtt_sock_t *s, nni_aio *aio, uint16_t packet_id,
    int64_t row_id)
{
	mqtt_send_op_t *op = NNI_ALLOC_STRUCT(op);
	int             rv;

	if (op == NULL) {
		return (NNG_ENOMEM);
	}
	op->sock          = s;
	op->nsock         = s->nsock;
	op->generation    = nni_aio_generation(aio);
	op->packet_id     = packet_id;
	op->sqlite_row_id = row_id;
	nni_sock_hold(op->nsock);
	rv = nni_aio_schedule_cleanup(
	    aio, NULL, op, mqtt_send_op_cleanup);
	if (rv != 0) {
		mqtt_send_op_cleanup(op);
		return (rv);
	}
	nni_aio_set_prov_data(aio, op);
	return (0);
}

static void
mqtt_sqlite_replay_locked(mqtt_sock_t *s, mqtt_pipe_t *p)
{
	nni_mqtt_sqlite_option *sqlite = mqtt_sock_get_sqlite_option(s);
	nni_msg                *msg     = NULL;
	nni_msg                *wire    = NULL;
	int64_t                 row_id  = 0;
	uint16_t                packet_id;
	uint8_t                 qos;
	nng_mqtt_packet_type    ptype;
	int                     rv;

	if (p == NULL || p->busy || nni_atomic_get_bool(&p->closed) ||
	    !sqlite_is_enabled(sqlite) || s->sqlite_replaying) {
		return;
	}
	if (!nni_lmq_empty(&sqlite->offline_cache)) {
		if ((rv = sqlite_flush_offline_cache(sqlite)) != 0) {
			log_warn("flushing MQTT offline cache failed: %s",
			    nng_strerror(rv));
		}
#ifdef NNG_ENABLE_STATS
		else {
			nni_stat_set_value(&s->msg_sqlite_cached,
			    sqlite_get_cache_msg_count(sqlite));
		}
#endif
	}

	msg = sqlite_peek_cache_msg(sqlite, &row_id);
	if (msg == NULL) {
		return;
	}
	ptype = nni_mqtt_msg_get_packet_type(msg);
	if (ptype != NNG_MQTT_PUBLISH && ptype != NNG_MQTT_SUBSCRIBE &&
	    ptype != NNG_MQTT_UNSUBSCRIBE) {
		log_warn("dropping unsupported MQTT offline cache packet %d",
		    ptype);
		(void) sqlite_remove_cache_msg(sqlite, row_id);
		nni_msg_free(msg);
		return;
	}
	qos = ptype == NNG_MQTT_PUBLISH
	    ? nni_mqtt_msg_get_publish_qos(msg)
	    : 0;
	if (ptype == NNG_MQTT_PUBLISH && qos == 0) {
		p->sqlite_send_row_id = row_id;
		s->sqlite_replaying   = true;
		nni_msg_set_timestamp(msg, nni_clock());
		mqtt_pipe_send_msg(p, msg);
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_resend, 1);
#endif
		return;
	}

	if (nni_aio_busy(&s->sqlite_aio)) {
		/* The completion task has no callback, so waiting here is safe. */
		nni_aio_wait(&s->sqlite_aio);
	}
	if ((rv = nni_aio_begin(&s->sqlite_aio)) != 0) {
		nni_msg_free(msg);
		return;
	}

	packet_id = mqtt_msg_packet_id(msg);
	if (packet_id == 0 ||
	    nni_id_get(&s->sent_unack, packet_id) != NULL) {
		bool found = false;
		for (int i = 0; i < 65535; i++) {
			uint16_t candidate =
			    mqtt_get_next_packet_id(&s->next_packet_id);
			if (candidate != 0 &&
			    nni_id_get(&s->sent_unack, candidate) == NULL) {
				packet_id = candidate;
				found     = true;
				break;
			}
		}
		if (!found) {
			mqtt_finish_aio_error(&s->sqlite_aio, NNG_ENOSPC);
			nni_msg_free(msg);
			return;
		}
		nni_mqtt_msg_set_packet_id(msg, packet_id);
		rv = s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311
		    ? nni_mqtt_msg_encode(msg)
		    : nni_mqttv5_msg_encode(msg);
		if (rv != MQTT_SUCCESS) {
			/* Keep the durable row so a transient encoding failure
			 * can be retried later. */
			log_warn("encoding replayed MQTT offline cache msg "
			         "failed: %d",
			    rv);
			mqtt_finish_aio_error(&s->sqlite_aio, NNG_EPROTO);
			nni_msg_free(msg);
			return;
		}
	}

	if ((rv = nni_msg_dup(&wire, msg)) != 0) {
		mqtt_finish_aio_error(&s->sqlite_aio, rv);
		nni_msg_free(msg);
		return;
	}
	nni_aio_set_msg(&s->sqlite_aio, msg);
	msg = NULL;
	if ((rv = mqtt_replay_op_register(
	         s, &s->sqlite_aio, packet_id, row_id)) != 0) {
		nni_msg *owned = nni_aio_get_msg(&s->sqlite_aio);
		nni_aio_set_msg(&s->sqlite_aio, NULL);
		nni_msg_free(owned);
		nni_msg_free(wire);
		mqtt_finish_aio_error(&s->sqlite_aio, rv);
		return;
	}
	if ((rv = nni_id_set(&s->sent_unack, packet_id,
	         &s->sqlite_aio)) != 0) {
		nni_msg *owned = nni_aio_get_msg(&s->sqlite_aio);
		nni_aio_set_msg(&s->sqlite_aio, NULL);
		nni_msg_free(owned);
		nni_msg_free(wire);
		mqtt_finish_aio_error(&s->sqlite_aio, rv);
		return;
	}
	nni_msg_set_timestamp(
	    nni_aio_get_msg(&s->sqlite_aio), nni_clock());
	nni_aio_bump_count(&s->sqlite_aio,
	    nni_msg_header_len(wire) + nni_msg_len(wire));
	s->sqlite_replaying = true;
	mqtt_pipe_send_msg(p, wire);
#ifdef NNG_ENABLE_STATS
	nni_stat_inc(&s->msg_resend, 1);
#endif
}
#endif

// Should be called with the socket mutex held, and it will unlock the mutex.
// cancel_registered is true when the AIO already has this send's cancellation
// callback installed. timeout_armed is true when that callback is already
// present in the expiration queue. When cancel registration is needed,
// sock_held must carry a socket reference acquired by the caller; ownership
// transfers to the registered send operation.
static inline void
mqtt_send_msg(nni_aio *aio, mqtt_sock_t *s, bool cancel_registered,
    bool timeout_armed, bool *sock_held)
{
	mqtt_pipe_t    *p     = s->mqtt_pipe;
	uint16_t        ptype = 0, packet_id = 0;
	uint8_t         qos          = 0;
	nni_msg        *msg          = NULL;
	nni_msg        *wire         = NULL;
	nni_msg        *tmsg         = NULL;
	nni_aio        *taio         = NULL;
	mqtt_send_op_t *op           = NULL;
	bool            awaiting_ack = false;
	bool            in_unack     = false;
	int             result       = 0;
	int             rv;

	if (p == NULL || nni_atomic_get_bool(&p->closed) ||
	    nni_atomic_get_bool(&s->closed) || aio == NULL) {
		// pipe closed, should never gets here
		//  sending msg on a closed pipe
		result = NNG_ECLOSED;
		goto done;
	}
	msg = nni_aio_get_msg(aio);
	if (msg == NULL) {
		result = NNG_EPROTO;
		goto fail;
	}

	nni_msg_set_timestamp(msg, nni_clock());
	ptype = nni_mqtt_msg_get_packet_type(msg);
	switch (ptype) {
	case NNG_MQTT_CONNECT:
	case NNG_MQTT_PINGREQ:
	case NNG_MQTT_DISCONNECT:
		break;

	case NNG_MQTT_PUBLISH:
		qos = nni_mqtt_msg_get_publish_qos(msg);
		if (0 == qos) {
			break; // QoS 0 need no packet id
		}
		// FALLTHROUGH
	case NNG_MQTT_SUBSCRIBE:
	case NNG_MQTT_UNSUBSCRIBE:
		packet_id = nni_mqtt_msg_get_packet_id(msg);
		taio = nni_id_get(&s->sent_unack, packet_id);
		if (taio != NULL) {
			mqtt_send_op_t *old_op = mqtt_aio_get_op(taio);
			log_warn("Warning : msg %d lost due to "
			                "packetID duplicated!", packet_id);
			nni_id_remove(&s->sent_unack, packet_id);
			mqtt_remove_queued_send(s, old_op);
#if defined(NNG_SUPP_SQLITE)
			if ((old_op != NULL) && (old_op->sqlite_row_id != 0)) {
				nni_msg *old_msg = nni_aio_get_msg(taio);
				if (old_msg != NULL) {
					nni_aio_set_msg(taio, NULL);
					nni_msg_free(old_msg);
				}
				s->sqlite_replaying = false;
			}
#endif
			nni_aio_set_prov_data(taio, NULL);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
			mqtt_finish_aio_error(taio, NNG_ECANCELED);
		}
		/* Keep the caller message on the AIO and send an independent
		 * copy. */
		if (nni_aio_get_msg(aio) != NULL) {
			if ((rv = nni_msg_dup(&wire, msg)) != 0) {
				result = rv;
				goto fail;
			}
		} else {
			wire = msg;
		}
		if (!cancel_registered) {
			if ((rv = mqtt_aio_register_cancel(
			         aio, s, true, sock_held)) != 0) {
				result = rv;
				goto fail;
			}
		} else if (!timeout_armed) {
			if ((rv = nni_aio_arm_timeout(aio)) != 0) {
				log_warn("Starting send timeout failed, send "
				         "abort!");
				result = rv;
				goto fail;
			}
		}
		op = mqtt_aio_get_op(aio);
		if (op == NULL) {
			result = NNG_ESTATE;
			goto fail;
		}
		op->packet_id = packet_id;
		if ((rv = nni_id_set(&s->sent_unack, packet_id, aio)) != 0) {
			log_warn("QoS aio caching failed, send aborted!");
			result = rv;
			goto fail;
		}
		in_unack     = true;
		awaiting_ack = true;
		break;

	default:
		log_warn("Malformed msg dropped!");
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		result = NNG_EPROTO;
		goto fail;
	}
#if defined(NNG_SUPP_SQLITE)
	if (!awaiting_ack && p->busy && s->retry_qos_0 &&
	    ptype == NNG_MQTT_PUBLISH && qos == 0 &&
	    sqlite_is_enabled(mqtt_sock_get_sqlite_option(s))) {
		/* A queued QoS 0 publish with retry enabled belongs in the
		 * durable cache so a pipe close cannot lose it. */
		result = mqtt_sqlite_cache_msg(s, aio, msg);
		goto done;
	}
#endif
	if (!awaiting_ack) {
		/* Caller message ownership transfers only when it is handed
		 * off. */
		if (nni_aio_get_msg(aio) != NULL) {
			nni_aio_set_msg(aio, NULL);
		}
		wire = msg;
	}
	if (!p->busy) {
		nni_aio_bump_count(
		    aio, nni_msg_header_len(wire) + nni_msg_len(wire));
		mqtt_pipe_send_msg(p, wire);
		wire = NULL;
		goto done;
	}
	if (s->retry_qos_0 || awaiting_ack || qos > 0) {
		if (nni_lmq_full(&p->send_messages)) {
			log_warn("Cached Message lost! pipe is busy and lmq is full\n");
			if (nni_lmq_get(&p->send_messages, &tmsg) == 0) {
				mqtt_evict_queued_msg(s, tmsg);
			}
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
			log_info("inflight window size %d", nng_lmq_len(&p->send_messages));
#endif
		}
		if (0 != nni_lmq_put(&p->send_messages, wire)) {
			nni_msg_free(wire);
			wire = NULL;
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
			log_warn("Message lost while enqueing");
			if (awaiting_ack) {
				result = NNG_EAGAIN;
				goto fail;
			}
		} else {
			if (awaiting_ack) {
				op->queued_msg = wire;
			}
			wire = NULL;
		}
	} else {
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		nni_msg_free(wire);
		wire = NULL;
	}
done:
	nni_mtx_unlock(&s->mtx);
	if (!awaiting_ack && aio != NULL) {
		if (result != 0) {
			mqtt_finish_aio_error(aio, result);
		} else {
			nni_aio_finish(aio, 0, 0);
		}
	}
	return;

fail:
	if (in_unack) {
		(void) nni_id_remove(&s->sent_unack, packet_id);
	}
	if (wire != NULL) {
		nni_msg_free(wire);
	}
	nni_mtx_unlock(&s->mtx);
	mqtt_finish_aio_error(aio, result);
}

/* Called with the socket mutex held. */
static nni_aio *
mqtt_pop_queued_send(mqtt_sock_t *s, bool *timeout_armed)
{
	mqtt_ctx_t *ctx;
	nni_aio    *aio;
	bool        armed;

	while ((ctx = nni_list_first(&s->send_queue)) != NULL) {
		aio = ctx->saio;
		nni_list_remove(&s->send_queue, ctx);
		ctx->saio          = NULL;
		armed              = ctx->timeout_armed;
		ctx->timeout_armed = false;
#ifdef NNG_ENABLE_STATS
		if (nni_aio_get_msg(aio) != NULL) {
			nni_stat_dec(&s->msg_bytes_cached,
			    nng_msg_len(nni_aio_get_msg(aio)));
		}
#endif
		if (armed && nni_aio_get_expire(aio) <= nni_clock()) {
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
			mqtt_finish_aio_error(aio, NNG_ETIMEDOUT);
			continue;
		}
		if (timeout_armed != NULL) {
			*timeout_armed = armed;
		}
		return (aio);
	}
	return (NULL);
}

static int
mqtt_pipe_start(void *arg)
{
	mqtt_pipe_t *p = arg;
	mqtt_sock_t *s = p->mqtt_sock;
	nni_aio     *aio = NULL;
	bool         timeout_armed = false;

	nni_mtx_lock(&s->mtx);
	nni_atomic_set_bool(&p->closed, false);
	s->mqtt_pipe       = p;
	s->disconnect_code = SUCCESS;
	s->dis_prop        = NULL;
	s->connected       = true;
	p->busy            = false;
	nni_cv_wake(&s->send_ready);
#ifdef NNG_TEST_LIB
	if (mqtt_test_pipe_ready_hook != NULL) {
		mqtt_test_pipe_ready_hook(mqtt_test_pipe_ready_arg);
	}
#endif

	if ((aio = mqtt_pop_queued_send(s, &timeout_armed)) != NULL) {
		nni_pipe_recv(p->pipe, &p->recv_aio);
		mqtt_send_msg(aio, s, true, timeout_armed, NULL);
		nni_sleep_aio(s->retry, &p->time_aio);
		return (0);
	}
	nni_pipe_recv(p->pipe, &p->recv_aio);
#if defined(NNG_SUPP_SQLITE)
	mqtt_sqlite_replay_locked(s, p);
#endif
	nni_mtx_unlock(&s->mtx);
	// initiate the global resend timer
	nni_sleep_aio(s->retry, &p->time_aio);
#ifdef NNG_ENABLE_STATS
	nni_stat_inc(&s->mqtt_reconnect, 1);
#endif
	return (0);
}

static void
mqtt_pipe_stop(void *arg)
{
	mqtt_pipe_t *p = arg;
	nni_aio_stop(&p->send_aio);
	nni_aio_stop(&p->recv_aio);
	nni_aio_stop(&p->time_aio);
	log_warn("%p pipe stopped!", p->pipe);
}

static int
mqtt_pipe_close(void *arg)
{
	mqtt_pipe_t *p = arg;
	mqtt_sock_t *s = p->mqtt_sock;

	nni_mtx_lock(&s->mtx);
	nni_atomic_set_bool(&p->closed, true);
	s->mqtt_pipe = NULL;
	s->connected = false;
	nni_aio_close(&p->send_aio);
	nni_aio_close(&p->recv_aio);
	nni_aio_close(&p->time_aio);

#if defined(NNG_SUPP_SQLITE)
	/*
	 * A replayed QoS 0 message has not been acknowledged; leave its row in
	 * SQLite so a later connection can replay it again.
	 */
	if (p->sqlite_send_row_id != 0) {
		p->sqlite_send_row_id = 0;
		s->sqlite_replaying   = false;
	}
#endif
	/* The pipe queue is about to be flushed; clear stale queue pointers.
	 */
	nni_id_map_foreach(&s->sent_unack, mqtt_clear_queued_msg_cb);
	/* Tracked sends stay owned by their sent_unack AIOs and are retried
	 * after reconnect. Do not persist the queued wire copies again. */
	nni_lmq_flush(&p->send_messages);
#ifdef NNG_HAVE_MQTT_BROKER
	nni_aio     *user_aio;

	if (p->cparam == NULL) {
		nni_mtx_unlock(&s->mtx);
		return 0;
	}

	// Return disconnect event to broker, only when compiled with nanomq
	uint16_t count = 0;
	mqtt_ctx_t *ctx;
	// event msg with retain flag, only for bridging
	nni_msg *tmsg = nano_msg_notify(p->cparam, SERVER_SHUTTING_DOWN, 1, false);
	nni_msg_set_cmd_type(tmsg, CMD_DISCONNECT_EV);
	// clone once for DISCONNECT_EV state
	conn_param_clone(p->cparam);
	nni_msg_set_conn_param(tmsg, p->cparam);
	// return error to all receving aio
	// emulate disconnect notify msg as a normal publish
	while ((ctx = nni_list_first(&s->recv_queue)) != NULL) {
		nni_list_remove(&s->recv_queue, ctx);
		user_aio  = ctx->raio;
		ctx->raio = NULL;
		nni_aio_set_msg(user_aio, tmsg);
		// only return pipe closed error once for notification
		// sync action to avoid NULL conn param
		count == 0 ? nni_aio_finish_sync(user_aio, NNG_ECONNSHUT, 0)
		           : nni_aio_finish_error(user_aio, NNG_ECLOSED);
		// there should be no msg waiting
		count++;
	}
	if (count == 0) {
		log_warn("disconnect msg of bridging is lost due to no ctx on receving");
		nni_msg_free(tmsg);
		conn_param_free(p->cparam);
	}
	// particular for NanoSDK in bridging
	nni_lmq_flush_cp(&p->recv_messages, true);
	nni_id_map_foreach(&p->recv_unack, mqtt_close_unack_msg_cb);
	// choose to preserve QoS msg state cross connections
	// nni_id_map_foreach(&s->sent_unack, mqtt_close_unack_aio_cb);
#endif
	nni_mtx_unlock(&s->mtx);

	return 0;
}

// Timer callback, we use it for retransmitting.
static void
mqtt_timer_cb(void *arg)
{
	mqtt_pipe_t *p = arg;
	mqtt_sock_t *s = p->mqtt_sock;

	if (nng_aio_result(&p->time_aio) != 0) {
		log_info("Timer aio error!");
		return;
	}
	nni_mtx_lock(&s->mtx);
	if (NULL == p || nni_atomic_get_bool(&p->closed)) {
		nni_mtx_unlock(&s->mtx);
		return;
	}

	if (p->pingcnt >= s->timeout_backoff) {	// expose it
		log_warn("MQTT Timeout and disconnect");
		s->disconnect_code = KEEP_ALIVE_TIMEOUT;
		nni_mtx_unlock(&s->mtx);
		nni_pipe_close(p->pipe);
		return;
	}

	// Update left time to send pingreq
	s->timeleft -= s->retry;

	if (s->timeleft <= 0) {
		p->pingcnt ++;
		s->timeleft = s->keepalive;

		if (!p->busy && !nni_aio_busy(&p->send_aio) && p->pingmsg) {
			p->busy = true;
			// send pingreq
			nni_msg_clone(p->pingmsg);
			nni_aio_set_msg(&p->send_aio, p->pingmsg);
			log_info("PROTOCOL: mqtt_timer_cb", "send PINGREQ");
			nni_pipe_send(p->pipe, &p->send_aio);
			nni_mtx_unlock(&s->mtx);
			log_debug("Send pingreq (sock%p)(%dms)", s, s->keepalive);
			nni_sleep_aio(s->retry, &p->time_aio);
			return;
		}
	}

	// start message resending
	nni_aio *taio = NULL;
	uint16_t pid;
	taio = nni_id_get_min(&s->sent_unack, &pid);
	if (taio != NULL) {
		uint16_t        ptype;
		nni_msg        *msg  = nni_aio_get_msg(taio);
		nni_msg        *wire = NULL;
		mqtt_send_op_t *op   = mqtt_aio_get_op(taio);
		nni_time        now  = nni_clock();

		if (msg != NULL &&
		    now - nni_msg_get_timestamp(msg) > s->retry_wait) {
			ptype = nni_mqtt_msg_get_packet_type(msg);
			if (ptype == NNG_MQTT_PUBLISH) {
				uint8_t *header = nni_msg_header(msg);
				*header |= 0x08;
			}
			if ((op != NULL) && (op->queued_msg != NULL)) {
				/* A retry for this operation is already
				 * queued. */
			} else if (nni_msg_dup(&wire, msg) != 0) {
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
			} else {
				log_debug("trying to resend QoS msg %d", pid);
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_resend, 1);
#endif
				if (!p->busy) {
					p->busy = true;
					nni_aio_set_msg(&p->send_aio, wire);
					log_info("resending QoS msg %d", pid);
					nni_pipe_send(p->pipe, &p->send_aio);
					nni_msg_set_timestamp(msg, now);
					nni_mtx_unlock(&s->mtx);
					nni_sleep_aio(s->retry, &p->time_aio);
					return;
				}
				if (nni_lmq_put(&p->send_messages, wire) !=
				    0) {
					log_info("%d resend canceld due to full lmq", pid);
					nni_msg_free(wire);
#ifdef NNG_ENABLE_STATS
					nni_stat_inc(&s->msg_send_drop, 1);
#endif
				} else {
					if (op != NULL) {
						op->queued_msg = wire;
					}
				}
			}
		}
	}
#if defined(NNG_SUPP_SQLITE)
	if (!p->busy &&
	    sqlite_is_enabled(mqtt_sock_get_sqlite_option(s))) {
		mqtt_sqlite_replay_locked(s, p);
	}
#endif
	nni_mtx_unlock(&s->mtx);
	nni_sleep_aio(s->retry, &p->time_aio);
	return;
}

static void
mqtt_send_cb(void *arg)
{
	mqtt_pipe_t *p   = arg;
	mqtt_sock_t *s   = p->mqtt_sock;
	nni_aio     *aio = NULL;
	nni_msg *    msg = NULL;
	bool         timeout_armed = false;
	int          rv;

	if ((rv = nni_aio_result(&p->send_aio)) != 0) {
		// We failed to send... clean up and deal with it.
		nni_msg_free(nni_aio_get_msg(&p->send_aio));
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		nni_aio_set_msg(&p->send_aio, NULL);
		log_warn("MQTT client send error %d!", rv);
		nni_mtx_lock(&s->mtx);
#if defined(NNG_SUPP_SQLITE)
		if (p->sqlite_send_row_id != 0) {
			p->sqlite_send_row_id = 0;
			s->sqlite_replaying     = false;
		}
#endif
		if (s->disconnect_code == 0) {
			s->disconnect_code = 0x8B;
		}
		nni_mtx_unlock(&s->mtx);
		nni_pipe_close(p->pipe);
		return;
	}
	nni_mtx_lock(&s->mtx);
#if defined(NNG_SUPP_SQLITE)
	if (p->sqlite_send_row_id != 0) {
		nni_mqtt_sqlite_option *sqlite =
		    mqtt_sock_get_sqlite_option(s);
		int64_t row_id        = p->sqlite_send_row_id;
		p->sqlite_send_row_id = 0;
		s->sqlite_replaying   = false;
		if (sqlite_is_enabled(sqlite)) {
			int drv = sqlite_remove_cache_msg(sqlite, row_id);
			if (drv != 0) {
				log_error("removing sent MQTT offline cache row "
				          "failed: %s",
				    nng_strerror(drv));
			}
#ifdef NNG_ENABLE_STATS
			nni_stat_set_value(&s->msg_sqlite_cached,
			    sqlite_get_cache_msg_count(sqlite));
#endif
		}
	}
#endif
	if (s->mqtt_pipe != p || nni_atomic_get_bool(&s->closed) ||
	    nni_atomic_get_bool(&p->closed)) {
		// This occurs if the mqtt_pipe_close has been called.
		// In that case we don't want any more processing.
		nni_mtx_unlock(&s->mtx);
		return;
	}
	p->busy = false;
	nni_cv_wake(&s->send_ready);

	// Check cached ctx in nni_list first
	// these ctxs are triggered before the pipe is established
	if ((aio = mqtt_pop_queued_send(s, &timeout_armed)) != NULL) {
		log_debug("resend cached ctx");
		mqtt_send_msg(aio, s, true, timeout_armed, NULL);
		return;
	}

	if (nni_lmq_get(&p->send_messages, &msg) == 0) {
		mqtt_untrack_queued_msg(s, msg);
		p->busy = true;
		nni_aio_set_msg(&p->send_aio, msg);
		nni_pipe_send(p->pipe, &p->send_aio);
		nni_mtx_unlock(&s->mtx);
		return;
	}

#if defined(NNG_SUPP_SQLITE)
	if (sqlite_is_enabled(mqtt_sock_get_sqlite_option(s))) {
		mqtt_sqlite_replay_locked(s, p);
	}
#endif
	nni_mtx_unlock(&s->mtx);
	return;
}

static void
mqtt_recv_cb(void *arg)
{
	int          rv;
	mqtt_pipe_t *p          = arg;
	mqtt_sock_t *s          = p->mqtt_sock;
	nni_aio     *user_aio   = NULL;
	nni_msg     *cached_msg = NULL;
	nni_msg     *msg	    = NULL;
	nni_msg     *ack_msg    = NULL;
	mqtt_ctx_t  *ctx;
	mqtt_send_op_t *send_op = NULL;
#if defined(NNG_SUPP_SQLITE)
	bool sqlite_replay_acked = false;
#endif

	if ((rv = nni_aio_result(&p->recv_aio)) != 0) {
		log_warn("MQTT client recv error %d!", rv);
		nni_mtx_lock(&s->mtx);
		s->disconnect_code = 0x8B; // TODO hardcode, Different with code in v5
		nni_mtx_unlock(&s->mtx);
		nni_pipe_close(p->pipe);
		return;
	}

	nni_mtx_lock(&s->mtx);
	msg = nni_aio_get_msg(&p->recv_aio);
	ack_msg = nni_aio_get_prov_data(&p->recv_aio);
	nni_aio_set_msg(&p->recv_aio, NULL);
	nni_aio_set_prov_data(&p->recv_aio, NULL);

	if (nni_atomic_get_bool(&s->closed) ||
	    nni_atomic_get_bool(&p->closed)) {
		// free msg and dont return data when pipe is closed.
		if (msg) {
			nni_msg_free(msg);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_recv_drop, 1);
#endif
		}
		if (ack_msg) {
			nni_msg_free(ack_msg);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
		}
		nni_mtx_unlock(&s->mtx);
		return;
	}

	if (ack_msg  != NULL) {
		if (!p->busy) {
			p->busy = true;
			nni_aio_set_msg(&p->send_aio, ack_msg);
			nni_pipe_send(p->pipe, &p->send_aio);
		} else {
			if (0 != nni_lmq_put(&p->send_messages, ack_msg)) {
				log_warn("Warning! ack msg lost due to busy socket");
				nni_msg_free(ack_msg);
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
			}
		}
	}
	nni_msg_set_pipe(msg, nni_pipe_id(p->pipe));
	nni_mqtt_msg_proto_data_alloc(msg);
	if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311) {
		rv = nni_mqtt_msg_decode(msg);
		if (rv != MQTT_SUCCESS) {
			log_warn("MQTT client decode error %d %02x!", rv, nni_msg_get_type(msg));
			nni_mtx_unlock(&s->mtx);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_recv_drop, 1);
#endif
			nni_msg_free(msg);
			// close pipe directly, no DISCONNECT for MQTTv3.1.1
			nni_pipe_close(p->pipe);
			return;
		}
	} else if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v5) {
		if ((*(uint8_t *) nni_msg_header(msg) & 0xF0) == CMD_PUBLISH) {
			nni_msg_set_cmd_type(msg, CMD_PUBLISH_V5_RECV);
		}
		rv = nni_mqttv5_msg_decode(msg);
		if (rv != MQTT_SUCCESS) {
			// Msg should be clear if decode failed. We reuse it to send disconnect.
			// Or it would encode a malformed packet.
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_recv_drop, 1);
#endif
			nni_mqtt_msg_set_packet_type(msg, NNG_MQTT_DISCONNECT);
			nni_mqtt_msg_set_disconnect_reason_code(msg, rv);
			nni_mqtt_msg_set_disconnect_property(msg, NULL);
			// Composed a disconnect msg
			if ((rv = nni_mqttv5_msg_encode(msg)) != MQTT_SUCCESS) {
				log_error("Error in encoding disconnect.\n");
				nni_msg_free(msg);
				nni_mtx_unlock(&s->mtx);
				nni_pipe_close(p->pipe);
				return;
			}
			if (!p->busy) {
				p->busy = true;
				nni_aio_set_msg(&p->send_aio, msg);
				nni_pipe_send(p->pipe, &p->send_aio);
				nni_mtx_unlock(&s->mtx);
				return;
			}
			if (nni_lmq_full(&p->send_messages)) {
				nni_msg *tmsg;
				if (nni_lmq_get(&p->send_messages, &tmsg) ==
				    0) {
					mqtt_evict_queued_msg(s, tmsg);
				}
			}
			if (0 != nni_lmq_put(&p->send_messages, msg)) {
				nni_msg_free(msg);
				log_warn("Warning! DISCONNECT msg lost due to busy socket");
			}
			nni_mtx_unlock(&s->mtx);
			return;
		}
	} else {
		rv = PROTOCOL_ERROR;
		log_error("Invalid mqtt version");
		nni_mtx_unlock(&s->mtx);
		nni_msg_free(msg);
		// close pipe directly
		nni_pipe_close(p->pipe);
		return;
	}

	packet_type_t packet_type = nni_mqtt_msg_get_packet_type(msg);
	int32_t       packet_id;
	uint8_t       qos;

#ifdef NNG_HAVE_MQTT_BROKER
	if (p->cparam == NULL && packet_type != NNG_MQTT_CONNACK) {
		log_warn("Malicious action from remote broker! \
				  CONNACK shall always be the first packet.");
		nni_mtx_unlock(&s->mtx);
		nni_msg_free(msg);
		// close pipe directly
		nni_pipe_close(p->pipe);
		return;
	}
#endif
	// schedule another receive
	nni_pipe_recv(p->pipe, &p->recv_aio);

	// reset ping state
	p->pingcnt = 0;
	s->timeleft = s->keepalive;

	// state transitions
	switch (packet_type) {
	case NNG_MQTT_CONNACK:
		// return CONNACK to APP when working with broker
#ifdef NNG_HAVE_MQTT_BROKER
		nng_msg_set_cmd_type(msg, CMD_CONNACK);
		p->cparam = nni_msg_get_conn_param(msg);
		// add connack msg to app layer only for notify in broker bridge
		if (p->cparam != NULL) {
			// Get IPv4 ADDR of client
			nng_sockaddr addr;
			uint8_t     *arr;
			nng_pipe     nng_pipe;
			nng_pipe.id = nni_pipe_id(p->pipe);

			// Set keepalive
			s->keepalive = conn_param_get_keepalive(p->cparam) * 1000;
			s->timeleft  = s->keepalive;

			rv = nng_pipe_get_addr(
			    nng_pipe, NNG_OPT_REMADDR, &addr);
			arr = (uint8_t *) &addr.s_in.sa_addr;

			if (arr == NULL) {
				log_info("Fail to get IP addr from client pipe!");
			} else {
				sprintf(p->cparam->ip_addr_v4,
				    "%d.%d.%d.%d", arr[0], arr[1], arr[2],
				    arr[3]);
				log_debug("client connected! addr [%s] port [%d]\n",
				    p->cparam->ip_addr_v4, addr.s_in.sa_port);
			}

			nni_mqtt_msg_set_packet_type(msg, NNG_MQTT_CONNACK);
			//TODO is it neccessary??
			if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311) {
				rv = nni_mqtt_msg_encode(msg);
			} else if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v5) {
				rv = nni_mqttv5_msg_encode(msg);
			} else {
				rv = PROTOCOL_ERROR;
				log_error("Invalid mqtt version");
			}

			if (rv != MQTT_SUCCESS) {
				log_error("Error in encoding CONNACK.\n");
			}
			conn_param_clone(p->cparam);
			if ((ctx = nni_list_first(&s->recv_queue)) == NULL) {
				// No one waiting to receive yet, putting msg into lmq
				if (mqtt_pipe_recv_msgq_putq(p, msg) != 0)
					conn_param_free(p->cparam);
				nni_mtx_unlock(&s->mtx);
				log_info("Warning: no ctx found! CONNACK lost! plz create more ctxs!");
				return;
			}
			nni_list_remove(&s->recv_queue, ctx);
			user_aio  = ctx->raio;
			ctx->raio = NULL;
			nni_aio_set_msg(user_aio, msg);
			nni_aio_finish(user_aio, 0, 0);
			nni_mtx_unlock(&s->mtx);
			return;
		}
#endif
		nni_mtx_unlock(&s->mtx);
		return;
	case NNG_MQTT_PUBACK:
		// we have received a PUBACK, successful delivery of a QoS 1
		// FALLTHROUGH
	case NNG_MQTT_PUBCOMP:
		// we have received a PUBCOMP, successful delivery of a QoS 2
		// FALLTHROUGH
	case NNG_MQTT_SUBACK:
		// we have received a SUBACK, successful subscription
		// FALLTHROUGH
	case NNG_MQTT_UNSUBACK:
		// we have received a UNSUBACK, successful unsubscription
		packet_id  = nni_mqtt_msg_get_packet_id(msg);
		p->rid ++;
		user_aio = nni_id_get(&s->sent_unack, packet_id);
		if (user_aio != NULL) {
			send_op = mqtt_aio_get_op(user_aio);
			nni_id_remove(&s->sent_unack, packet_id);
			mqtt_remove_queued_send(s, send_op);
			// in case data race in cancel
			nni_aio_set_prov_data(user_aio, NULL);
			nni_msg *user_msg = nni_aio_get_msg(user_aio);
			nni_msg_free(user_msg);
			nni_aio_set_msg(user_aio, NULL);
#if defined(NNG_SUPP_SQLITE)
			if ((send_op != NULL) &&
			    (send_op->sqlite_row_id != 0)) {
				nni_mqtt_sqlite_option *sqlite =
				    mqtt_sock_get_sqlite_option(s);
				if (sqlite_is_enabled(sqlite)) {
					int rv = sqlite_remove_cache_msg(
					    sqlite, send_op->sqlite_row_id);
					if (rv != 0) {
						log_error(
						    "removing acknowledged MQTT "
						    "offline cache row failed: %s",
						    nng_strerror(rv));
					}
#ifdef NNG_ENABLE_STATS
					nni_stat_set_value(
					    &s->msg_sqlite_cached,
					    sqlite_get_cache_msg_count(
					        sqlite));
#endif
				}
				sqlite_replay_acked = true;
				s->sqlite_replaying = false;
			}
#endif
			if (packet_type == NNG_MQTT_SUBACK ||
			    packet_type == NNG_MQTT_UNSUBACK) {
				if ((send_op == NULL) ||
				    (send_op->sqlite_row_id == 0)) {
					nni_msg_clone(msg);
					nni_aio_set_msg(user_aio, msg);
				}
			}
			nni_aio_finish(user_aio, 0, 0);
			user_aio = NULL;
		} else
			log_warn("QoS msg ack failed %d", packet_id);
		nni_msg_free(msg);
		break;

	case NNG_MQTT_PINGRESP:
		// free msg
		nni_msg_free(msg);
		nni_mtx_unlock(&s->mtx);
		return;

	case NNG_MQTT_PUBREC:
		nni_mtx_unlock(&s->mtx);
		nni_msg_free(msg);
		return;

	case NNG_MQTT_PUBREL:
		packet_id  = nni_mqtt_msg_get_pubrel_packet_id(msg);
		cached_msg = nni_id_get(&p->recv_unack, packet_id);
		nni_msg_free(msg);
		if (cached_msg == NULL) {
			log_warn("ERROR! packet id %d not found\n", packet_id);
			break;
		}
		nni_id_remove(&p->recv_unack, packet_id);
		// return msg to user APP
		if ((ctx = nni_list_first(&s->recv_queue)) == NULL) {
			// No one waiting to receive yet, putting msg into lmq
			if (mqtt_pipe_recv_msgq_putq(p, cached_msg) != 0) {
#ifdef NNG_HAVE_MQTT_BROKER
				conn_param_free(p->cparam);
#endif
				log_warn("ERROR: no ctx found! msg queue full! QoS2 msg lost!");
			}
			nni_mtx_unlock(&s->mtx);
			return;
		}

		nni_list_remove(&s->recv_queue, ctx);
		user_aio  = ctx->raio;
		ctx->raio = NULL;
		nni_aio_set_msg(user_aio, cached_msg);
		nni_aio_finish(user_aio, 0, 0);
		nni_mtx_unlock(&s->mtx);
		return;

	case NNG_MQTT_PUBLISH:
		// we have received a PUBLISH
		qos = nni_mqtt_msg_get_publish_qos(msg);
#ifdef NNG_HAVE_MQTT_BROKER
		// clone for bridging, bind to lmq.
		conn_param_clone(p->cparam);
#endif
		nng_msg_set_cmd_type(msg, CMD_PUBLISH);
		if (2 > qos) {
			// QoS 0, successful receipt
			// QoS 1, the transport handled sending a PUBACK
			if ((ctx = nni_list_first(&s->recv_queue)) == NULL) {
				// No one waiting to receive yet, putting msg into lmq
				if (mqtt_pipe_recv_msgq_putq(p, msg) != 0) {
#ifdef NNG_HAVE_MQTT_BROKER
					conn_param_free(p->cparam);
					log_warn("Warning: no ctx found!! PUB msg lost!");
#endif
				}
				nni_mtx_unlock(&s->mtx);
				return;
			}
			nni_list_remove(&s->recv_queue, ctx);
			user_aio  = ctx->raio;
			ctx->raio = NULL;
			nni_aio_set_msg(user_aio, msg);
			nni_aio_finish(user_aio, 0, 0);
			nni_mtx_unlock(&s->mtx);
			return;
		} else {
			packet_id = nni_mqtt_msg_get_publish_packet_id(msg);
			if ((cached_msg = nni_id_get(
			         &p->recv_unack, packet_id)) != NULL) {
				// packetid already exists.
				// sth wrong with the broker replace old with new
				log_error("packet id %d duplicates, old msg lost", packet_id);
				nni_msg_free(cached_msg);
#ifdef NNG_HAVE_MQTT_BROKER
				conn_param_free(p->cparam);
#endif
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_recv_drop, 1);
#endif
				// nni_id_remove(&pipe->nano_qos_db, pid);
			}
			nni_id_set(&p->recv_unack, packet_id, msg);
		}
		break;
	case NNG_MQTT_DISCONNECT:
		if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311) {
			s->disconnect_code = NORMAL_DISCONNECTION;
		} else if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v5) {
			s->disconnect_code = *(uint8_t *)nni_msg_body(msg);
		} else {
			log_error("Invalid mqtt version");
		}
		nni_msg_free(msg);
		nni_mtx_unlock(&s->mtx);
		nni_pipe_close(p->pipe);
		return;
	default:
		// unexpected packet type, server misbehaviour
		if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311) {
			s->disconnect_code = PROTOCOL_ERROR;
		} else if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v5) {
			s->disconnect_code = MALFORMED_PACKET;
		} else {
			log_error("Invalid mqtt version");
		}
		nni_mtx_unlock(&s->mtx);
		nni_msg_free(msg);
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_recv_drop, 1);
#endif
		nni_pipe_close(p->pipe);
		return;
	}
#if defined(NNG_SUPP_SQLITE)
	if (sqlite_replay_acked && !p->busy &&
	    sqlite_is_enabled(mqtt_sock_get_sqlite_option(s))) {
		mqtt_sqlite_replay_locked(s, p);
	}
#endif
	if (user_aio) {
		nni_aio_finish(user_aio, 0, 0);
	}
	nni_mtx_unlock(&s->mtx);

	return;
}

/******************************************************************************
 *                           Context Implementation                           *
 ******************************************************************************/

static void
mqtt_ctx_init(void *arg, void *sock)
{
	mqtt_ctx_t * ctx = arg;
	mqtt_sock_t *s   = sock;

	ctx->mqtt_sock     = s;
	ctx->raio          = NULL;
	ctx->saio          = NULL;
	ctx->timeout_armed = false;
	NNI_LIST_NODE_INIT(&ctx->sqnode);
	NNI_LIST_NODE_INIT(&ctx->rqnode);
}

static void
mqtt_ctx_fini(void *arg)
{
	mqtt_ctx_t * ctx = arg;
	mqtt_sock_t *s   = ctx->mqtt_sock;
	nni_aio *    aio;

	nni_mtx_lock(&s->mtx);
	if (nni_list_active(&s->send_queue, ctx)) {
		if ((aio = ctx->saio) != NULL) {
			ctx->saio = NULL;
			ctx->timeout_armed = false;
			nni_list_remove(&s->send_queue, ctx);
			mqtt_finish_aio_error(aio, NNG_ECLOSED);
		}
	} else if (nni_list_active(&s->recv_queue, ctx)) {
		if ((aio = ctx->raio) != NULL) {
			ctx->raio = NULL;
			nni_list_remove(&s->recv_queue, ctx);
			nni_aio_finish_error(aio, NNG_ECLOSED);
		}
	}
	nni_mtx_unlock(&s->mtx);
}

static void
mqtt_cancel_send(nni_aio *aio, void *arg, int rv)
{
	mqtt_send_op_t *op = arg;
	mqtt_sock_t    *s;
	mqtt_ctx_t     *ctx;
	nni_aio        *taio = NULL;
	uint16_t        packet_id;

	if ((op == NULL) || (aio == NULL) ||
	    (nni_aio_generation(aio) != op->generation)) {
		return;
	}
	s = op->sock;
	if (rv == 0) {
		rv = NNG_ECANCELED;
	}

#ifdef NNG_TEST_LIB
	if (mqtt_test_cancel_hook != NULL) {
		mqtt_test_cancel_hook(mqtt_test_cancel_arg);
	}
#endif
	nni_mtx_lock(&s->mtx);
	NNI_LIST_FOREACH (&s->send_queue, ctx) {
		if (ctx->saio != aio) {
			continue;
		}
		ctx->saio          = NULL;
		ctx->timeout_armed = false;
		nni_list_remove(&s->send_queue, ctx);
#ifdef NNG_ENABLE_STATS
		nni_msg *msg = nni_aio_get_msg(aio);
		if (msg != NULL) {
			nni_stat_dec(&s->msg_bytes_cached, nni_msg_len(msg));
			nni_stat_inc(&s->msg_send_drop, 1);
		}
#endif
		mqtt_finish_aio_error(aio, rv);
		nni_mtx_unlock(&s->mtx);
		return;
	}
	packet_id = op->packet_id;
	if (packet_id != 0) {
		taio = nni_id_get(&s->sent_unack, packet_id);
		if (taio == aio) {
			log_warn("Warning : aio %p QoS action of msg %d is "
			         "canceled due to "
			         "timeout!",
			    taio, packet_id);
			if (nni_id_remove(&s->sent_unack, packet_id) != 0) {
				log_error(
				    "canceling aio from sent_unack failed!");
			}
			mqtt_remove_queued_send(s, op);
			bool cached = false;
#if defined(NNG_SUPP_SQLITE)
			nni_msg                *tmsg = nni_aio_get_msg(taio);
			nni_mqtt_sqlite_option *sqlite =
			    mqtt_sock_get_sqlite_option(s);
			/* A replayed record stays in SQLite until its ACK. */
			if (op->sqlite_row_id != 0) {
				if (tmsg != NULL) {
					nni_aio_set_msg(taio, NULL);
					nni_msg_free(tmsg);
				}
				s->sqlite_replaying = false;
			} else if (sqlite_is_enabled(sqlite) && tmsg != NULL &&
			    rv == NNG_ETIMEDOUT &&
			    nni_mqtt_msg_get_packet_type(tmsg) ==
			        NNG_MQTT_PUBLISH &&
			    nni_mqtt_msg_get_publish_qos(tmsg) > 0) {
				int cache_rv =
				    mqtt_sqlite_cache_msg(s, aio, tmsg);
				if (cache_rv == 0) {
					cached = true;
				} else {
					log_warn("caching timed-out MQTT "
					         "message failed: %s",
					    nng_strerror(cache_rv));
#ifdef NNG_ENABLE_STATS
					nni_stat_inc(&s->msg_send_drop, 1);
#endif
				}
			} else {
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
			}
#else
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
#endif
			if (cached) {
				nni_aio_set_prov_data(aio, NULL);
				nni_aio_finish(aio, 0, 0);
			} else {
				mqtt_finish_aio_error(aio, rv);
			}
		} else if (taio != NULL) {
			log_warn("canceling wrong aio!");
		}
	}
	nni_mtx_unlock(&s->mtx);
}

static void
mqtt_ctx_send(void *arg, nni_aio *aio)
{
	int          rv;
	mqtt_ctx_t * ctx = arg;
	mqtt_sock_t *s   = ctx->mqtt_sock;
	mqtt_pipe_t *p;
	nni_msg     *msg;
	uint8_t      qos = 0;
	uint16_t     packet_id;
	bool         sock_held = false;

	/* Wait for an older expiration callback before reusing this AIO. */
	nni_aio_wait_cancel(aio);
	if (nni_aio_begin(aio) != 0) {
		return;
	}
	nni_aio_set_prov_data(aio, NULL);

	if (nni_atomic_get_bool(&s->closed)) {
		nni_aio_finish_error(aio, NNG_ECLOSED);
		return;
	}

	/*
	 * Acquire the socket reference before taking the protocol mutex so
	 * socket lookup cannot invert the socket -> protocol lock order used
	 * by context teardown.
	 */
	nni_sock_hold(s->nsock);
	sock_held = true;

	nni_mtx_lock(&s->mtx);
	msg = nni_aio_get_msg(aio);
	if (msg == NULL) {
		nni_mtx_unlock(&s->mtx);
		nni_aio_set_msg(aio, NULL);
		nni_aio_finish_error(aio, NNG_EPROTO);
		goto done;
	}
	// set pid
	nng_mqtt_packet_type ptype = nni_mqtt_msg_get_packet_type(msg);
	switch (ptype) {
	case NNG_MQTT_PUBLISH:
		qos = nni_mqtt_msg_get_publish_qos(msg);
		if (qos == 0) {
			break;
		}
		// fall through
	case NNG_MQTT_SUBSCRIBE:
	case NNG_MQTT_UNSUBSCRIBE:
		packet_id = mqtt_get_next_packet_id(&s->next_packet_id);
		nni_mqtt_msg_set_packet_id(msg, packet_id);
		break;
	default:
		break;
	}
	// check return
	if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311) {
		rv = nni_mqtt_msg_encode(msg);
	} else if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v5) {
		rv = nni_mqttv5_msg_encode(msg);
	} else {
		log_error("Invalid mqtt version");
		rv = PROTOCOL_ERROR;
	}
	if (rv != MQTT_SUCCESS) {
		nni_mtx_unlock(&s->mtx);
		log_error("MQTT client encoding msg failed %d!", rv);
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		nni_aio_finish_error(aio, NNG_EPROTO);
		goto done;
	}
	p = s->mqtt_pipe;
	if (p == NULL || nni_atomic_get_bool(&p->closed)) {
		// connection is lost or not established yet
#if defined(NNG_SUPP_SQLITE)
		nni_mqtt_sqlite_option *sqlite =
		    mqtt_sock_get_sqlite_option(s);
		if (ptype == NNG_MQTT_PUBLISH &&
		    sqlite_is_enabled(sqlite) &&
		    (qos > 0 || s->retry_qos_0)) {
			int cache_rv = mqtt_sqlite_cache_msg(s, aio, msg);
			if (cache_rv != 0) {
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
			}
			nni_mtx_unlock(&s->mtx);
			if (cache_rv == 0) {
				nni_aio_finish(aio, 0, 0);
			} else {
				mqtt_finish_aio_error(aio, cache_rv);
			}
			goto done;
		}
#endif
		if (!nni_atomic_get_bool(&s->closed)) {
			if (!nni_list_active(&s->send_queue, ctx)) {
				bool timeout_armed =
				    !mqtt_send_uses_bridge_queue(s, aio);
				if ((rv = mqtt_aio_register_cancel(aio, s,
				         timeout_armed, &sock_held)) != 0) {
#ifdef NNG_ENABLE_STATS
					nni_stat_inc(&s->msg_send_drop, 1);
#endif
					nni_mtx_unlock(&s->mtx);
					mqtt_finish_aio_error(aio, rv);
					goto done;
				}
				// cache ctx
				ctx->saio          = aio;
				ctx->timeout_armed = timeout_armed;
				nni_list_append(&s->send_queue, ctx);
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(
				    &s->msg_bytes_cached, nng_msg_len(msg));
#endif
				nni_mtx_unlock(&s->mtx);
				log_info("client sending msg while "
				         "disconnected! ctx cached");
				goto done;
			}
		}
		if (qos > 0) {
#ifdef NNG_HAVE_MQTT_BROKER
			nng_lmq *lmq = (nng_lmq *) nni_aio_get_input(aio, 0);
			char    *btopic = (char *) nni_aio_get_input(aio, 1);
			if (lmq == NULL && s->bridge_conf != NULL) {
				lmq = s->bridge_conf->ctx_msgs;
			}
			if (lmq == NULL) {
				goto no_offline_queue;
			}
			log_debug("put msg from topic %s to lmq %p",
			    btopic != NULL ? btopic : "", lmq);
			int cache_rv = nng_lmq_put(lmq, msg);
			if (cache_rv != 0) {
				log_warn(
				    "MQTT bridge offline queue full; send "
				    "rejected!");
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
			} else {
				/* Acceptance transfers ownership to the cache. */
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(
				    &s->msg_bytes_cached, nni_msg_len(msg));
#endif
				nni_aio_set_msg(aio, NULL);
			}
			nni_mtx_unlock(&s->mtx);
			if (cache_rv == 0) {
				nni_aio_finish(aio, 0, 0);
			} else {
				mqtt_finish_aio_error(aio, cache_rv);
			}
			goto done;
		no_offline_queue:
#endif
			if (nni_atomic_get_bool(&s->closed)) {
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
				nni_mtx_unlock(&s->mtx);
				nni_aio_finish_error(aio, NNG_ECLOSED);
				goto done;
			}
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
			nni_mtx_unlock(&s->mtx);
			log_warn(
			    "MQTT send context busy and no offline queue");
			nni_aio_finish_error(aio, NNG_EBUSY);
			goto done;
		}
		log_info("Discard QoS 0 msg while disconnected!");
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		nni_mtx_unlock(&s->mtx);
		nni_aio_finish_error(aio, NNG_ECLOSED);
		goto done;
	}
	mqtt_send_msg(aio, s, false, false, &sock_held);

done:
	if (sock_held) {
		nni_sock_rele(s->nsock);
	}
}

static void
mqtt_ctx_recv(void *arg, nni_aio *aio)
{
	mqtt_ctx_t  *ctx = arg;
	mqtt_sock_t *s   = ctx->mqtt_sock;
	mqtt_pipe_t *p;
	nni_msg     *msg = NULL;

	if (nni_aio_begin(aio) != 0) {
		log_error("aio begin failed");
		return;
	}

	nni_mtx_lock(&s->mtx);
	p = s->mqtt_pipe;
	if (p == NULL) {
		goto wait;
	}
	if (nni_atomic_get_bool(&s->closed) ||
	    nni_atomic_get_bool(&p->closed)) {
		nni_mtx_unlock(&s->mtx);
		nni_aio_finish_error(aio, NNG_ECLOSED);
		return;
	}

	if (nni_lmq_get(&p->recv_messages, &msg) == 0) {
		nni_aio_set_msg(aio, msg);
		nni_mtx_unlock(&s->mtx);
		// let user gets a quick reply
		nni_aio_finish(aio, 0, nni_msg_len(msg));
		return;
	}

	// no open pipe or msg waiting
wait:
	if (ctx->raio != NULL) {
		nni_mtx_unlock(&s->mtx);
		log_error("ERROR! former aio not finished!");
		nni_aio_finish_error(aio, NNG_ESTATE);
		return;
	}
	ctx->raio = aio;
	nni_list_append(&s->recv_queue, ctx);
	nni_mtx_unlock(&s->mtx);
	return;
}

static nni_proto_pipe_ops mqtt_pipe_ops = {
	.pipe_size  = sizeof(mqtt_pipe_t),
	.pipe_init  = mqtt_pipe_init,
	.pipe_fini  = mqtt_pipe_fini,
	.pipe_start = mqtt_pipe_start,
	.pipe_close = mqtt_pipe_close,
	.pipe_stop  = mqtt_pipe_stop,
};

static nni_option mqtt_ctx_options[] = {
	{
	    .o_name = NULL,
	},
};

static nni_proto_ctx_ops mqtt_ctx_ops = {
	.ctx_size    = sizeof(mqtt_ctx_t),
	.ctx_init    = mqtt_ctx_init,
	.ctx_fini    = mqtt_ctx_fini,
	.ctx_recv    = mqtt_ctx_recv,
	.ctx_send    = mqtt_ctx_send,
	.ctx_options = mqtt_ctx_options,
};

static nni_option mqtt_sock_options[] = {
	{
	    .o_name = NNG_OPT_MQTT_DISCONNECT_REASON,
	    .o_get  = mqtt_sock_get_disconnect_code,
	},
	{
	    .o_name = NNG_OPT_MQTT_DISCONNECT_PROPERTY,
	    .o_get  = mqtt_sock_get_disconnect_prop,
	},
	{
	    .o_name = NNG_OPT_MQTT_RETRY_INTERVAL,
	    .o_set  = mqtt_sock_set_retry_interval,
	},
	{
	    .o_name = NNG_OPT_MQTT_RETRY_WAIT_TIME,
	    .o_set  = mqtt_sock_set_retry_wait,
	},
	{
	    .o_name = NNG_OPT_MQTT_RETRY_QOS_0,
	    .o_set  = mqtt_sock_set_retry_qos_0,
	},
	{
	    .o_name = NNG_OPT_MQTT_SQLITE,
	    .o_set  = mqtt_sock_set_sqlite_option,
	},
#ifdef NNG_HAVE_MQTT_BROKER
	{
	    .o_name = NNG_OPT_MQTT_BRIDGE_CONF,
	    .o_set  = mqtt_sock_set_bridge_config,
	},
#endif
	{
	    .o_name = NNG_OPT_MQTT_BRIDGE_CACHE_BYTE,
	    .o_set  = mqtt_sock_set_cached_byte,
	},
	{
	    .o_name = NNG_OPT_MQTT_BRIDGE_SEND_DROP,
	    .o_set  = mqtt_sock_set_send_drop,
	},
	{
	    .o_name = NNG_OPT_MQTT_CLIENT_PIPEID,
	    .o_get  = mqtt_sock_get_pipeid,
	},
	{
	    .o_name = NNG_OPT_MQTT_CLIENT_CONNECT_BOOL,
	    .o_get  = mqtt_sock_get_connect_status,
	},
	// terminate list
	{
	    .o_name = NULL,
	},
};

static nni_proto_sock_ops mqtt_sock_ops = {
	.sock_size    = sizeof(mqtt_sock_t),
	.sock_init    = mqtt_sock_init,
	.sock_fini    = mqtt_sock_fini,
	.sock_open    = mqtt_sock_open,
	.sock_close   = mqtt_sock_close,
	.sock_options = mqtt_sock_options,
	.sock_send    = mqtt_sock_send,
	.sock_recv    = mqtt_sock_recv,
};

static nni_proto_sock_ops mqttv5_sock_ops = {
	.sock_size    = sizeof(mqtt_sock_t),
	.sock_init    = mqttv5_sock_init,
	.sock_fini    = mqtt_sock_fini,
	.sock_open    = mqtt_sock_open,
	.sock_close   = mqtt_sock_close,
	.sock_options = mqtt_sock_options,
	.sock_send    = mqtt_sock_send,
	.sock_recv    = mqtt_sock_recv,
};

static nni_proto mqtt_proto = {
	.proto_version  = NNI_PROTOCOL_VERSION,
	.proto_self     = { NNG_MQTT_SELF, NNG_MQTT_SELF_NAME },
	.proto_peer     = { NNG_MQTT_PEER, NNG_MQTT_PEER_NAME },
	.proto_flags    = NNI_PROTO_FLAG_SNDRCV,
	.proto_sock_ops = &mqtt_sock_ops,
	.proto_pipe_ops = &mqtt_pipe_ops,
	.proto_ctx_ops  = &mqtt_ctx_ops,
};

static nni_proto mqttv5_proto = {
	.proto_version  = NNI_PROTOCOL_VERSION,
	.proto_self     = { NNG_MQTT_SELF, NNG_MQTT_SELF_NAME },
	.proto_peer     = { NNG_MQTT_PEER, NNG_MQTT_PEER_NAME },
	.proto_flags    = NNI_PROTO_FLAG_SNDRCV,
	.proto_sock_ops = &mqttv5_sock_ops,
	.proto_pipe_ops = &mqtt_pipe_ops,
	.proto_ctx_ops  = &mqtt_ctx_ops,
};

int
nng_mqtt_client_open(nng_socket *sock)
{
	return (nni_proto_open(sock, &mqtt_proto));
}

int
nng_mqttv5_client_open(nng_socket *sock)
{
	return (nni_proto_open(sock, &mqttv5_proto));
}

static int
mqtt_client_send_qos0(
    nng_socket socket, nng_msg *msg, nng_duration timeout)
{
	nni_sock *sock;
	int rv;
	if (msg == NULL || nni_msg_get_proto_data(msg) == NULL ||
	    nni_mqtt_msg_get_packet_type(msg) != NNG_MQTT_PUBLISH ||
	    nni_mqtt_msg_get_publish_qos(msg) != 0) {
		return NNG_EINVAL;
	}
	if ((rv = nni_sock_find(&sock, socket.id)) != 0) {
		return rv;
	}
	if (nni_sock_proto_ops(sock)->sock_send != mqtt_sock_send) {
		nni_sock_rele(sock);
		return NNG_ENOTSUP;
	}
	mqtt_sock_t *s = nni_sock_proto_data(sock);
	rv = s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311 ?
	    nni_mqtt_msg_encode(msg) : nni_mqttv5_msg_encode(msg);
	if (rv != MQTT_SUCCESS) {
		nni_sock_rele(sock);
		return NNG_EPROTO;
	}

	nni_mtx_lock(&s->mtx);
	nni_time expire = NNI_TIME_NEVER;
	if (timeout > 0) {
		expire = nni_clock() + (nni_time) timeout;
	}
	while (!nni_atomic_get_bool(&s->closed) &&
	    (s->mqtt_pipe == NULL || nni_atomic_get_bool(&s->mqtt_pipe->closed) ||
	        nni_pipe_is_closed(s->mqtt_pipe->pipe) || s->mqtt_pipe->busy)) {
		if (timeout == NNG_DURATION_ZERO) {
			rv = NNG_ETIMEDOUT;
			goto out;
		}
		if (timeout > 0) {
			if (nni_clock() >= expire) {
				rv = NNG_ETIMEDOUT;
				goto out;
			}
			(void) nni_cv_until(&s->send_ready, expire);
		} else {
			nni_cv_wait(&s->send_ready);
		}
	}
	if (nni_atomic_get_bool(&s->closed)) {
		rv = NNG_ECLOSED;
	} else if (timeout > 0 && nni_clock() >= expire) {
		rv = NNG_ETIMEDOUT;
	} else {
		nni_msg_set_timestamp(msg, nni_clock());
		mqtt_pipe_send_msg(s->mqtt_pipe, msg);
		rv = 0;
	}
out:
	nni_mtx_unlock(&s->mtx);
	nni_sock_rele(sock);
	return rv;
}

int
nng_mqtt_client_send_qos0(nng_socket socket, nng_msg *msg)
{
	return (mqtt_client_send_qos0(socket, msg, NNG_DURATION_INFINITE));
}

int
nng_mqtt_client_send_qos0_timeout(
    nng_socket socket, nng_msg *msg, nng_duration timeout)
{
	if (timeout < 0 && timeout != NNG_DURATION_INFINITE) {
		return (NNG_EINVAL);
	}
	return (mqtt_client_send_qos0(socket, msg, timeout));
}

#ifdef NNG_TEST_LIB
void
nni_mqtt_client_test_set_cancel_hook(nni_cb hook, void *arg)
{
	mqtt_test_cancel_hook = hook;
	mqtt_test_cancel_arg  = arg;
}

void
nni_mqtt_client_test_set_pipe_ready_hook(nni_cb hook, void *arg)
{
	mqtt_test_pipe_ready_hook = hook;
	mqtt_test_pipe_ready_arg  = arg;
}

bool
nni_mqtt_client_test_cancel_unack(nng_socket socket)
{
	nni_sock    *nsock = NULL;
	mqtt_sock_t *s     = NULL;
	mqtt_pipe_t  p     = { 0 };
	nng_aio     *aio   = NULL;
	nng_msg     *msg   = NULL;
	nng_msg        *queued = NULL;
	nng_msg     *aio_msg;
	mqtt_send_op_t *op = NULL;
	bool            ok        = false;
	bool            sock_held = false;

	if (nni_sock_find(&nsock, socket.id) != 0) {
		return (false);
	}
	s = nni_sock_proto_data(nsock);
	nni_sock_hold(nsock);
	sock_held = true;
	nni_lmq_init(&p.send_messages, 2);

	if (nng_mqtt_msg_alloc(&msg, 0) != 0) {
		goto done;
	}
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_PUBLISH);
	nng_mqtt_msg_set_publish_qos(msg, 1);
	nni_mqtt_msg_set_packet_id(msg, 1);
	if (nng_aio_alloc(&aio, NULL, NULL) != 0 || nni_aio_begin(aio) != 0) {
		goto done;
	}
	if (nni_msg_dup(&queued, msg) != 0) {
		goto done;
	}

	nni_mtx_lock(&s->mtx);
	s->mqtt_pipe = &p;
	nni_aio_set_msg(aio, msg);
	msg = NULL;
	if (nni_id_set(&s->sent_unack, 1, aio) != 0) {
		nni_mtx_unlock(&s->mtx);
		goto done;
	}
	if (mqtt_aio_register_cancel(aio, s, true, &sock_held) != 0) {
		(void) nni_id_remove(&s->sent_unack, 1);
		nni_mtx_unlock(&s->mtx);
		goto done;
	}
	if (nni_lmq_put(&p.send_messages, queued) != 0) {
		(void) nni_id_remove(&s->sent_unack, 1);
		nni_mtx_unlock(&s->mtx);
		mqtt_finish_aio_error(aio, NNG_ENOMEM);
		goto done;
	}
	op             = mqtt_aio_get_op(aio);
	op->queued_msg = queued;
	queued         = NULL;
	nni_mtx_unlock(&s->mtx);

	nng_aio_cancel(aio);
	nng_aio_wait(aio);
	ok = nng_aio_result(aio) == NNG_ECANCELED &&
	    nng_aio_get_msg(aio) != NULL && nni_lmq_empty(&p.send_messages) &&
	    nni_id_count(&s->sent_unack) == 0;

done:
	nni_mtx_lock(&s->mtx);
	s->mqtt_pipe = NULL;
	nni_mtx_unlock(&s->mtx);
	nni_lmq_fini(&p.send_messages);
	if (aio != NULL) {
		aio_msg = nni_aio_get_msg(aio);
		if (aio_msg != NULL) {
			nni_aio_set_msg(aio, NULL);
			nni_msg_free(aio_msg);
		}
		nng_aio_free(aio);
	}
	if (msg != NULL) {
		nni_msg_free(msg);
	}
	if (queued != NULL) {
		nni_msg_free(queued);
	}
	if (sock_held) {
		nni_sock_rele(nsock);
	}
	nni_sock_rele(nsock);
	return (ok);
}

bool
nni_mqtt_client_test_subscribe_when_pipe_busy(nng_socket socket)
{
	const uint16_t     pid   = 7;
	nni_sock          *nsock = NULL;
	mqtt_sock_t       *s     = NULL;
	mqtt_pipe_t        p     = { 0 };
	nng_aio           *aio   = NULL;
	nng_msg           *msg   = NULL;
	nng_msg           *aio_msg;
	nng_mqtt_topic_qos topic = {
		.qos   = 1,
		.topic = { .buf = (uint8_t *) "test",
		    .length     = strlen("test") },
	};
	bool queued   = false;
	bool ok       = false;
	bool pipe_set = false;
	bool sock_held = false;

	if (nni_sock_find(&nsock, socket.id) != 0) {
		return (false);
	}
	s = nni_sock_proto_data(nsock);
	nni_sock_hold(nsock);
	sock_held = true;
	nni_lmq_init(&p.send_messages, 2);

	if (nng_mqtt_msg_alloc(&msg, 0) != 0) {
		goto done;
	}
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_SUBSCRIBE);
	nni_mqtt_msg_set_packet_id(msg, pid);
	nni_mqtt_msg_set_subscribe_topics(msg, &topic, 1);
	if (nng_mqtt_msg_encode(msg) != MQTT_SUCCESS) {
		goto done;
	}
	if (nng_aio_alloc(&aio, NULL, NULL) != 0 || nni_aio_begin(aio) != 0) {
		goto done;
	}
	nni_aio_set_timeout(aio, 5000);
	nni_aio_set_msg(aio, msg);
	msg = NULL;

	nni_mtx_lock(&s->mtx);
	s->mqtt_pipe = &p;
	pipe_set     = true;
	p.busy       = true;
	mqtt_send_msg(aio, s, false, false, &sock_held);

	nni_mtx_lock(&s->mtx);
	queued = (nni_lmq_len(&p.send_messages) == 1) &&
	    (nni_id_get(&s->sent_unack, pid) == aio);
	nni_mtx_unlock(&s->mtx);

	if (nni_aio_busy(aio)) {
		nng_aio_cancel(aio);
		nng_aio_wait(aio);
	}

	nni_mtx_lock(&s->mtx);
	ok = queued && nni_aio_result(aio) == NNG_ECANCELED &&
	    nni_aio_get_msg(aio) != NULL && nni_lmq_empty(&p.send_messages) &&
	    nni_id_get(&s->sent_unack, pid) == NULL;
	nni_mtx_unlock(&s->mtx);

done:
	if (pipe_set) {
		nni_mtx_lock(&s->mtx);
		s->mqtt_pipe = NULL;
		nni_mtx_unlock(&s->mtx);
	}
	nni_lmq_fini(&p.send_messages);
	if (aio != NULL) {
		aio_msg = nni_aio_get_msg(aio);
		if (aio_msg != NULL) {
			nni_aio_set_msg(aio, NULL);
			nni_msg_free(aio_msg);
		}
		nng_aio_free(aio);
	}
	if (msg != NULL) {
		nni_msg_free(msg);
	}
	if (sock_held) {
		nni_sock_rele(nsock);
	}
	nni_sock_rele(nsock);
	return (ok);
}

static bool
mqtt_test_make_publish(nng_msg **msgp, uint16_t packet_id, uint8_t payload)
{
	nng_msg *msg = NULL;

	if (nng_mqtt_msg_alloc(&msg, 0) != 0) {
		return (false);
	}
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_PUBLISH);
	nng_mqtt_msg_set_publish_qos(msg, 1);
	nni_mqtt_msg_set_packet_id(msg, packet_id);
	if (nng_mqtt_msg_set_publish_topic(msg, "test/topic") != 0 ||
	    nng_mqtt_msg_set_publish_payload(msg, &payload, 1) != 0 ||
	    nng_mqtt_msg_encode(msg) != MQTT_SUCCESS) {
		nng_msg_free(msg);
		return (false);
	}
	*msgp = msg;
	return (true);
}

bool
nni_mqtt_client_test_untrack_transport_ack(nng_socket socket)
{
	nni_sock    *nsock  = NULL;
	mqtt_sock_t *s      = NULL;
	mqtt_pipe_t  p      = { 0 };
	nni_msg     *ack    = NULL;
	nni_msg     *queued = NULL;
	nni_msg     *evicted;
	size_t       unack_count;
	bool         untracked  = false;
	bool         evicted_ok = false;
	bool         ok         = false;

	if (nni_sock_find(&nsock, socket.id) != 0) {
		return (false);
	}
	s = nni_sock_proto_data(nsock);
	nni_lmq_init(&p.send_messages, 1);

	nni_mtx_lock(&s->mtx);
	s->mqtt_pipe = &p;
	p.busy       = true;
	unack_count  = nni_id_count(&s->sent_unack);

	if (nni_msg_alloc(&ack, 0) == 0 &&
	    nni_lmq_put(&p.send_messages, ack) == 0) {
		ack = NULL;
		if (nni_lmq_get(&p.send_messages, &queued) == 0) {
			/* This is the mqtt_send_cb() dequeue path. */
			mqtt_untrack_queued_msg(s, queued);
			untracked = (nni_msg_get_proto_data(queued) == NULL);
			if (nni_lmq_put(&p.send_messages, queued) == 0) {
				queued = NULL;
				if (nni_lmq_get(&p.send_messages, &evicted) ==
				    0) {
					/* Full-queue eviction path. */
					mqtt_evict_queued_msg(s, evicted);
					evicted_ok = true;
				}
			}
		}
	}
	ok = untracked && evicted_ok &&
	    nni_id_count(&s->sent_unack) == unack_count;
	s->mqtt_pipe = NULL;
	nni_mtx_unlock(&s->mtx);

	nni_lmq_fini(&p.send_messages);
	if (ack != NULL) {
		nni_msg_free(ack);
	}
	if (queued != NULL) {
		nni_msg_free(queued);
	}
	nni_sock_rele(nsock);
	return (ok);
}

bool
nni_mqtt_client_test_evicts_tracked_send(nng_socket socket)
{
	nni_sock    *nsock  = NULL;
	mqtt_sock_t *s      = NULL;
	mqtt_pipe_t  p      = { 0 };
	nng_aio     *first  = NULL;
	nng_aio     *second = NULL;
	nng_msg     *msg1   = NULL;
	nng_msg     *msg2   = NULL;
	nng_msg     *aio_msg;
	bool         sock_held   = false;
	bool         pipe_set    = false;
	bool         first_sent  = false;
	bool         second_sent = false;
	bool         ok          = false;

	if (nni_sock_find(&nsock, socket.id) != 0) {
		return (false);
	}
	s = nni_sock_proto_data(nsock);
	nni_lmq_init(&p.send_messages, 1);

	if (!mqtt_test_make_publish(&msg1, 1, 'a') ||
	    !mqtt_test_make_publish(&msg2, 2, 'b')) {
		goto done;
	}
	if (nng_aio_alloc(&first, NULL, NULL) != 0 ||
	    nni_aio_begin(first) != 0 ||
	    nng_aio_alloc(&second, NULL, NULL) != 0 ||
	    nni_aio_begin(second) != 0) {
		goto done;
	}
	nni_aio_set_msg(first, msg1);
	msg1 = NULL;
	nni_aio_set_msg(second, msg2);
	msg2 = NULL;

	nni_sock_hold(nsock);
	sock_held = true;
	nni_mtx_lock(&s->mtx);
	s->mqtt_pipe = &p;
	pipe_set     = true;
	p.busy       = true;
	mqtt_send_msg(first, s, false, false, &sock_held);
	first_sent = true;

	nni_sock_hold(nsock);
	sock_held = true;
	nni_mtx_lock(&s->mtx);
	mqtt_send_msg(second, s, false, false, &sock_held);
	second_sent = true;

	nng_aio_wait(first);
	nni_mtx_lock(&s->mtx);
	ok = nni_aio_result(first) == NNG_EAGAIN &&
	    nni_aio_get_msg(first) != NULL &&
	    nni_lmq_len(&p.send_messages) == 1 &&
	    nni_id_get(&s->sent_unack, 1) == NULL &&
	    nni_id_get(&s->sent_unack, 2) == second;
	nni_mtx_unlock(&s->mtx);

done:
	if (first_sent && nni_aio_busy(first)) {
		nng_aio_cancel(first);
		nng_aio_wait(first);
	}
	if (second_sent && nni_aio_busy(second)) {
		nng_aio_cancel(second);
		nng_aio_wait(second);
	}
	if (pipe_set) {
		nni_mtx_lock(&s->mtx);
		s->mqtt_pipe = NULL;
		nni_mtx_unlock(&s->mtx);
	}
	nni_lmq_fini(&p.send_messages);
	if (first != NULL) {
		aio_msg = nni_aio_get_msg(first);
		if (aio_msg != NULL) {
			nni_aio_set_msg(first, NULL);
			nni_msg_free(aio_msg);
		}
		nng_aio_free(first);
	}
	if (second != NULL) {
		aio_msg = nni_aio_get_msg(second);
		if (aio_msg != NULL) {
			nni_aio_set_msg(second, NULL);
			nni_msg_free(aio_msg);
		}
		nng_aio_free(second);
	}
	if (msg1 != NULL) {
		nni_msg_free(msg1);
	}
	if (msg2 != NULL) {
		nni_msg_free(msg2);
	}
	if (sock_held) {
		nni_sock_rele(nsock);
	}
	nni_sock_rele(nsock);
	return (ok);
}

#if defined(NNG_SUPP_SQLITE)
bool
nni_mqtt_client_test_pipe_close_caches_once(nng_socket socket)
{
	nni_sock           *nsock = NULL;
	mqtt_sock_t        *s     = NULL;
	mqtt_pipe_t         p;
	nng_aio            *aio = NULL;
	nng_msg            *msg = NULL;
	nng_msg            *aio_msg;
	nng_msg            *stored = NULL;
	int64_t             row_id = 0;
	uint32_t            payload_len;
	uint8_t            *payload;
	bool                queued    = false;
	bool                sock_held = false;
	bool                ok        = false;

	memset(&p, 0, sizeof(p));
	nni_atomic_init_bool(&p.closed);
	nni_atomic_set_bool(&p.closed, false);
	nni_lmq_init(&p.recv_messages, 2);
	nni_lmq_init(&p.send_messages, 2);
	nni_aio_init(&p.send_aio, NULL, NULL);
	nni_aio_init(&p.recv_aio, NULL, NULL);
	nni_aio_init(&p.time_aio, NULL, NULL);

	if (nni_sock_find(&nsock, socket.id) != 0) {
		goto done;
	}
	s = nni_sock_proto_data(nsock);
	if (s->sqlite_opt == NULL) {
		goto done;
	}
	p.mqtt_sock = s;
	p.busy      = true;

	if (!mqtt_test_make_publish(&msg, 9, 'C') ||
	    nng_aio_alloc(&aio, NULL, NULL) != 0 ||
	    nni_aio_begin(aio) != 0) {
		goto done;
	}
	nni_aio_set_timeout(aio, 50);
	nni_aio_set_msg(aio, msg);
	msg = NULL;

	nni_sock_hold(nsock);
	sock_held = true;
	nni_mtx_lock(&s->mtx);
	s->mqtt_pipe = &p;
	mqtt_send_msg(aio, s, false, false, &sock_held);

	nni_mtx_lock(&s->mtx);
	queued = nni_lmq_len(&p.send_messages) == 1 &&
	    nni_id_get(&s->sent_unack, 9) == aio;
	nni_mtx_unlock(&s->mtx);

	(void) mqtt_pipe_close(&p);
	nng_aio_wait(aio);

	nni_mtx_lock(&s->mtx);
	ok = queued && nni_aio_result(aio) == 0 &&
	    nni_aio_get_msg(aio) == NULL &&
	    nni_lmq_empty(&p.send_messages) &&
	    nni_id_count(&s->sent_unack) == 0 &&
	    nni_lmq_len(&s->sqlite_opt->offline_cache) == 1;
	if (ok) {
		ok = sqlite_flush_offline_cache(s->sqlite_opt) == 0 &&
		    nni_mqtt_qos_db_get_client_offline_msg_count(
		        s->sqlite_opt->db, s->sqlite_opt->bridge_name) == 1;
	}
	nni_mtx_unlock(&s->mtx);

	if (ok &&
	    (stored = nni_mqtt_qos_db_get_client_offline_msg(
	         s->sqlite_opt->db, &row_id, s->sqlite_opt->bridge_name)) !=
	        NULL) {
		payload = nni_mqtt_msg_get_publish_payload(
		    stored, &payload_len);
		ok = row_id != 0 && payload != NULL && payload_len == 1 &&
		    payload[0] == 'C';
	}
	if (stored == NULL) {
		ok = false;
	}

done:
	if (aio != NULL) {
		aio_msg = nni_aio_get_msg(aio);
		if (aio_msg != NULL) {
			nni_aio_set_msg(aio, NULL);
			nni_msg_free(aio_msg);
		}
		nng_aio_free(aio);
	}
	if (stored != NULL) {
		nni_msg_free(stored);
	}
	if (msg != NULL) {
		nni_msg_free(msg);
	}
	nni_aio_fini(&p.send_aio);
	nni_aio_fini(&p.recv_aio);
	nni_aio_fini(&p.time_aio);
	nni_lmq_fini(&p.send_messages);
	nni_lmq_fini(&p.recv_messages);
	if (sock_held) {
		nni_sock_rele(nsock);
	}
	if (nsock != NULL) {
		nni_sock_rele(nsock);
	}
	return (ok);
}
#endif
#endif
