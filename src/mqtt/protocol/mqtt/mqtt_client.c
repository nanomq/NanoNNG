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

// nng_sendmsg callers keep their request on error. Release the protocol's
// request only for asynchronous sends that do not return a reply.
static void
mqtt_finish_send_error(nni_aio *aio, int rv)
{
	if (!nni_aio_is_sendmsg(aio)) {
		nni_msg_free(nni_aio_get_msg(aio));
		nni_aio_set_msg(aio, NULL);
	}
	nni_aio_finish_error(aio, rv);
}

#ifdef NNG_HAVE_MQTT_BROKER
// The bridge queue can outlive the failed send. Leave the AIO's reference alone.
static int
mqtt_cache_msg(nni_lmq *queue, nni_msg *msg)
{
	int rv;

	nni_msg_clone(msg);
	if ((rv = nni_lmq_put(queue, msg)) != 0) {
		nni_msg_free(msg);
	}
	return rv;
}
#endif

// Reconnect, close and cancellation all remove sends under the socket lock.
static nni_aio *
mqtt_dequeue_send(mqtt_ctx_t *ctx)
{
	mqtt_sock_t *s   = ctx->mqtt_sock;
	nni_aio     *aio = ctx->saio;

	nni_list_remove(&s->send_queue, ctx);
	ctx->saio = NULL;
#ifdef NNG_ENABLE_STATS
	nni_stat_dec(&s->msg_bytes_cached, nni_msg_len(nni_aio_get_msg(aio)));
#endif
	return (aio);
}

static void
mqtt_sock_close(void *arg)
{
	mqtt_sock_t *s = arg;
	mqtt_ctx_t * ctx;
	nni_aio *    aio;
	nni_list     pending;
	uint32_t     cursor = 0;
	void        *entry;

	nni_aio_list_init(&pending);
	nni_mtx_lock(&s->mtx);
	nni_atomic_set_bool(&s->closed, true);
	nni_cv_wake(&s->send_ready);
	if (s->mqtt_pipe != NULL)
		nni_atomic_set_bool(&s->mqtt_pipe->closed, true);
	// clean ctx queue when pipe was closed.
	while ((ctx = nni_list_first(&s->send_queue)) != NULL) {
		aio = mqtt_dequeue_send(ctx);
		nni_aio_set_prov_data(aio, NULL);
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		mqtt_finish_send_error(aio, NNG_ECLOSED);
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
	// Detach pending sends under the same lock as ACK and cancellation.
	// Removing individual IDs while visiting could resize the map.
	while (nni_id_visit(&s->sent_unack, NULL, &entry, &cursor)) {
		aio = entry;
		nni_aio_set_prov_data(aio, NULL);
		nni_aio_list_append(&pending, aio);
	}
	nni_id_map_fini(&s->sent_unack);
	nni_mtx_unlock(&s->mtx);

	while ((aio = nni_list_first(&pending)) != NULL) {
		nni_aio_list_remove(aio);
		mqtt_finish_send_error(aio, NNG_ECLOSED);
	}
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

static bool
mqtt_is_subscription(packet_type_t type)
{
	return (type == NNG_MQTT_SUBSCRIBE || type == NNG_MQTT_UNSUBSCRIBE);
}

// The context may be gone by the time cancellation runs. Identify this
// request by socket and packet ID across both the queue and the ACK wait.
static int
mqtt_schedule_send(mqtt_sock_t *s, nni_aio *aio, uint16_t packet_id)
{
	uint64_t key = ((uint64_t) packet_id << 32) | nni_sock_id(s->nsock);
	int rv = nni_aio_schedule(
	    aio, mqtt_cancel_send, (void *) (uintptr_t) key);

	// A 32-bit callback argument only has room for the socket ID.
	if (rv == 0 && sizeof(uintptr_t) == sizeof(uint32_t)) {
		nni_aio_set_prov_data(aio, (void *) (uintptr_t) packet_id);
	}
	return (rv);
}

// Called with the socket locked. Releases the lock before returning.
static inline void
mqtt_send_msg(nni_aio *aio, mqtt_sock_t *s, bool from_queue)
{
	mqtt_pipe_t *    p     = s->mqtt_pipe;
	uint16_t         ptype = 0, packet_id = 0;
	uint8_t          qos   = 0;
	nni_msg *        msg   = NULL;
	nni_msg *        tmsg  = NULL;
	nni_aio *        taio  = NULL;
	bool             awaiting_ack = false;

	if (p == NULL || nni_atomic_get_bool(&p->closed) ||
	    nni_atomic_get_bool(&s->closed) || aio == NULL) {
		// pipe closed, should never gets here
		//  sending msg on a closed pipe
		goto out;
	}
	msg = nni_aio_get_msg(aio);
	NNI_ASSERT(msg != NULL);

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
			log_warn("Warning : msg %d lost due to "
			                "packetID duplicated!", packet_id);
			nni_id_remove(&s->sent_unack, packet_id);
			nni_aio_set_prov_data(taio, NULL);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
			mqtt_finish_send_error(taio, NNG_ECANCELED);
		}
		if (0 != nni_id_set(&s->sent_unack, packet_id, aio)) {
			// No ACK can complete this request. Do not pass it to the pipe.
			log_warn("QoS aio caching failed");
			nni_aio_set_prov_data(aio, NULL);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
			nni_mtx_unlock(&s->mtx);
			mqtt_finish_send_error(aio, NNG_ECANCELED);
			return;
		} else {
			int rv;
			// Queued SUB/UNSUB keep their original deadline. Publish
			// timeouts still start when the pipe becomes available.
			if ((!from_queue || !mqtt_is_subscription(ptype)) &&
			    (rv = mqtt_schedule_send(s, aio, packet_id)) != 0) {
				log_warn("Cancel_Func scheduling failed, send abort!");
				nni_id_remove(&s->sent_unack, packet_id);
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
				nni_mtx_unlock(&s->mtx);
				if (ptype == NNG_MQTT_SUBSCRIBE) {
					// Async subscribers also expect the original request.
					nni_aio_finish_error(aio, rv);
				} else {
					mqtt_finish_send_error(aio, rv);
				}
				return;
			}
			nni_msg_clone(msg);
			awaiting_ack = true;
		}
		break;

	default:
		log_warn("Malformed msg dropped!");
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		nni_mtx_unlock(&s->mtx);
		mqtt_finish_send_error(aio, NNG_EPROTO);
		return;
	}
	if (!awaiting_ack) {
		nni_aio_set_msg(aio, NULL);
	}
	if (!p->busy) {
		nni_aio_bump_count(
		    aio, nni_msg_header_len(msg) + nni_msg_len(msg));
		mqtt_pipe_send_msg(p, msg);
		goto out;
	}
	if (qos > 0 || mqtt_is_subscription(ptype) ||
	    (s->retry_qos_0 && !nni_lmq_full(&p->send_messages))) {
		if (nni_lmq_full(&p->send_messages) &&
		    nni_lmq_get(&p->send_messages, &tmsg) == 0) {
			log_warn("Cached Message lost! pipe is busy and lmq is full\n");
			nni_msg_free(tmsg);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
			log_info("inflight window size %d", nng_lmq_len(&p->send_messages));
#endif
		}
		if (0 != nni_lmq_put(&p->send_messages, msg)) {
			nni_msg_free(msg);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
			log_warn("Message lost while enqueing");
		}
	} else {
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		nni_msg_free(msg);
	}
out:
	nni_mtx_unlock(&s->mtx);
	if (!awaiting_ack && aio != NULL) {
		nni_aio_finish(aio, 0, 0);
	}
	return;
}

static int
mqtt_pipe_start(void *arg)
{
	mqtt_pipe_t *p = arg;
	mqtt_sock_t *s = p->mqtt_sock;
	mqtt_ctx_t  *c = NULL;

	nni_mtx_lock(&s->mtx);
	nni_atomic_set_bool(&p->closed, false);
	s->mqtt_pipe       = p;
	s->disconnect_code = SUCCESS;
	s->dis_prop        = NULL;
	s->connected       = true;
	p->busy            = false;
	nni_cv_wake1(&s->send_ready);

	if ((c = nni_list_first(&s->send_queue)) != NULL) {
		nni_aio *aio = mqtt_dequeue_send(c);
		nni_pipe_recv(p->pipe, &p->recv_aio);
		mqtt_send_msg(aio, s, true);
		nni_sleep_aio(s->retry, &p->time_aio);
		return (0);
	}
	nni_pipe_recv(p->pipe, &p->recv_aio);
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
	// flush to disk
	if (sqlite_is_enabled(s->sqlite_opt) && !nni_lmq_empty(&p->send_messages)) {
		log_info("cached msg into sqlite");
		sqlite_flush_lmq(s->sqlite_opt, &p->send_messages);
#ifdef NNG_ENABLE_STATS
		nni_stat_set_value(&s->msg_sqlite_cached,
			sqlite_get_cache_msg_count(s->sqlite_opt));
#endif
	}
#endif
	nni_lmq_flush(&p->send_messages);
#ifdef NNG_HAVE_MQTT_BROKER
	nni_aio     *user_aio;

	if (p->cparam == NULL) {
		nni_mtx_unlock(&s->mtx);
		return 0;
	}

	// Return disconnect event to broker, only when compiled with nanomq
	bool notified = false;
	mqtt_ctx_t *ctx;
	nni_msg *tmsg = nano_msg_notify(p->cparam, SERVER_SHUTTING_DOWN, 0, false);
	if (tmsg != NULL) {
		nni_msg_set_cmd_type(tmsg, CMD_DISCONNECT_EV);
		// The one notification recipient owns this connection reference.
		conn_param_clone(p->cparam);
		nni_msg_set_conn_param(tmsg, p->cparam);
	}
	// return error to all receving aio
	// emulate disconnect notify msg as a normal publish
	while ((ctx = nni_list_first(&s->recv_queue)) != NULL) {
		nni_list_remove(&s->recv_queue, ctx);
		user_aio  = ctx->raio;
		ctx->raio = NULL;
		if (!notified && tmsg != NULL) {
			notified = true;
			nni_aio_set_msg(user_aio, tmsg);
			// The receiver may rearm its context and take s->mtx.
			nni_aio_finish(user_aio, NNG_ECONNSHUT, 0);
		} else {
			// Error-only receivers must never borrow that message.
			nni_aio_set_msg(user_aio, NULL);
			nni_aio_finish_error(user_aio, NNG_ECLOSED);
		}
	}
	if (!notified && tmsg != NULL) {
		log_warn("disconnect msg of bridging is lost due to no ctx on receving");
		nni_msg_free(tmsg);
		conn_param_free(p->cparam);
	}
	// particular for NanoSDK in bridging
	nni_lmq_flush_cp(&p->recv_messages, true);
	nni_id_map_foreach(&p->recv_unack, mqtt_close_unack_msg_cb);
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

	if (s->keepalive != 0 && p->pingcnt >= s->timeout_backoff) {
		log_warn("MQTT Timeout and disconnect");
		s->disconnect_code = KEEP_ALIVE_TIMEOUT;
		nni_mtx_unlock(&s->mtx);
		nni_pipe_close(p->pipe);
		return;
	}

	// Update left time to send pingreq
	if (s->keepalive != 0) {
		s->timeleft -= s->retry;
	}

	if (s->keepalive != 0 && s->timeleft <= 0) {
		p->pingcnt ++;
		s->timeleft = s->keepalive;

		if (!p->busy && !nni_aio_busy(&p->send_aio) && p->pingmsg) {
			p->busy = true;
			// send pingreq
			nni_msg_clone(p->pingmsg);
			nni_aio_set_msg(&p->send_aio, p->pingmsg);
			log_debug("PROTOCOL: send PINGREQ");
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
		uint16_t ptype;
		nni_msg *msg  = nni_aio_get_msg(taio);
		nni_time now  = nni_clock();
		nni_time time = now - nni_msg_get_timestamp(msg);
		if (time > s->retry_wait && msg != NULL) {
			ptype = nni_mqtt_msg_get_packet_type(msg);
			if (ptype == NNG_MQTT_PUBLISH) {		
				uint8_t *header = nni_msg_header(msg);
				*header |= 0X08;
			}
			log_debug("trying to resend QoS msg %d", pid);
			nni_msg_clone(msg);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_resend, 1);
#endif
			if (!p->busy) {
				p->busy = true;
				nni_aio_set_msg(&p->send_aio, msg);
				log_info("resending QoS msg %d", pid);
				nni_pipe_send(p->pipe, &p->send_aio);
				nni_msg_set_timestamp(msg, now);
				nni_mtx_unlock(&s->mtx);
				nni_sleep_aio(s->retry, &p->time_aio);
				return;
			} else {
				if (nni_lmq_put(&p->send_messages, msg) != 0) {
					log_info("%d resend canceld due to full lmq", pid);
					nni_msg_free(msg);
#ifdef NNG_ENABLE_STATS
					nni_stat_inc(&s->msg_send_drop, 1);
#endif
				}
			}
		}
	}
#if defined(NNG_SUPP_SQLITE)
	if (!p->busy) {
		nni_msg     *msg = NULL;
		nni_mqtt_sqlite_option *sqlite =
		    mqtt_sock_get_sqlite_option(s);
		if (sqlite_is_enabled(sqlite)) {
			if (!nni_lmq_empty(&sqlite->offline_cache)) {
				sqlite_flush_offline_cache(sqlite);
			}
			if (NULL != (msg = sqlite_get_cache_msg(sqlite))) {
				p->busy = true;
				nni_aio_set_msg(&p->send_aio, msg);
				log_info("resend sqlite msg");
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_resend, 1);
				nni_stat_set_value(&s->msg_sqlite_cached,
				    sqlite_get_cache_msg_count(sqlite));
#endif
				nni_pipe_send(p->pipe, &p->send_aio);
				nni_mtx_unlock(&s->mtx);
				nni_sleep_aio(s->retry, &p->time_aio);
				return;
			}
		}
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
	mqtt_ctx_t * c   = NULL;
	nni_msg *    msg = NULL;
	int          rv;

	if ((rv = nni_aio_result(&p->send_aio)) != 0) {
		// We failed to send... clean up and deal with it.
		nni_msg_free(nni_aio_get_msg(&p->send_aio));
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		nni_aio_set_msg(&p->send_aio, NULL);
		log_warn("MQTT client send error %d!", rv);
		if (s->disconnect_code == 0)
			s->disconnect_code = 0x8B;
		nni_pipe_close(p->pipe);
		return;
	}
	nni_mtx_lock(&s->mtx);
	if (s->mqtt_pipe != p || nni_atomic_get_bool(&s->closed) ||
	    nni_atomic_get_bool(&p->closed)) {
		// This occurs if the mqtt_pipe_close has been called.
		// In that case we don't want any more processing.
		nni_mtx_unlock(&s->mtx);
		return;
	}
	p->busy = false;
	nni_cv_wake1(&s->send_ready);

	// Check cached ctx in nni_list first
	// these ctxs are triggered before the pipe is established
	if ((c = nni_list_first(&s->send_queue)) != NULL) {
		log_debug("resend cached ctx");
		mqtt_send_msg(mqtt_dequeue_send(c), s, true);
		return;
	}

	if (nni_lmq_get(&p->send_messages, &msg) == 0) {
		p->busy = true;
		nni_aio_set_msg(&p->send_aio, msg);
		nni_pipe_send(p->pipe, &p->send_aio);
		nni_mtx_unlock(&s->mtx);
		return;
	}

	nni_mtx_unlock(&s->mtx);
	return;
}

// PUBACK and PUBCOMP may omit the reason code. Subscription replies
// carry one result per topic, except for MQTT 3.1.1 UNSUBACK.
static int
mqtt_ack_result(mqtt_sock_t *s, packet_type_t type, nni_msg *msg)
{
	const uint8_t *codes;
	uint32_t       count;

	if (type == NNG_MQTT_SUBACK) {
		codes = nni_mqtt_msg_get_suback_return_codes(msg, &count);
	} else if (s->mqtt_ver != MQTT_PROTOCOL_VERSION_v5) {
		return (0);
	} else if (type == NNG_MQTT_UNSUBACK) {
		codes = nni_mqtt_msg_get_unsuback_return_codes(msg, &count);
	} else {
		const uint8_t *body = nni_msg_body(msg);
		return (nni_msg_len(msg) > 2 && body[2] >= UNSPECIFIED_ERROR
		        ? NNG_EPROTO : 0);
	}
	for (uint32_t i = 0; i < count; i++) {
		if (codes[i] >= UNSPECIFIED_ERROR) {
			return (NNG_EPROTO);
		}
	}
	return (0);
}

// The socket lock serializes acknowledgments with send cancellation.
static void
mqtt_finish_ack(mqtt_sock_t *s, uint16_t id, nni_aio *aio, nni_msg *reply,
    int rv)
{
	nni_id_remove(&s->sent_unack, id);
	nni_aio_set_prov_data(aio, NULL);
	if (nni_aio_is_sendmsg(aio)) {
		// sendmsg callers retain their request on error and cannot
		// collect a SUBACK or UNSUBACK from the internal AIO.
		nni_msg_free(reply);
		reply = NULL;
		if (rv != 0) {
			nni_aio_finish_error(aio, rv);
			return;
		}
	}
	nni_msg_free(nni_aio_get_msg(aio));
	nni_aio_set_msg(aio, reply);
	nni_aio_finish(aio, rv, 0);
}

// A complete PUBACK can reach us after pipe_close. The transport already
// validated the body. Resolve only the matching QoS 1 send, without
// restarting I/O or changing the state of a replacement pipe.
static bool
mqtt_finish_closed_puback(mqtt_sock_t *s, nni_msg *msg)
{
	uint16_t id;
	nni_aio *aio;
	nni_msg *sent;

	if (s->mqtt_pipe != NULL || nni_msg_header_len(msg) < 2 ||
	    *(uint8_t *) nni_msg_header(msg) != CMD_PUBACK ||
	    nni_msg_len(msg) < 2 ||
	    (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311 && nni_msg_len(msg) != 2)) {
		return (false);
	}
	NNI_GET16((uint8_t *) nni_msg_body(msg), id);
	if ((aio = nni_id_get(&s->sent_unack, id)) == NULL ||
	    (sent = nni_aio_get_msg(aio)) == NULL ||
	    nni_mqtt_msg_get_packet_type(sent) != NNG_MQTT_PUBLISH ||
	    nni_mqtt_msg_get_publish_qos(sent) != 1) {
		return (false);
	}
	mqtt_finish_ack(s, id, aio, NULL,
	    mqtt_ack_result(s, NNG_MQTT_PUBACK, msg));
	return (true);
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

	if ((rv = nni_aio_result(&p->recv_aio)) != 0) {
		log_warn("MQTT client recv error %d!", rv);
		s->disconnect_code = 0x8B; // TODO hardcode, Different with code in v5
		nni_pipe_close(p->pipe);
		return;
	}

	nni_mtx_lock(&s->mtx);
	msg = nni_aio_get_msg(&p->recv_aio);
	ack_msg = nni_aio_get_prov_data(&p->recv_aio);
	nni_aio_set_msg(&p->recv_aio, NULL);
	nni_aio_set_prov_data(&p->recv_aio, NULL);

	bool sock_closed = nni_atomic_get_bool(&s->closed);
	if (sock_closed || nni_atomic_get_bool(&p->closed)) {
		if (!sock_closed && msg != NULL && ack_msg == NULL &&
		    mqtt_finish_closed_puback(s, msg)) {
			nni_msg_free(msg);
			nni_mtx_unlock(&s->mtx);
			return;
		}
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
			nni_msg *tmsg;
			if (nni_lmq_full(&p->send_messages) &&
			    nni_lmq_get(&p->send_messages, &tmsg) == 0) {
				nni_msg_free(tmsg);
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

	// state transitions
	switch (packet_type) {
	case NNG_MQTT_CONNACK:
		// return CONNACK to APP when working with broker
#ifdef NNG_HAVE_MQTT_BROKER
		nng_msg_set_cmd_type(msg, CMD_CONNACK);
		p->cparam = nni_msg_get_conn_param(msg);
		// add connack msg to app layer only for notify in broker bridge
		if (p->cparam != NULL) {
			// Report IPC endpoints separately from IPv4 peers.
			nng_sockaddr addr;
			nng_pipe     nng_pipe;
			nng_pipe.id = nni_pipe_id(p->pipe);

			// Set keepalive
			s->keepalive = conn_param_get_keepalive(p->cparam) * 1000;
			s->timeleft  = s->keepalive;

			rv = nng_pipe_get_addr(
			    nng_pipe, NNG_OPT_REMADDR, &addr);
			if (rv != 0) {
				log_warn("Fail to get peer address from client pipe!");
			} else if (addr.s_family == NNG_AF_IPC) {
				snprintf(p->cparam->ip_addr_v4,
				    sizeof(p->cparam->ip_addr_v4), "%s", "uds");
			} else if (addr.s_family == NNG_AF_INET) {
				const uint8_t *arr = (const uint8_t *) &addr.s_in.sa_addr;
				snprintf(p->cparam->ip_addr_v4,
				    sizeof(p->cparam->ip_addr_v4),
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
	case NNG_MQTT_PUBCOMP:
	case NNG_MQTT_SUBACK:
	case NNG_MQTT_UNSUBACK:
		p->pingcnt = 0;
		s->timeleft = s->keepalive;
		packet_id  = nni_mqtt_msg_get_packet_id(msg);
		p->rid ++;
		user_aio = nni_id_get(&s->sent_unack, packet_id);
		if (user_aio != NULL) {
			nni_msg *reply = NULL;
			rv = mqtt_ack_result(s, packet_type, msg);
			if (packet_type == NNG_MQTT_SUBACK ||
			    packet_type == NNG_MQTT_UNSUBACK) {
				reply = msg;
				msg   = NULL;
			}
			mqtt_finish_ack(s, packet_id, user_aio, reply, rv);
			user_aio = NULL;
		} else
			log_warn("QoS msg ack failed %d", packet_id);
		nni_msg_free(msg);
		break;

	case NNG_MQTT_PINGRESP:
		// free msg
		nni_msg_free(msg);
		p->pingcnt = 0;
		s->timeleft = s->keepalive;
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
		if (qos > 0) {
			// Only QoS 1 and 2 require an outbound acknowledgment.
			p->pingcnt = 0;
			s->timeleft = s->keepalive;
		}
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
		nni_mtx_unlock(&s->mtx);
		if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v311) {
			s->disconnect_code = PROTOCOL_ERROR;
		} else if (s->mqtt_ver == MQTT_PROTOCOL_VERSION_v5) {
			s->disconnect_code = MALFORMED_PACKET;
		} else {
			log_error("Invalid mqtt version");
		}
		nni_msg_free(msg);
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_recv_drop, 1);
#endif
		nni_pipe_close(p->pipe);
		return;
	}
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

	ctx->mqtt_sock = s;
	ctx->raio      = NULL;
	ctx->saio      = NULL;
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
		aio = mqtt_dequeue_send(ctx);
		nni_aio_set_prov_data(aio, NULL);
		nni_aio_finish_error(aio, NNG_ECLOSED);
	}
	if (nni_list_active(&s->recv_queue, ctx)) {
		if ((aio = ctx->raio) != NULL) {
			ctx->raio = NULL;
			nni_list_remove(&s->recv_queue, ctx);
			nni_aio_finish_error(aio, NNG_ECLOSED);
		}
	}
	nni_mtx_unlock(&s->mtx);
}

// Called with s->mtx held. Subscription requests must never be replayed as data.
static void
mqtt_cache_or_drop_locked(mqtt_sock_t *s, nni_aio *aio, bool cache)
{
#ifdef NNG_SUPP_SQLITE
	nni_mqtt_sqlite_option *sqlite = s->sqlite_opt;
	nni_msg                *msg    = nni_aio_get_msg(aio);

	if (!cache || !sqlite_is_enabled(sqlite) || msg == NULL ||
	    nni_mqtt_msg_get_packet_type(msg) != NNG_MQTT_PUBLISH) {
		goto drop;
	}
	if (nni_lmq_put(&sqlite->offline_cache, msg) != 0) {
		log_warn("MQTT offline cache full, dropping publish");
		goto drop;
	}
	// Only sendmsg needs a separate reference after a successful enqueue.
	if (nni_aio_is_sendmsg(aio)) {
		nni_msg_clone(msg);
	} else {
		nni_aio_set_msg(aio, NULL);
	}
	if (nni_lmq_full(&sqlite->offline_cache)) {
		sqlite_flush_offline_cache(sqlite);
#ifdef NNG_ENABLE_STATS
		nni_stat_set_value(&s->msg_sqlite_cached,
		    sqlite_get_cache_msg_count(sqlite));
#endif
	}
	return;
drop:
#else
	NNI_ARG_UNUSED(aio);
	NNI_ARG_UNUSED(cache);
#endif
#ifdef NNG_ENABLE_STATS
	nni_stat_inc(&s->msg_send_drop, 1);
#else
	NNI_ARG_UNUSED(s);
#endif
}

static void
mqtt_cancel_send(nni_aio *aio, void *arg, int rv)
{
	nni_sock    *sock;
	mqtt_sock_t *s;
	uint64_t     key = (uintptr_t) arg;
	uint16_t     packet_id = (uint16_t) (key >> 32);

	// Expiry holds the AIO alive, but the socket may already be gone.
	if (nni_sock_find(&sock, (uint32_t) key) != 0) {
		return;
	}
	if (nni_sock_proto_ops(sock)->sock_send != mqtt_sock_send) {
		nni_sock_rele(sock);
		return;
	}
	s = nni_sock_proto_data(sock);
	nni_mtx_lock(&s->mtx);
	if (nni_atomic_get_bool(&s->closed)) {
		goto out;
	}
	if (sizeof(uintptr_t) == sizeof(uint32_t)) {
		packet_id = (uint16_t) (uintptr_t) nni_aio_get_prov_data(aio);
	}
	if (packet_id == 0 || nni_id_get(&s->sent_unack, packet_id) != aio) {
		mqtt_ctx_t *ctx;
		NNI_LIST_FOREACH (&s->send_queue, ctx) {
			if (ctx->saio != aio) {
				continue;
			}
			// A completed AIO may already be in use for another send.
			nni_msg *msg = nni_aio_get_msg(aio);
			if (!mqtt_is_subscription(nni_mqtt_msg_get_packet_type(msg)) ||
			    nni_mqtt_msg_get_packet_id(msg) != packet_id) {
				break;
			}
			mqtt_dequeue_send(ctx);
			nni_aio_set_prov_data(aio, NULL);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
			mqtt_finish_send_error(aio, rv);
			break;
		}
		goto out;
	}
	nni_id_remove(&s->sent_unack, packet_id);
	nni_aio_set_prov_data(aio, NULL);
	if (rv == NNG_ETIMEDOUT) {
		log_warn("MQTT acknowledgment timed out for packet %u", packet_id);
	}
	mqtt_cache_or_drop_locked(s, aio, rv == NNG_ETIMEDOUT);
	mqtt_finish_send_error(aio, NNG_ECANCELED);
out:
	nni_mtx_unlock(&s->mtx);
	nni_sock_rele(sock);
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

	if (nni_aio_begin(aio) != 0) {
		return;
	}

	nni_mtx_lock(&s->mtx);
	if (nni_atomic_get_bool(&s->closed)) {
		nni_mtx_unlock(&s->mtx);
		nni_aio_finish_error(aio, NNG_ECLOSED);
		return;
	}

	msg = nni_aio_get_msg(aio);
	if (msg == NULL) {
		nni_mtx_unlock(&s->mtx);
		nni_aio_set_msg(aio, NULL);
		nni_aio_finish_error(aio, NNG_EPROTO);
		return;
	}
	//set pid
	nng_mqtt_packet_type ptype = nni_mqtt_msg_get_packet_type(msg);
	switch (ptype)
	{
	case NNG_MQTT_PUBLISH:
		qos = nni_mqtt_msg_get_publish_qos(msg);
		if (qos == 0) {
			break;
		}
		// fall through
	case NNG_MQTT_SUBSCRIBE:
	case NNG_MQTT_UNSUBSCRIBE:
		// Skip in-flight IDs on wrap while a free ID exists.
		do {
			packet_id = mqtt_get_next_packet_id(&s->next_packet_id);
		} while (nni_id_get(&s->sent_unack, packet_id) != NULL &&
		    nni_id_count(&s->sent_unack) < UINT16_MAX);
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
		log_error("MQTT client encoding msg failed %d!", rv);
#ifdef NNG_ENABLE_STATS
		nni_stat_inc(&s->msg_send_drop, 1);
#endif
		nni_mtx_unlock(&s->mtx);
		mqtt_finish_send_error(aio, NNG_EPROTO);
		return;
	}
	p = s->mqtt_pipe;
	if (p == NULL || nni_atomic_get_bool(&p->closed)) {
		// Connection is lost or not established yet.
#ifdef NNG_SUPP_SQLITE
		if (sqlite_is_enabled(s->sqlite_opt) && (qos > 0 || s->retry_qos_0)) {
			mqtt_cache_or_drop_locked(s, aio, true);
			nni_mtx_unlock(&s->mtx);
			mqtt_finish_send_error(aio, NNG_ECLOSED);
			return;
		}
#endif
		// A nonblocking sendmsg cannot wait for a pipe to reconnect.
		if (nni_aio_is_sendmsg(aio) &&
		    nni_aio_get_timeout(aio) == NNG_DURATION_ZERO) {
			nni_mtx_unlock(&s->mtx);
			nni_aio_finish_error(aio, NNG_ETIMEDOUT);
			return;
		}
		if (!nni_list_active(&s->send_queue, ctx)) {
			if (mqtt_is_subscription(ptype) &&
			    (rv = mqtt_schedule_send(s, aio, packet_id)) != 0) {
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
				nni_mtx_unlock(&s->mtx);
				mqtt_finish_send_error(aio, rv);
				return;
			}
			ctx->saio = aio;
			nni_list_append(&s->send_queue, ctx);
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_bytes_cached, nng_msg_len(msg));
#endif
			nni_mtx_unlock(&s->mtx);
			log_info("client sending msg while disconnected! ctx cached");
			return;
		}
		if (qos > 0) {
#ifdef NNG_HAVE_MQTT_BROKER
			nng_lmq *lmq = (nng_lmq *)nni_aio_get_input(aio, 0);
			char *btopic = (char *)nni_aio_get_input(aio, 1);
			if (lmq == NULL&& s->bridge_conf != NULL)
				lmq = s->bridge_conf->ctx_msgs;
			log_debug("put msg from topic %s to lmq %p", btopic, lmq);
			if (lmq != NULL && nni_lmq_full(lmq)) {
				log_warn("Rolling update overwrites old Message");
				nni_msg *tmsg;
				if (nni_lmq_get(lmq, &tmsg) == 0) {
#ifdef NNG_ENABLE_STATS
					nni_stat_inc(&s->msg_send_drop, 1);
					nni_stat_dec(&s->msg_bytes_cached, nni_msg_len(tmsg));
#endif
					nni_msg_free(tmsg);
				}
			}
			if (lmq == NULL || mqtt_cache_msg(lmq, msg) != 0) {
				log_warn("Msg lost! put msg to ctx_msgs failed!");
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_send_drop, 1);
#endif
			} else {
#ifdef NNG_ENABLE_STATS
				nni_stat_inc(&s->msg_bytes_cached, nni_msg_len(msg));
#endif
			}
#endif
		} else {
			log_info("Discard QoS 0 msg while disconnected!");
#ifdef NNG_ENABLE_STATS
			nni_stat_inc(&s->msg_send_drop, 1);
#endif
		}
		nni_mtx_unlock(&s->mtx);
		mqtt_finish_send_error(aio, NNG_ECLOSED);
		return;
	}
	mqtt_send_msg(aio, s, false);
	return;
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
	if (nni_atomic_get_bool(&s->closed) ||
	    (p != NULL && nni_atomic_get_bool(&p->closed))) {
		nni_mtx_unlock(&s->mtx);
		nni_aio_finish_error(aio, NNG_ECLOSED);
		return;
	}
	if (p == NULL) {
		goto wait;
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

int
nng_mqtt_client_send_qos0(nng_socket socket, nng_msg *msg)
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
	while (!nni_atomic_get_bool(&s->closed) &&
	    (s->mqtt_pipe == NULL || nni_atomic_get_bool(&s->mqtt_pipe->closed) ||
	        nni_pipe_is_closed(s->mqtt_pipe->pipe) || s->mqtt_pipe->busy)) {
		nni_cv_wait(&s->send_ready);
	}
	if (nni_atomic_get_bool(&s->closed)) {
		rv = NNG_ECLOSED;
	} else {
		nni_msg_set_timestamp(msg, nni_clock());
		mqtt_pipe_send_msg(s->mqtt_pipe, msg);
		rv = 0;
	}
	nni_mtx_unlock(&s->mtx);
	nni_sock_rele(sock);
	return rv;
}
