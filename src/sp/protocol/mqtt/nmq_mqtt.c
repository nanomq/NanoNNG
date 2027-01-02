//
// Copyright 2022 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include <string.h>

#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "nng/nng.h"
#include "nng/protocol/mqtt/mqtt.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "nng/protocol/mqtt/nmq_mqtt.h"
#include "supplemental/mqtt/mqtt_msg.h"
#include "nng/supplemental/nanolib/conf.h"
#include "nng/supplemental/nanolib/file.h"
#include "nng/supplemental/nanolib/utils.h"
#include "nng/supplemental/nanolib/hash_table.h"
#include "nng/supplemental/nanolib/mqtt_db.h"
#include "supplemental/mqtt/mqtt_qos_db_api.h"

#define DB_NAME "nano_qos_db.db"
#define NANO_REASON_UNSET (-1) // Zero is a valid normal DISCONNECT.

typedef struct nano_pipe   nano_pipe;
typedef struct nano_sock   nano_sock;
typedef struct nano_ctx    nano_ctx;
typedef struct cs_msg_list cs_msg_list;

static void        nano_pipe_send_cb(void *);
static void        nano_pipe_recv_cb(void *);
static void        nano_pipe_fini(void *);
static int         nano_pipe_close(void *);

static inline void close_pipe(nano_pipe *p);
static uint8_t     nano_pipe_peer_cert_as_username(
    nano_pipe *p, nng_pipe np, bool *cert_auth);

struct nano_ctx {
	nano_sock *sock;
	uint32_t   pipe_id;
	// Protected by sock->lk. A reentrant receive is held in raio, off recvq.
	bool       recv_active;
	bool       closed;
	nni_aio      *raio;             // recv aio
	nni_list_node rqnode;
};

// nano_sock is our per-socket protocol private structure.
struct nano_sock {
	nni_mtx        lk;
	nni_cv         session_cv;
	bool           broker_subscriptions; // Explicit opt-in, under lk.
	uint32_t       recv_backlog; // log sampling under lk
	uint16_t       preset_id;    // packet IDs for preset sessions, under lk
	nni_msg       *pingmsg;
	nni_atomic_int ttl;
	nni_id_map     pipes; // Both live and cached sessions, keyed by client ID.
	nni_lmq        waitlmq;   // Broker events waiting for a receiver
	nni_list       recvpipes; // list of pipes with data to receive
	nni_list       recvq;
	nano_ctx       ctx; // base socket
	nni_pollable   readable;
	nni_pollable   writable;
	conf          *conf;
#ifdef NNG_SUPP_SQLITE
	sqlite3 *sqlite_db;
#endif
};

// nano_pipe is our per-pipe protocol private structure.
struct nano_pipe {
	nni_mtx     lk;
	nni_pipe   *pipe;
	nano_sock  *broker;
	conn_param *conn_param;
	nni_lmq     rlmq; // only for sending cache
	uint32_t    send_drops; // log sampling under lk
	// disconnect reason; set from cb threads, read while closing
	nni_atomic_int reason_code;
	nni_time    expires_at; // session deadline while cached, under broker->lk
	uint32_t    id;  // pipe id of nni_pipe
	uint16_t    rid; // index of packet ID for resending
	uint16_t    keepalive;
	uint16_t 	ka_refresh; // ka_refresh count how many times the keepalive
	                     	// timer has been triggered
	enum { SEND_IDLE, SEND_ACTIVE, SEND_WAIT_CLOSE } sender; // under lk
	nni_atomic_bool disconnect_pending; // packet rejected, no more input
	bool          event; // indicates if exposure disconnect event is valid
	bool          offline_posted; // Cached connection already reported offline.
	bool          connacked; // indicates if broker has replied CONNACK
	bool          admitted; // session installed under the broker lock
	nni_listener *session_listener; // Held until the pipe is removed.
	void         *nano_qos_db; // 'sqlite' or 'nni_id_hash_map'
	nni_aio       aio_send;
	nni_aio       aio_recv;
	nni_aio       aio_timer;
	// Under broker->lk: queued on recvpipes, or on a receiver's stack-local
	// resume list during synchronous backlog delivery. Close/fini unlinks it.
	nni_list_node rnode;
	nni_atomic_bool closed; // wire closed, even if the session survives
};

// A queued event owns one connection reference. A terminal disconnect
// transfers the session itself as well as the application's receive reference.
static void
nano_event_deliver(nni_aio *aio, nni_msg *msg)
{
	if (nni_msg_cmd_type(msg) == CMD_DISCONNECT_EV) {
		conn_param_clone(nni_msg_get_conn_param(msg));
	}
	nni_aio_set_msg(aio, msg);
	nni_aio_finish(aio, 0, nni_msg_len(msg));
}

// Caller holds broker->lk. Wills and cached disconnects need their own
// reference. Both terminal events transfer the session on success.
static bool
nano_event_post(nano_pipe *p, nni_msg *msg, uint8_t type)
{
	nano_sock *s = p->broker;
	nano_ctx  *ctx;
	bool       clone = type == CMD_LASTWILL || type == CMD_CACHED_DISCONNECT;

	if (clone) {
		conn_param_clone(p->conn_param);
	}
	nni_msg_set_conn_param(msg, p->conn_param);
	nni_msg_set_cmd_type(msg, type);
	nni_msg_set_pipe(msg, p->id);
	if ((ctx = nni_list_first(&s->recvq)) != NULL) {
		nni_aio *aio = ctx->raio;
		ctx->raio = NULL;
		nni_list_remove(&s->recvq, ctx);
		nano_event_deliver(aio, msg);
		return true;
	}
	if ((nni_lmq_full(&s->waitlmq) &&
	        nni_lmq_resize(&s->waitlmq, nni_lmq_cap(&s->waitlmq) * 2) != 0) ||
	    nni_lmq_put(&s->waitlmq, msg) != 0) {
		if (clone) {
			conn_param_free(p->conn_param);
		}
		nni_msg_free(msg);
		log_error("Failed to queue broker event");
		return false;
	}
	return true;
}

// The cached session keeps its subscriptions. Only the Will goes to the
// broker, even if the client resumes before the worker runs.
static void
nano_will_due(nano_pipe *p, nni_time now)
{
	conn_param *cp = p->conn_param;
	nni_msg    *msg;

	if (!cp->will_flag || cp->will_delay_interval > now) {
		return;
	}
	// The worker may run after resumption. Give it a complete PUBLISH
	// and its own connection reference before consuming the Will.
	msg = nano_encode_publish_msg(cp->pro_ver, cp->will_qos, cp->will_retain,
	    false, (uint8_t *) cp->will_msg.body, cp->will_msg.len,
	    cp->will_properties, cp->will_topic.body, NULL);
	if (msg == NULL) {
		log_error("Failed to encode Will event");
		return;
	}
	cp->will_flag = 0;
	if (!nano_event_post(p, msg, CMD_LASTWILL)) {
		cp->will_flag = 1;
	}
}

// Caller holds broker->lk and has checked that p still owns this ID.
static void
nano_session_remove(nano_pipe *p, bool discard_qos)
{
	nano_sock *s = p->broker;
	nni_id_remove(&s->pipes, p->id);
	nng_atomic_set(s->conf->lc, nni_id_count(&s->pipes));
	if (s->conf->db_root != NULL) {
		dbhash_retire_subscriptions(s->conf->db_root, p->id, p->conn_param);
	}
	if (discard_qos && s->conf->sqlite.enable) {
		nni_qos_db_remove_pipe(true, p->nano_qos_db, p->id);
	}
}

static void
nano_session_retire(nano_pipe *p)
{
	// Serialize the last cache write with retirement.
	nni_mtx_lock(&p->lk);
	p->event = true;
	nni_atomic_set_bool(&p->pipe->cache, false);
	nni_mtx_unlock(&p->lk);
	nano_session_remove(p, true);
}

// Caller holds p->lk. A single sender owns both the wire and offline queue.
static void
nano_send_start(nano_pipe *p, nni_msg *msg)
{
	p->sender = SEND_ACTIVE;
	nni_aio_set_msg(&p->aio_send, msg);
	nni_pipe_send(p->pipe, &p->aio_send);
}

static void
nano_pipe_timer_cb(void *arg)
{
	nano_pipe *p = arg;
	nano_sock *sock = p->broker;
	uint32_t   qos_duration = sock->conf->qos_duration;
	float      qos_backoff  = sock->conf->backoff;
	nni_pipe  *npipe = p->pipe;

	// Expiry, wire close and handoff all wake the same timer. A wakeup
	// can race an already dispatched tick. Decide from session ownership
	// under the locks, without reading a concurrently aborted AIO result.
	nni_mtx_lock(&p->lk);
	if (nni_atomic_get_bool(&p->closed)) {
		nni_mtx_unlock(&p->lk);
		nni_mtx_lock(&sock->lk);
		// A completed tick can race handoff. Shutdown can also start
		// while the first close is still installing the cached pipe.
		if (nni_id_get(&sock->pipes, p->id) != p || !nni_pipe_get_status(npipe) ||
		    nni_sock_is_closing(npipe->p_sock)) {
			nni_mtx_unlock(&sock->lk);
			nni_pipe_close(npipe);
			return;
		}
		nni_time now = nni_clock();
		if (p->expires_at <= now) {
			nano_session_retire(p);
			nni_mtx_unlock(&sock->lk);
			nni_pipe_close(npipe);
			return;
		}
		nano_will_due(p, now);
		nni_time next = p->expires_at;
		if (p->conn_param->will_flag &&
		    p->conn_param->will_delay_interval < next) {
			next = p->conn_param->will_delay_interval;
		}
		// Sleep durations are signed 32-bit milliseconds. Keep the timer
		// cancellable even for sessions with no expiry.
		nni_time delay = next > now ? next - now : 1000;
		nni_sleep_aio(delay > INT32_MAX ? INT32_MAX : (nni_duration) delay,
		    &p->aio_timer);
		nni_mtx_unlock(&sock->lk);
		return;
	}
	// Bound a blocked final reply even when Keep Alive is disabled.
	if (nni_atomic_get_bool(&p->disconnect_pending)) {
		bool expired = p->ka_refresh++ != 0;
		// A cached session still needs the next tick for expiry.
		nni_sleep_aio(qos_duration * 1000, &p->aio_timer);
		nni_mtx_unlock(&p->lk);
		if (expired) {
			nni_pipe_close(npipe);
		}
		return;
	}
	if (p->keepalive != 0) {
		float time_diff = p->ka_refresh * (qos_duration) * 1000 - p->keepalive * qos_backoff * 1000;
		log_trace("check pipe keepalive interval %d backoff %f, ka %d",
		    p->keepalive, qos_backoff, p->ka_refresh);
		if (time_diff > 0) {
			log_warn("Warning: close pipe %u & kick client due to "
			         "KeepAlive timeout!", p->id);
			nni_atomic_set(&p->reason_code, NMQ_KEEP_ALIVE_TIMEOUT);
			nni_sleep_aio(qos_duration * 1000, &p->aio_timer);
			nni_mtx_unlock(&p->lk);
			nni_pipe_close(p->pipe);
			return;
		}
	}
	p->ka_refresh++;

	if (p->sender == SEND_IDLE && p->connacked) {
		nmq_req req;
		uint16_t       pid = p->rid;
		req.packet_id  = pid;
		req.msg = NULL;
		size_t         sz = sizeof(nmq_req);
		int rv_opt = nni_pipe_getopt(p->pipe, NMQ_OPT_MQTT_GET_QOS_RESEND,
		    &req, &sz, NNI_TYPE_OPAQUE);
		if (rv_opt == 0 && req.msg != NULL) {
			nni_msg *rmsg = req.msg;
			uint16_t real_pid  = req.packet_id;
			p->rid        = real_pid == 0xFFFF ? 1 : real_pid + 1;
			nano_msg_set_dup(rmsg);
			nni_aio_set_prov_data(
			    &p->aio_send, (void *) (uintptr_t) real_pid);
			log_info("resending qos msg id %u to pipe %u",
				pid, p->id);
			nano_send_start(p, rmsg);
		}
	}
	nni_sleep_aio(qos_duration * 1000, &p->aio_timer);
	nni_mtx_unlock(&p->lk);
	return;
}

static void
nano_ctx_close(void *arg)
{
	nano_ctx  *ctx = arg;
	nano_sock *s   = ctx->sock;
	nni_aio   *aio;

	log_trace("nano_ctx_close");
	nni_mtx_lock(&s->lk);
	ctx->closed = true;
	if ((aio = ctx->raio) != NULL) {
		nni_list_node_remove(&ctx->rqnode);
		ctx->raio = NULL;
		nni_aio_finish_error(aio, NNG_ECLOSED);
	}
	nni_mtx_unlock(&s->lk);
}

static void
nano_ctx_fini(void *arg)
{
	nano_ctx *ctx = arg;

	nano_ctx_close(ctx);
	log_trace("========= nano_ctx_fini =========");
}

static void
nano_ctx_init(void *carg, void *sarg)
{
	nano_sock *s   = sarg;
	nano_ctx  *ctx = carg;

	log_trace("&&&&&&&& nano_ctx_init %p &&&&&&&&&", ctx);
	NNI_LIST_NODE_INIT(&ctx->rqnode);

	ctx->sock    = s;
	ctx->pipe_id = 0;
	ctx->recv_active = false;
	ctx->closed = false;
}

static bool
nano_is_qos_publish(nni_msg *msg)
{
	return nni_msg_get_type(msg) == CMD_PUBLISH &&
	    nni_msg_get_pub_qos(msg) > 0;
}

static bool
nano_session_persistent(const conn_param *cp)
{
	return cp->pro_ver == MQTT_PROTOCOL_VERSION_v5
	    ? cp->session_expiry_interval != 0
	    : !cp->clean_start;
}

static void
nano_ctx_send(void *arg, nni_aio *aio)
{
	nano_ctx  *ctx = arg;
	nano_sock *s   = ctx->sock;
	nano_pipe *p;
	nni_msg   *msg;
	int        rv;
	uint32_t   pipe = 0;
	uint32_t  *pipeid;

	bool is_sqlite = s->conf->sqlite.enable;

	msg = nni_aio_get_msg(aio);

	// Bound usage with broker.c fanout. It reuses this AIO for every destination.
	// Only the message passes to the pipe, and the caller completes the entire batch.
	if (nni_aio_begin_sync(aio) != 0) {
		nni_aio_set_msg(aio, NULL);
		nni_msg_free(msg);
		return;
	}

	// Retained replies are addressed to the SUBSCRIBE connection. Other
	// PUBLISHes carry the publisher's identity and can cross a handoff.
	bool publish = nni_msg_get_type(msg) == CMD_PUBLISH;
	bool reply   = !publish || nni_mqtt_msg_get_sub_retain_bool(msg);
	log_trace(" #### nano_ctx_send with ctx %p msg type %x #### ", ctx,
	    nni_msg_get_type(msg));

	pipeid = nni_aio_get_prov_data(aio);
	if (pipeid)
		pipe = *pipeid;
	nni_aio_set_prov_data(aio, NULL);
	if (ctx == &s->ctx) {
		nni_pollable_clear(&s->writable);
	}

	nni_mtx_lock(&s->lk);
	log_trace(" ******** working with pipe id : %d ctx ******** ", pipe);
	if ((p = nni_id_get(&s->pipes, pipe)) == NULL) {
		// pre-configured session
		void *qos_db = NULL;
		if (s->conf->ext_qos_db) {
			qos_db = nng_id_get(s->conf->ext_qos_db, pipe);
		}
#ifdef NNG_SUPP_SQLITE
		if (is_sqlite && s->sqlite_db != NULL) {
			qos_db = s->sqlite_db;
		}
#endif
		if (qos_db != NULL) {
			if (!reply && nano_is_qos_publish(msg)) {
				nni_msg_clone(msg);
				nni_qos_db_set(is_sqlite, qos_db,
				    pipe, s->preset_id++, msg);
				log_info("msg cached for preset session %u", pipe);
			}
		}
		// Pipe is gone.  Make this look like a good send to avoid
		// disrupting the state machine.  We don't care if the peer
		// lost interest in our reply.
		nni_mtx_unlock(&s->lk);
		nni_aio_set_msg(aio, NULL);
		if (qos_db == NULL) {
			log_debug("pipe id %u is gone, pub failed", pipe);
		}
		nni_msg_free(msg);
		return;
	}

	// 2 locks here cause performance degradation
	nni_mtx_lock(&p->lk);
	nni_mtx_unlock(&s->lk);
	if (reply && nni_msg_get_conn_param(msg) != NULL &&
	    nni_msg_get_conn_param(msg) != p->conn_param) {
		goto drop;
	}
	if (reply && publish) {
		// The private retained copy may outlive its SUBSCRIBE worker.
		nni_msg_set_conn_param(msg, NULL);
	}
	if (nni_atomic_get_bool(&p->disconnect_pending) &&
	    (!nano_is_qos_publish(msg) || !nano_session_persistent(p->conn_param))) {
		goto drop;
	}
	if (nni_msg_cmd_type(msg) == CMD_CONNACK)
		p->connacked = true;
	if (p->sender == SEND_IDLE && p->connacked) {
		nano_send_start(p, msg);
		nni_mtx_unlock(&p->lk);
		nni_aio_set_msg(aio, NULL);
		return;
	}

	// Honor cancellation and a zero timeout without retaining the context.
	if ((rv = nni_aio_schedule(aio, NULL, NULL)) != 0) {
		goto drop;
	}
	log_debug("pipe %d occupied! resending in cb!", pipe);
	if (nni_lmq_full(&p->rlmq)) {
		// Make space for the new message.
		if (nni_lmq_cap(&p->rlmq) <= NANO_MAX_QOS_PACKET) {
			if ((rv = nni_lmq_resize(
			         &p->rlmq, nni_lmq_cap(&p->rlmq) * 2)) != 0) {
				log_warn("warning msg dropped!");
				if (nni_atomic_get_bool(&p->disconnect_pending) ||
				    nni_lmq_empty(&p->rlmq)) {
					// Never evict the final reply.
					goto drop;
				}
				nni_msg *old;
				nni_lmq_get(&p->rlmq, &old);
				nni_msg_free(old);
			}
		} else {
			if (++p->send_drops % (1u << LOG_REDUCE_FACTOR) == 0) {
				log_warn("Send queue full on pipe %u, dropping message", p->id);
			}

			goto drop;
		}
	}

	if (nni_lmq_put(&p->rlmq, msg) != 0) {
		goto drop;
	}
	nni_mtx_unlock(&p->lk);
	nni_aio_set_msg(aio, NULL);
	return;

drop:
	nni_mtx_unlock(&p->lk);
	nni_aio_set_msg(aio, NULL);
	nni_msg_free(msg);
}

static void
nano_sock_fini(void *arg)
{
	nano_sock *s = arg;
#ifdef NNG_SUPP_SQLITE
	if (s->conf->sqlite.enable) {
		nni_qos_db_fini_sqlite(s->sqlite_db);
	}
#endif
	nni_id_map_fini(&s->pipes);
	// flush msg and conn params in waitlmq
	nni_msg *msg;
	while (nni_lmq_get(&s->waitlmq, &msg) == 0) {
		conn_param_free(nni_msg_get_conn_param(msg));
		nni_msg_free(msg);
	}
	nni_lmq_fini(&s->waitlmq);
	nano_ctx_fini(&s->ctx);
	nni_pollable_fini(&s->writable);
	nni_pollable_fini(&s->readable);
	nni_cv_fini(&s->session_cv);
	nni_mtx_fini(&s->lk);

	conf_fini(s->conf);
	nni_msg_free(s->pingmsg);
}

static void
nano_sock_init(void *arg, nni_sock *sock)
{
	nano_sock *s = arg;

	NNI_ARG_UNUSED(sock);

	nni_mtx_init(&s->lk);
	nni_cv_init(&s->session_cv, &s->lk);
	s->broker_subscriptions = false;
	s->preset_id = 1000;

	nni_id_map_init(&s->pipes, 0, 0, false);
	nni_lmq_init(&s->waitlmq, 256);
	NNI_LIST_INIT(&s->recvq, nano_ctx, rqnode);
	NNI_LIST_INIT(&s->recvpipes, nano_pipe, rnode);

	nni_atomic_init(&s->ttl);
	nni_atomic_set(&s->ttl, 8);

	(void) nano_ctx_init(&s->ctx, s);

	log_trace("************* nano_sock_init %p *************", s);
	// We start off without being either readable or writable.
	// Readability comes when there is something on the socket.
	nni_pollable_init(&s->writable);
	nni_pollable_init(&s->readable);

	s->pingmsg   = NULL;
	nni_msg_alloc(&s->pingmsg, 0);
	if (!s->pingmsg) {
		log_error("Error in create a pingmsg");
	} else {
		uint8_t buf[2];
		buf[0] = 0xD0;
		buf[1] = 0x00;
		nni_msg_header_append(s->pingmsg, buf, 2);
	}
}

static void
nano_sock_open(void *arg)
{
	NNI_ARG_UNUSED(arg);
}

static void
nano_sock_close(void *arg)
{
	nano_sock *s = arg;

	nano_ctx_close(&s->ctx);
}

static void
nano_pipe_stop(void *arg)
{
	nano_pipe *p = arg;
	if (nni_atomic_get_bool(&p->pipe->cache))
		return; // your time is yet to come

	log_trace(" ########## nano_pipe_stop ########## ");
	nni_aio_stop(&p->aio_send);
	nni_aio_stop(&p->aio_timer);
	nni_aio_stop(&p->aio_recv);
}

static void
nano_pipe_fini(void *arg)
{
	nano_pipe *p = arg;
	nano_sock *s = p->broker;
	nng_msg   *msg;

	log_trace(" ########## nano_pipe_fini ########## ");
	if (nni_atomic_get_bool(&p->pipe->cache)) {
		return; // your time is yet to come
	}
	nni_mtx_lock(&s->lk);
	nni_mtx_lock(&p->lk);
	// Session handoff can bypass close. Also invalidate a stack-local
	// receiver's resume registration before this pipe can be reclaimed.
	nni_list_node_remove(&p->rnode);
	if ((msg = nni_aio_get_msg(&p->aio_recv)) != NULL) {
		nni_aio_set_msg(&p->aio_recv, NULL);
	}
	if ((msg = nni_aio_get_msg(&p->aio_send)) != NULL) {
		nni_aio_set_msg(&p->aio_send, NULL);
		nni_msg_free(msg);
	}

	if (!p->event) {
		// we keep all structs in broker layer, except this conn_param
		conn_param_free(p->conn_param);
	}
	nni_mtx_unlock(&p->lk);

	nni_mtx_fini(&p->lk);
	nni_mtx_unlock(&s->lk);

	if (nni_aio_busy(&p->aio_send)) {
		nni_aio_abort(&p->aio_send, NNG_ECANCELED);
		nni_aio_close(&p->aio_send);
		log_error("send aio not finished!");
	}
	nni_aio_fini(&p->aio_send);
	nni_aio_fini(&p->aio_recv);
	nni_aio_fini(&p->aio_timer);
	nni_lmq_fini(&p->rlmq);
	if (p->session_listener != NULL) {
		nni_listener_rele(p->session_listener);
	}
}

static int
nano_pipe_init(void *arg, nni_pipe *pipe, void *s)
{
	nano_pipe *p    = arg;
	nano_sock *sock = s;

	log_trace("##########nano_pipe_init###############");

	nni_mtx_init(&p->lk);
	nni_lmq_init(&p->rlmq, sock->conf->msq_len);
	nni_aio_init(&p->aio_send, nano_pipe_send_cb, p);
	nni_aio_init(&p->aio_timer, nano_pipe_timer_cb, p);
	nni_aio_init(&p->aio_recv, nano_pipe_recv_cb, p);

	p->id = nni_pipe_id(pipe);
	p->conn_param  = nni_pipe_get_conn_param(pipe);
	// CONNECT already holds transport and protocol/app references.
	// Balance the temporary reference acquired by the getter.
	conn_param_free(p->conn_param);
	p->rid         = 1;
	p->pipe        = pipe;
	nni_atomic_init(&p->reason_code);
	nni_atomic_set(&p->reason_code, NANO_REASON_UNSET);
	nni_atomic_init_bool(&p->closed);
	nni_atomic_init_bool(&p->disconnect_pending);
	p->broker      = s;
	p->ka_refresh  = 0;
	p->event       = true;
	p->connacked   = false;
	p->admitted    = false;
	p->session_listener = NULL;
	if (p->conn_param != NULL)
		p->keepalive   = p->conn_param->keepalive_mqtt;
	if (!p->broker->conf->sqlite.enable && pipe->nano_qos_db == NULL) {
		nni_qos_db_init_id_hash(pipe->nano_qos_db);
	}

	return (0);
}

// A reconnect can beat the last send callback. Cache one queued delivery
// with the old transport (subscription QoS, mount point and packet ID).
// The wire AIO may still be in use. Only the old pipe lock is held.
static void
nano_cache_pending(nano_pipe *old, nni_msg *msg)
{
	if (nano_is_qos_publish(msg)) {
		nni_aio aio;
		nni_aio_init(&aio, NULL, NULL);
		nni_aio_set_msg(&aio, msg);
		nni_pipe_send(old->pipe, &aio);
		nni_aio_wait(&aio);
		msg = nni_aio_get_msg(&aio);
		nni_aio_fini(&aio);
	}
	nni_msg_free(msg);
}

static int
nano_pipe_start(void *arg)
{
	bool       cert_auth; // credentials replaced by the client certificate
	char      *clientid;
	nano_pipe *p = arg;
	nano_pipe *old = NULL;
	nano_sock *s = p->broker;
	nni_msg   *msg;
	uint8_t    rv; // reason code of CONNACK
	uint32_t   clientid_key;
	nni_pipe  *npipe = p->pipe;

	bool is_sqlite = s->conf->sqlite.enable;

	log_trace(" ########## nano_pipe_start ########## ");

	if (nni_msg_alloc(&msg, 0) != 0) {
		return NNG_ENOMEM;
	}
	conn_param_clone(p->conn_param);

#ifdef NNG_SUPP_SQLITE
	if (is_sqlite) {
		npipe->nano_qos_db = s->sqlite_db;
		p->nano_qos_db     = s->sqlite_db;
	}
#endif
	// Get IPv4 ADDR of client
	nng_sockaddr addr;
	uint8_t     *arr;
	nng_pipe     nng_pipe;
	nng_pipe.id = npipe->p_id;

	// Get TLS client certificate common name for HTTP auth %C
	char *peer_cn = NULL;
	if (nng_pipe_get_string(
	        nng_pipe, NNG_OPT_TLS_PEER_CN, &peer_cn) == 0 &&
	    peer_cn != NULL) {
		if (p->conn_param->tls_peer_cn) {
			nng_strfree(p->conn_param->tls_peer_cn);
		}
		p->conn_param->tls_peer_cn = peer_cn;
	}

	// Get TLS client certificate subject for HTTP auth %d
	char *peer_subject = NULL;
	if (nng_pipe_get_string(
	        nng_pipe, NNG_OPT_TLS_PEER_SUBJECT, &peer_subject) == 0 &&
	    peer_subject != NULL) {
		if (p->conn_param->tls_subject) {
			nng_strfree(p->conn_param->tls_subject);
		}
		p->conn_param->tls_subject = peer_subject;
	}

	int addr_rv = nng_pipe_get_addr(nng_pipe, NNG_OPT_REMADDR, &addr);
	if (addr_rv != 0) {
		log_warn("Fail to get remote addr from client pipe: %s", nng_strerror(addr_rv));
		goto auth_verify;
	}
	if (addr.s_family == NNG_AF_INET) {
		arr = (uint8_t *) &addr.s_in.sa_addr;
		sprintf(p->conn_param->ip_addr_v4, "%d.%d.%d.%d", arr[0],
		    arr[1], arr[2], arr[3]);
		// Get local listening port (server side) for HTTP auth %p
		snprintf(p->conn_param->server_port,
		    sizeof(p->conn_param->server_port), "%u",
		    nano_pipe_get_local_port(nng_pipe));

	} else if (addr.s_family == NNG_AF_INET6) {
		arr = (uint8_t *) &addr.s_in6.sa_addr;
		log_warn("IPv6 address is not supported in event msg & ACL yet");
		snprintf(p->conn_param->server_port,
		    sizeof(p->conn_param->server_port), "%u",
		    nano_pipe_get_local_port6(nng_pipe));
	}
	log_debug("client connected! addr [%s port [%d]\n",
	    p->conn_param->ip_addr_v4, addr.s_in.sa_port);
auth_verify:
	rv = nano_pipe_peer_cert_as_username(p, nng_pipe, &cert_auth);
	// A verified certificate replaces the username/password check;
	// HTTP authentication still runs and sees the certificate username.
	if (rv == NNG_MQTT_SUCCESS && !cert_auth) {
		rv = verify_connect(p->conn_param, s->conf);
	}
	if (rv == NNG_MQTT_SUCCESS) {
		if (s->conf->auth_http.enable) {
			log_debug("HTTP Authentication start!");
			rv = nmq_auth_http_connect(		// potential dead lock if HTTP fails
			    p->conn_param, &s->conf->auth_http);
		}
	}
	// Clientid should not be NULL since broker will assign one
	clientid = (char *) conn_param_get_clientid(p->conn_param);
	if (!clientid) {
		log_warn("NULL clientid found when try to restore session.");
		conn_param_free(p->conn_param);
		nni_msg_free(msg);
		return NNG_ECONNSHUT;
	}
	// nni_listener_add_pipe emits NNG_PIPE_EV_ADD_PRE before
	// pipe_start and NNG_PIPE_EV_ADD_POST afterward.
	// pipe id cannot be used in connected_cb
	if (rv == 0) {
		// A session can outlive its listener. Keep listener_reap from
		// retrying a closed listener until this pipe leaves its list.
		if (npipe->p_listener != NULL &&
		    nano_session_persistent(p->conn_param)) {
			if (nni_listener_hold(npipe->p_listener) != 0) {
				conn_param_free(p->conn_param);
				nni_msg_free(msg);
				return NNG_ECLOSED;
			}
			p->session_listener = npipe->p_listener;
		}
		// Must set pid after ACL/Auth & before s->lock!
		clientid_key = nanomq_siphash_32(
			clientid, conn_param_get_clientid_len(p->conn_param), NULL);
		int err = nni_pipe_set_pid(npipe, clientid_key);
		if (err != 0) {
			conn_param_free(p->conn_param);
			nni_msg_free(msg);
			return err;
		}
	}

	nmq_connack_encode(msg, s->conf, p->conn_param, rv);
retry:
	nni_mtx_lock(&s->lk);
	p->id = nni_pipe_id(npipe);
	// A pipe cannot own a cached session before admission.
	if (nni_pipe_is_closed(npipe) || nni_sock_is_closing(npipe->p_sock)) {
		nni_mtx_unlock(&s->lk);
		conn_param_free(p->conn_param);
		nni_msg_free(msg);
		return NNG_ECLOSED;
	}
	if (rv != 0) {
		// send connack with reason code 0x05
		log_warn("Invalid auth info or authentication denied");
		p->conn_param->will_flag = 0;
		p->conn_param->clean_start = 1;
		goto end;
	}

	log_debug("change p_id by hashing %d rv %d", clientid_key, rv);
	old = nni_id_get(&s->pipes, p->id);
	if (old != NULL && !nni_pipe_get_status(old->pipe)) {
		// set_pid requested close, but a concurrent close may already
		// own the wire and still be waiting to cache or remove this ID.
		nni_cv_wait(&s->session_cv);
		nni_mtx_unlock(&s->lk);
		goto retry;
	}
	if (old != NULL && !p->conn_param->clean_start &&
	    old->expires_at > nni_clock() &&
	    nmq_session_compare(old->conn_param, p->conn_param)) {
		nni_msg *pending;
		nni_mtx_lock(&old->lk);
		if (nni_lmq_get(&old->rlmq, &pending) == 0) {
			// Never hold the broker lock over storage. Recheck both
			// connections after dropping it, including a competing CONNECT.
			nni_mtx_unlock(&s->lk);
			nano_cache_pending(old, pending);
			nni_mtx_unlock(&old->lk);
			goto retry;
		}
		// The transport moves the subscription list and QoS state together
		// under its lock. The new pipe has not started receiving yet.
		// Seal the old worker before the move, including one that already
		// holds a pipe reference but is still waiting for the transport.
		if (s->conf->db_root != NULL) {
			dbhash_retire_subscriptions(NULL, p->id, old->conn_param);
		}
		void *empty_db = npipe->nano_qos_db;
		old->pipe->tpipe = npipe;
		int err = nni_pipe_peer(old->pipe);
		old->pipe->tpipe = NULL;
		nni_mtx_unlock(&old->lk);
		if (err != 0) {
			nni_mtx_unlock(&s->lk);
			conn_param_free(p->conn_param);
			nni_msg_free(msg);
			return err;
		}
		if (!is_sqlite && empty_db != NULL) {
			nni_qos_db_fini_id_hash(empty_db);
		}
		log_info("resuming session %u with %u",
		    npipe->p_id, old->pipe->p_id);
		p->id = nni_pipe_id(npipe);
		// Only the retired connection should suppress its disconnect event.
		nmq_connack_session(msg, true);
		old->event = false;
		// A Will already due belongs to the old connection. A future
		// one is cancelled by resumption when we retire its timer.
		nano_will_due(old, nni_clock());
	} else if (old != NULL) {
		nano_session_retire(old);
		log_info("cleaning session %u from cache", p->pipe->p_id);
	}
	if (old != NULL) {
		// The old session has moved or ended. Its last tick will see
		// the new owner (or no owner) after we release the broker lock.
		nni_aio_close(&old->aio_timer);
	}
	// Replacing a resumed session uses its existing slot. A fresh session
	// can still fail to grow the map. Never acknowledge an unreachable pipe.
	int map_rv = nni_id_set(&s->pipes, p->id, p);
	if (map_rv != 0) {
		nni_mtx_unlock(&s->lk);
		conn_param_free(p->conn_param);
		nni_msg_free(msg);
		return map_rv;
	}
#ifdef NNG_SUPP_SQLITE
	nni_qos_db_set_pipe(is_sqlite, p->pipe->nano_qos_db, p->id, clientid);
#endif
	p->admitted = true;
	p->conn_param->broker_subscriptions =
	    s->broker_subscriptions && npipe->sub_lock != NULL;
	nng_atomic_set(s->conf->lc, nni_id_count(&s->pipes));
	p->conn_param->nano_qos_db = p->pipe->nano_qos_db;
	p->nano_qos_db             = p->pipe->nano_qos_db;

	// Recover preset sessions
	void *qos_db = NULL;
	if (s->conf->ext_qos_db)
		qos_db = nng_id_get(s->conf->ext_qos_db, p->pipe->p_id);
	// Dont need to manage id_map while enable SQLite.
	if (qos_db != NULL && !s->conf->sqlite.enable) {
		// check sqlite compatibility
		if (p->nano_qos_db != NULL)
			nni_qos_db_fini_id_hash(p->nano_qos_db);
		p->nano_qos_db = qos_db;
		p->conn_param->nano_qos_db = qos_db;
		p->pipe->nano_qos_db = qos_db;
		nng_id_remove(s->conf->ext_qos_db, p->pipe->p_id);
	}

end:
	if (rv == 0) {
		nni_sleep_aio(s->conf->qos_duration * 1500, &p->aio_timer);
	}
	nni_msg_set_cmd_type(msg, CMD_CONNACK);
	nni_msg_set_conn_param(msg, p->conn_param);
	conn_param_free(p->conn_param);
	// There is no need to check the  state of aio_recv
	// Since pipe_start is definetly the first cb to be excuted of pipe.
	nni_aio_set_msg(&p->aio_recv, msg);
	nni_mtx_unlock(&s->lk);
	// connection rate is not fast enough in this way.
	nni_aio_finish_sync(&p->aio_recv, 0, nni_msg_len(msg));
	return (rv);
}

// please use it within a pipe+sock lock
static inline void
close_pipe(nano_pipe *p)
{
	nano_sock *s = p->broker;

	nni_atomic_set_bool(&p->closed, true);
	if (nni_list_node_active(&p->rnode)) {
		nni_msg *msg  = nni_aio_get_msg(&p->aio_recv);
		if (msg) {
			uint8_t  type = nng_msg_cmd_type(msg);
			if (type == CMD_SUBSCRIBE || type == CMD_UNSUBSCRIBE ||
				type == CMD_CONNACK || type == CMD_PUBLISH)
				conn_param_free(p->conn_param);
			nni_msg_free(msg);
			nni_aio_set_msg(&p->aio_recv, NULL);
		}

		// May be on recvpipes or a receiver's local resume list. In the
		// latter case aio_recv no longer owns the delivered message.
		nni_list_node_remove(&p->rnode);
	}
	if (nni_atomic_get_bool(&p->pipe->cache)) {
		// The sender or a reconnect will cache the queued QoS deliveries.
		return;
	}
	// A handoff or expiry may already have replaced or removed this pipe.
	if (nni_id_get(&s->pipes, p->id) == p) {
		nano_session_remove(p, !nano_session_persistent(p->conn_param));
	}
	nni_lmq_flush(&p->rlmq);
}

static bool
nano_post_offline(nano_pipe *p, uint8_t type)
{
	int reason = nni_atomic_get(&p->reason_code);
	nni_msg *msg = nano_msg_notify(p->conn_param,
	    reason == NANO_REASON_UNSET ? 0 : (uint8_t) reason, 0, false);
	return msg != NULL && nano_event_post(p, msg, type);
}

// Caller holds only p->lk. Cached sends can access storage.
static void
nano_send_next(nano_pipe *p)
{
	nni_msg *msg;

	nni_aio_set_prov_data(&p->aio_send, NULL);
	while (p->connacked && nni_lmq_get(&p->rlmq, &msg) == 0) {
		if (nni_atomic_get_bool(&p->closed) &&
		    (!nni_pipe_get_status(p->pipe) || !nano_is_qos_publish(msg))) {
			nni_msg_free(msg);
			continue;
		}
		nano_send_start(p, msg);
		return;
	}
	p->sender = SEND_IDLE;
}

static int
nano_pipe_close(void *arg)
{
	nano_pipe *p = arg;
	nano_sock *s = p->broker;
	nni_pipe  *npipe = p->pipe;
	conn_param *cp = p->conn_param;

	nni_mtx_lock(&s->lk);
	nni_mtx_lock(&p->lk);
	if (!p->admitted || nni_sock_is_closing(npipe->p_sock)) {
		nni_atomic_set_bool(&npipe->cache, false);
		p->event = false;
	} else if (!nni_atomic_get_bool(&p->closed) &&
	    nano_session_persistent(p->conn_param) &&
	    nni_id_get(&s->pipes, p->id) == p) {
		nni_time now = nni_clock();
		uint32_t expiry = cp->session_expiry_interval;
		p->event = false;
		p->expires_at = (expiry == 0 || expiry == UINT32_MAX)
		    ? NNI_TIME_NEVER : now + (nni_time) expiry * 1000;
		nni_atomic_set_bool(&npipe->cache, true);
		if (cp->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
			p->offline_posted = nano_post_offline(p, CMD_CACHED_DISCONNECT);
		}
		if (cp->will_flag) {
			cp->will_delay_interval =
			    now + (nni_time) cp->will_delay_seconds * 1000;
			nano_will_due(p, now);
		}
		// Reuse the live timer and choose the next session deadline now.
		nni_aio_abort(&p->aio_timer, 0);
	}
	close_pipe(p);
	nni_cv_wake(&s->session_cv);
	if (nni_atomic_get_bool(&npipe->cache)) {
		nni_mtx_unlock(&s->lk);
		if (p->sender == SEND_WAIT_CLOSE) {
			nano_send_next(p);
		}
		nni_mtx_unlock(&p->lk);
		return NNI_PIPE_CLOSE_CACHED;
	}
	nni_aio_close(&p->aio_send);
	nni_aio_close(&p->aio_recv);
	nni_aio_close(&p->aio_timer);

	if (p->event && p->offline_posted) {
		// The connection was already reported offline. Session end
		// makes any remaining delayed Will due immediately.
		nni_msg *msg;
		nano_will_due(p, NNI_TIME_NEVER);
		p->event = nni_msg_alloc(&msg, 0) == 0 &&
		    nano_event_post(p, msg, CMD_SESSION_END);
	} else if (p->event) {
		p->event = nano_post_offline(p, CMD_DISCONNECT_EV);
	}
	nni_mtx_unlock(&p->lk);
	nni_mtx_unlock(&s->lk);
	return 0;
}

static bool
nano_can_receive(nano_pipe *p)
{
	return !nni_atomic_get_bool(&p->disconnect_pending) &&
	    !nni_pipe_is_closed(p->pipe) && !nni_atomic_get_bool(&p->closed);
}

static void
nano_pipe_disconnect(nano_pipe *p, uint8_t reason)
{
	nni_msg *msg = NULL;

	nni_mtx_lock(&p->lk);
	if (!nano_can_receive(p)) {
		nni_mtx_unlock(&p->lk);
		return;
	}
	nni_atomic_set_bool(&p->disconnect_pending, true);
	p->ka_refresh = 0;
	nni_atomic_set(&p->reason_code, reason);
	if (p->connacked && p->conn_param->pro_ver == MQTT_PROTOCOL_VERSION_v5 &&
	    (p->sender == SEND_IDLE || !nni_lmq_full(&p->rlmq))) {
		msg = nano_dismsg_composer(reason, NULL, NULL, NULL);
	}
	if (msg == NULL) {
		nni_mtx_unlock(&p->lk);
		nni_pipe_close(p->pipe);
		return;
	}

	if (p->sender != SEND_IDLE) {
		// Keep the final reply behind the replies already in flight.
		nni_lmq_put(&p->rlmq, msg);
	} else {
		nano_send_start(p, msg);
	}
	nni_mtx_unlock(&p->lk);
}

void
nng_mqtt_broker_disconnect(nng_msg *request, uint8_t reason)
{
	conn_param *cp = nni_msg_get_conn_param(request);
	nni_pipe   *pipe;

	if (cp == NULL || nni_pipe_find(&pipe, nni_msg_get_pipe(request)) != 0) {
		return;
	}
	// The ID can be reused on reconnect. Hold the matched pipe through
	// the send or close so neither operation needs another lookup.
	if (pipe->conn_param == cp &&
	    pipe->p_proto_ops.pipe_close == nano_pipe_close) {
		nano_pipe_disconnect(pipe->p_proto_data, reason);
	}
	nni_pipe_rele(pipe);
}

static void
nano_pipe_send_cb(void *arg)
{
	nano_pipe *p = arg;
	nni_msg   *msg;
	int       rv;

	log_trace("******** nano_pipe_send_cb %d ****", p->id);
	// retry here
	if ((rv = nni_aio_result(&p->aio_send)) != 0) {
		log_debug("send cb error result %d", rv);
		msg = nni_aio_get_msg(&p->aio_send);
		nni_msg_free(msg);
		nni_aio_set_msg(&p->aio_send, NULL);
		// DISCONNECT completes with ECLOSED. Keep the MQTT reason.
		nni_atomic_cas(&p->reason_code, NANO_REASON_UNSET, rv);
		nni_pipe_close(p->pipe);
	}
	// The active callback pins p. Close and handoff both take p->lk.
	nni_mtx_lock(&p->lk);
	if (rv != 0 && !nni_atomic_get_bool(&p->closed)) {
		// Another thread owns close. Leave the queue to that thread
		// instead of blocking a callback until it decides on caching.
		p->sender = SEND_WAIT_CLOSE;
	} else {
		nano_send_next(p);
	}
	nni_mtx_unlock(&p->lk);
}

static void
nano_cancel_recv(nni_aio *aio, void *arg, int rv)
{
	nano_ctx  *ctx = arg;
	nano_sock *s   = ctx->sock;

	log_trace("*********** nano_cancel_recv ***********");
	nni_mtx_lock(&s->lk);
	if (ctx->raio == aio) {
		nni_list_node_remove(&ctx->rqnode);
		ctx->raio = NULL;
		nni_aio_finish_error(aio, rv);
	}
	nni_mtx_unlock(&s->lk);
}

// The next packet on this connection must observe the broker's subscription
// decision, including a rejected update, before starting its own work.
static bool
nano_ordered_receive(nano_pipe *p, uint8_t type)
{
	return type == CMD_PUBLISH ||
	    (p->conn_param->broker_subscriptions &&
	        (type == CMD_SUBSCRIBE || type == CMD_UNSUBSCRIBE));
}

static void
nano_ctx_recv(void *arg, nni_aio *aio)
{
	nano_ctx  *ctx = arg;
	nano_sock *s   = ctx->sock;
	nano_pipe *p;
	nni_msg   *msg;
	nni_list   resume;
	bool       scheduled = false;
	int        rv;

	if (nni_aio_begin(aio) != 0) {
		return;
	}
	nni_mtx_lock(&s->lk);
	if (ctx->closed || ctx->raio != NULL) {
		// Terminal context state or a second outstanding request; neither is
		// an instruction for the application to retry this receive.
		rv = ctx->closed ? NNG_ECLOSED : NNG_ESTATE;
		nni_mtx_unlock(&s->lk);
		nni_aio_finish_error(aio, rv);
		return;
	}
	if (ctx->recv_active) {
		// The synchronous callback requested its next message. Leave that
		// request cancellable, but invisible to pipe callbacks until the
		// outer delivery returns. It will be driven below without recursion.
		if ((rv = nni_aio_schedule(aio, nano_cancel_recv, ctx)) != 0) {
			nni_mtx_unlock(&s->lk);
			nni_aio_finish_error(aio, rv);
			return;
		}
		ctx->raio = aio;
		nni_mtx_unlock(&s->lk);
		return;
	}

again:
	if (nni_lmq_get(&s->waitlmq, &msg) == 0) {
		ctx->recv_active = false;
		nni_mtx_unlock(&s->lk);
		nano_event_deliver(aio, msg);
		return;
	}
	if ((p = nni_list_first(&s->recvpipes)) == NULL) {
		ctx->recv_active = false;
		if (!scheduled &&
		    (rv = nni_aio_schedule(aio, nano_cancel_recv, ctx)) != 0) {
			nni_mtx_unlock(&s->lk);
			nni_aio_finish_error(aio, rv);
			return;
		}
		ctx->raio = aio;
		nni_list_append(&s->recvq, ctx);
		nni_mtx_unlock(&s->lk);
		return;
	}

	msg = nni_aio_get_msg(&p->aio_recv);
	nni_aio_set_msg(&p->aio_recv, NULL);
	nni_list_remove(&s->recvpipes, p);
	ctx->pipe_id = nni_pipe_id(p->pipe);
	if (!nano_ordered_receive(p, nni_msg_cmd_type(msg))) {
		nni_pipe_recv(p->pipe, &p->aio_recv);
		ctx->recv_active = false;
		nni_mtx_unlock(&s->lk);
		nni_aio_set_msg(aio, msg);
		nni_aio_finish(aio, 0, nni_msg_len(msg));
		return;
	}

	// Register the exact source without taking a global pipe reference.
	// Close, session caching and fini remove rnode under s->lk, so they
	// can retire this pipe while the application callback runs. The local
	// list then becomes empty; never use the old p after unlocking.
	NNI_LIST_INIT(&resume, nano_pipe, rnode);
	nni_list_append(&resume, p);
	ctx->recv_active = true;
	nni_mtx_unlock(&s->lk);
	nni_aio_set_msg(aio, msg);
	nni_aio_finish_sync(aio, 0, nni_msg_len(msg));
	nni_mtx_lock(&s->lk);
	if ((p = nni_list_first(&resume)) != NULL) {
		nni_list_node_remove(&p->rnode);
		// Hand lifetime protection from the socket lock to the source lock.
		// Close/fini take these locks in the same order. Submit receive
		// without s->lk so a busy transport cannot stall other publishers.
		nni_mtx_lock(&p->lk);
		nni_mtx_unlock(&s->lk);
		if (nano_can_receive(p)) {
			nni_pipe_recv(p->pipe, &p->aio_recv);
		}
		nni_mtx_unlock(&p->lk);
		nni_mtx_lock(&s->lk);
	}
	if ((aio = ctx->raio) != NULL) {
		ctx->raio = NULL;
		// This request was already begun and scheduled by the nested call.
		// Claim it under the same lock used by cancellation and close.
		scheduled = true;
		goto again;
	}
	ctx->recv_active = false;
	nni_mtx_unlock(&s->lk);
}

static void
nano_pipe_recv_cb(void *arg)
{
	uint32_t    len;
	uint16_t    ackid;
	uint8_t     type, len_of_varint = 0;
	uint8_t    *ptr;
	nano_pipe  *p      = arg;
	nano_sock  *s      = p->broker;
	conn_param *cparam = NULL;
	nano_ctx   *ctx;
	nni_msg    *msg     = NULL;
	nni_msg    *ack_msg = NULL;
	nni_aio    *aio;
	int         rv = nni_aio_result(&p->aio_recv);

	if (rv != 0) {
		if (rv == PROTOCOL_ERROR) {
			nano_pipe_disconnect(p, rv);
		} else {
			nni_atomic_cas(&p->reason_code, NANO_REASON_UNSET, rv);
			nni_pipe_close(p->pipe);
		}
		return;
	}
	log_trace(" ######### nano_pipe_recv_cb ######### ");
	nni_mtx_lock(&p->lk);
	msg           = nni_aio_get_msg(&p->aio_recv);
	ack_msg       = nni_aio_get_prov_data(&p->aio_recv);
	nni_aio_set_prov_data(&p->aio_recv, NULL);
	// Do not set aio_recv msg NULL here, breaks CI.
	// nng_ctx_recv could get msg from aio_recv directly
	if (nni_atomic_get_bool(&p->disconnect_pending) ||
	    nni_atomic_get_bool(&p->closed)) {
		// The application no longer accepts packets from this pipe.
		if (msg) {
			nni_aio_set_msg(&p->aio_recv, NULL);
			nni_msg_free(msg);
		}
		if (ack_msg != NULL) {
			nni_msg_free(ack_msg);
		}
		log_trace("pipe is closed abruptly!");
		nni_mtx_unlock(&p->lk);
		return;
	}
	p->ka_refresh = 0;
	if (ack_msg  != NULL) {
		if (p->sender == SEND_IDLE) {
			nano_send_start(p, ack_msg);
		} else {
			if (0 != nni_lmq_put(&p->rlmq, ack_msg)) {
				log_warn("Warning! ack msg lost due to busy socket");
				nni_msg_free(ack_msg);
			}
		}
	}
	if (msg == NULL) {
		nni_mtx_unlock(&p->lk);
		goto end;
	}
	nni_msg_set_pipe(msg, p->id);
	ptr    = nni_msg_body(msg);
	cparam = p->conn_param;
	type = nng_msg_cmd_type(msg);
	switch (type) {
	case CMD_SUBSCRIBE:
		// Fall through
	case CMD_UNSUBSCRIBE:
		// 1. Clone for App layer 2. Clone should be called before being used
		conn_param_clone(cparam);
		if (cparam->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
			len = get_var_integer(ptr + 2, &len_of_varint);
			nni_msg_set_payload_ptr(
			    msg, ptr + 2 + len + len_of_varint);
		} else {
			nni_msg_set_payload_ptr(msg, ptr + 2);
		}
		break;
	case CMD_DISCONNECT:
		if (p->conn_param->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
			rv = nni_mqtt_msg_proto_data_alloc(msg);
			if (rv == 0) {
				rv = nni_mqttv5_msg_decode(msg);
			}
			if (rv == 0) {
				nni_mqtt_proto_data *mqtt =
				    nni_msg_get_proto_data(msg);
				property *prop =
				    mqtt->var_header.disconnect.properties;
				property_data *prop_data = property_get_value(
				    prop, SESSION_EXPIRY_INTERVAL);
				if (prop_data != NULL) {
					uint32_t expiry = prop_data->p_value.u32;
					// MQTT 5 §3.14.2.2.2. An invalid DISCONNECT
					// must not extend the session or cancel its Will.
					if (expiry != 0 &&
					    cparam->session_expiry_interval == 0) {
						rv = PROTOCOL_ERROR;
					} else {
						cparam->session_expiry_interval = expiry;
					}
				}
				if (rv == 0) {
					uint8_t reason = mqtt->var_header.disconnect.reason_code;
					nni_atomic_set(&p->reason_code, reason);
					if (reason == 0) {
						cparam->will_flag = 0;
					}
				}
			} else {
				nni_atomic_set(
				    &p->reason_code, MQTT_ERR_MALFORMED);
			}
		} else {
			rv = nni_mqtt_msg_proto_data_alloc(msg);
			if (rv == 0) {
				rv = nni_mqtt_msg_decode(msg);
			}
			if (rv == 0) {
				p->conn_param->will_flag = 0;
			}
			nni_atomic_set(&p->reason_code, rv == 0 ? 0 : MQTT_ERR_MALFORMED);
		}
		// DISCONNECT borrows cparam. Consume it here so only the owned
		// offline event can reach receivers, even when no ctx is waiting.
		nni_aio_set_msg(&p->aio_recv, NULL);
		nni_mtx_unlock(&p->lk);
		nni_msg_free(msg);
		if (rv == PROTOCOL_ERROR) {
			nano_pipe_disconnect(p, PROTOCOL_ERROR);
		} else {
			nni_pipe_close(p->pipe);
		}
		return;
	case CMD_CONNACK:
	case CMD_PUBLISH:
		// 1. Clone for App layer 2. Clone should be called before being used
		conn_param_clone(cparam);
		break;
	case CMD_PUBACK:
	case CMD_PUBCOMP:
		// rid marks packet ID of resend QoS msg
		NNI_GET16(ptr, ackid);
		p->rid = ackid == UINT16_MAX ? 1 : ackid + 1;
		// resend QoS cache msg if in batch mode
		if (s->conf->batch_resend && p->sender == SEND_IDLE) {
			nmq_req req;
			uint16_t       pid = p->rid;
			req.packet_id  = pid;
			req.msg = NULL;
			size_t         sz = sizeof(nmq_req);
			int rv_opt = nni_pipe_getopt(p->pipe, NMQ_OPT_MQTT_GET_QOS_RESEND,
				&req, &sz, NNI_TYPE_OPAQUE);
			if (rv_opt == 0 && req.msg != NULL) {
				nni_msg *rmsg = req.msg;
				uint16_t real_pid  = req.packet_id;
				// Packet ID is lost if put it to lmq
				// only resend when pipe is free
				nano_msg_set_dup(rmsg);
				p->rid = real_pid == 0xFFFF ? 1 : real_pid + 1;
				nni_aio_set_prov_data(&p->aio_send,
					(void *) (uintptr_t) real_pid);
				log_info("resending qos msg id %u to "
							"pipe %u", pid, p->id);
				nano_send_start(p, rmsg);
			}
		}
		nni_mtx_unlock(&p->lk);
		goto drop;
	case CMD_CONNECT:
	case CMD_PUBREC:
	case CMD_PUBREL:
		nni_mtx_unlock(&p->lk);
		goto drop;
	case CMD_PINGREQ:
		nni_msg_clone(s->pingmsg);
		if (p->sender == SEND_IDLE) {
			nano_send_start(p, s->pingmsg);
		} else {
			if (nni_lmq_put(&p->rlmq, s->pingmsg) != 0) {
				nni_msg_free(s->pingmsg);
			}
		}
		nni_mtx_unlock(&p->lk);
		goto drop;
	default:
		nni_mtx_unlock(&p->lk);
		goto drop;
	}
	nni_mtx_unlock(&p->lk);
	nni_mtx_lock(&s->lk);

	// Close may have won the gap between the pipe and socket locks.
	if (nni_atomic_get_bool(&p->closed)) {
		nni_aio_set_msg(&p->aio_recv, NULL);
		nni_mtx_unlock(&s->lk);
		conn_param_free(cparam);
		nni_msg_free(msg);
		return;
	}
	if ((ctx = nni_list_first(&s->recvq)) == NULL) {
		// No one waiting to receive yet, holding pattern.
		// Dont use waitlmq cache, cause back-pressure.
		if (!nni_list_active(&s->recvpipes, p)) {
			nni_list_append(&s->recvpipes, p);
		} else {
			nni_aio_set_msg(&p->aio_recv, NULL);
			nni_msg_free(msg);
			log_error("Unscheduled receving!");
			if (type == CMD_SUBSCRIBE || type == CMD_UNSUBSCRIBE ||
			    type == CMD_CONNACK || type == CMD_PUBLISH)
				conn_param_free(cparam);
		}
		bool warn = ++s->recv_backlog % (1u << LOG_REDUCE_FACTOR) == 0;
		nni_mtx_unlock(&s->lk);
		if (warn) {
			log_warn("No broker context available to receive");
		}
		return;
	}

	nni_list_remove(&s->recvq, ctx);
	aio       = ctx->raio;
	ctx->raio = NULL;
	nni_aio_set_msg(&p->aio_recv, NULL);

	ctx->pipe_id = p->id;
	log_trace("currently processing pipe_id: %d", p->id);
	nni_mtx_unlock(&s->lk);
	bool ordered = nano_ordered_receive(p, type);
	if (!ordered) {
		// schedule another receive
		nni_pipe_recv(p->pipe, &p->aio_recv);
	}
	// nano_ctx_recv applies the same ordering to backlogged packets.
	nni_aio_set_msg(aio, msg);
	nni_aio_finish_sync(aio, 0, nni_msg_len(msg));
	// This callback pins the source through rearm. Close may still race
	// submission, just as for PUBLISH. The receive callback also checks
	// the stop flags before handing any more packets to the application.
	if (ordered && nano_can_receive(p)) {
		nni_pipe_recv(p->pipe, &p->aio_recv);
	}
	log_trace("end of nano_pipe_recv_cb %p", ctx);
	return;

drop:
	nni_msg_free(msg);
end:
	nni_aio_set_msg(&p->aio_recv, NULL);
	nni_pipe_recv(p->pipe, &p->aio_recv);
	return;
}

static int
nano_sock_set_broker_subscriptions(void *arg, const void *buf, size_t sz,
    nni_opt_type t)
{
	nano_sock *s = arg;
	bool       enable;
	int        rv;

	if ((rv = nni_copyin_bool(&enable, buf, sz, t)) != 0) {
		return rv;
	}
	nni_mtx_lock(&s->lk);
	if (enable != s->broker_subscriptions && nni_id_count(&s->pipes) != 0) {
		rv = NNG_EBUSY;
	} else if (enable && s->conf->db_root == NULL) {
		rv = NNG_EINVAL;
	} else {
		s->broker_subscriptions = enable;
	}
	nni_mtx_unlock(&s->lk);
	return rv;
}

static int
nano_sock_get_broker_subscriptions(void *arg, void *buf, size_t *szp,
    nni_opt_type t)
{
	nano_sock *s = arg;
	nni_mtx_lock(&s->lk);
	bool enable = s->broker_subscriptions;
	nni_mtx_unlock(&s->lk);
	return nni_copyout_bool(enable, buf, szp, t);
}

static int
nano_sock_set_max_ttl(void *arg, const void *buf, size_t sz, nni_opt_type t)
{
	nano_sock *s = arg;
	int        ttl;
	int        rv;

	if ((rv = nni_copyin_int(&ttl, buf, sz, 1, NNI_MAX_MAX_TTL, t)) == 0) {
		nni_atomic_set(&s->ttl, ttl);
	}
	return (rv);
}

static int
nano_sock_get_max_ttl(void *arg, void *buf, size_t *szp, nni_opt_type t)
{
	nano_sock *s = arg;

	return (nni_copyout_int(nni_atomic_get(&s->ttl), buf, szp, t));
}

static int
nano_sock_get_pipe_snapshot(void *arg, void *buf, size_t *szp, nni_opt_type t)
{
	nano_sock              *s = arg;
	nng_mqtt_pipe_snapshot  snapshot = { 0 };
	uint32_t               cursor = 0;
	uint64_t               id;
	size_t                 index = 0;

	// Validate before allocating: a partial copy must never transfer an
	// allocated pointer without its count or leak the snapshot array.
	if (t != NNI_TYPE_OPAQUE) {
		return (NNG_EBADTYPE);
	}
	if (szp == NULL) {
		return (NNG_EINVAL);
	}
	if (*szp < sizeof(snapshot) || buf == NULL) {
		*szp = sizeof(snapshot);
		return (NNG_EINVAL);
	}

	// All map writers use s->lk. Keep the count, allocation, and traversal
	// within the same critical section so map resizing cannot invalidate any
	// part of the traversal. Only scalar IDs escape the protocol component.
	nni_mtx_lock(&s->lk);
	snapshot.count = nni_id_count(&s->pipes);
	if (snapshot.count != 0) {
		if (snapshot.count > SIZE_MAX / sizeof(*snapshot.ids) ||
		    (snapshot.ids = nni_alloc(
		         snapshot.count * sizeof(*snapshot.ids))) == NULL) {
			nni_mtx_unlock(&s->lk);
			return (NNG_ENOMEM);
		}
		while (nni_id_visit(&s->pipes, &id, NULL, &cursor)) {
			NNI_ASSERT(index < snapshot.count);
			snapshot.ids[index++] = (uint32_t) id;
		}
		NNI_ASSERT(index == snapshot.count);
	}
	nni_mtx_unlock(&s->lk);

	return (nni_copyout(&snapshot, sizeof(snapshot), buf, szp));
}

void
nng_mqtt_pipe_snapshot_free(nng_mqtt_pipe_snapshot *snapshot)
{
	if (snapshot != NULL) {
		nni_free(snapshot->ids, snapshot->count * sizeof(*snapshot->ids));
		snapshot->ids   = NULL;
		snapshot->count = 0;
	}
}

#if defined(NNG_SUPP_SQLITE)
static int
nano_sock_get_qos_db(void *arg, void *buf, size_t *szp, nni_opt_type t)
{
	nano_sock *s = arg;

	return (nni_copyout_ptr(s->sqlite_db, buf, szp, t));
}
#endif

static int
nano_sock_get_sendfd(void *arg, void *buf, size_t *szp, nni_opt_type t)
{
	nano_sock *s = arg;
	int        rv;
	int        fd;

	if ((rv = nni_pollable_getfd(&s->writable, &fd)) != 0) {
		return (rv);
	}
	return (nni_copyout_int(fd, buf, szp, t));
}

static int
nano_sock_get_recvfd(void *arg, void *buf, size_t *szp, nni_opt_type t)
{
	nano_sock *s = arg;
	int        rv;
	int        fd;

	if ((rv = nni_pollable_getfd(&s->readable, &fd)) != 0) {
		return (rv);
	}

	return (nni_copyout_int(fd, buf, szp, t));
}

static void
nano_sock_send(void *arg, nni_aio *aio)
{
	nano_sock *s = arg;

	nano_ctx_send(&s->ctx, aio);
}

static void
nano_sock_recv(void *arg, nni_aio *aio)
{
	nano_sock *s = arg;

	nano_ctx_recv(&s->ctx, aio);
}

static void
nano_sock_setdb(void *arg, void *data)
{
	nano_sock *s         = arg;
	conf *     nano_conf = data;

	s->conf = nano_conf;

#ifdef NNG_SUPP_SQLITE
	if (s->conf->sqlite.enable) {
		nni_qos_db_init_sqlite(s->sqlite_db,
		    s->conf->sqlite.mounted_file_path, DB_NAME, true);
		nni_qos_db_reset_pipe(s->conf->sqlite.enable, s->sqlite_db);
	}
#endif

	// check pre-configured session id
	// or switch to lmq for better msg rate?
	for (size_t y = 0; y < nano_conf->pre_sessions.count; y++) {
		conf_session_node *node = nano_conf->pre_sessions.nodes[y];
		uint32_t hashn = nanomq_siphash_32(node->clientid,
			strlen(node->clientid), NULL);
		node->idhash = hashn;
		if (!nano_conf->sqlite.enable) {
			void *qos_db;
			nni_qos_db_init_id_hash(qos_db);
			nng_id_set(nano_conf->ext_qos_db, hashn, qos_db);
		} else {
#ifdef NNG_SUPP_SQLITE
			nni_qos_db_set_pipe(s->conf->sqlite.enable,
				s->sqlite_db, hashn, node->clientid);
			nng_id_set(nano_conf->ext_qos_db, hashn, s->sqlite_db);
			log_warn("Not recommend to use Preset session with SQLite ");
#endif
		}
	}

}


// Applies the listener's peer_cert_as_username setting. When it is enabled,
// the verified client certificate is the client's identity: the username
// becomes the certificate's common name or subject, and the username and
// password the client sent are discarded. Returns SUCCESS, with *cert_auth
// set when the certificate replaced the credentials, or a CONNACK reason code
// refusing a client without a verified certificate carrying that field.
static uint8_t
nano_pipe_peer_cert_as_username(nano_pipe *p, nng_pipe np, bool *cert_auth)
{
	conn_param *cp       = p->conn_param;
	bool        is_v5    = cp->pro_ver == MQTT_PROTOCOL_VERSION_v5;
	int         mode     = PEER_CERT_AS_USERNAME_DISABLE;
	bool        verified = false;
	const char *field;
	char       *username;
	int         rv;

	*cert_auth = false;
	rv = nng_pipe_get_int(np, NANO_PEER_CERT_AS_USERNAME, &mode);
	if (rv == NNG_ENOTSUP ||
	    (rv == 0 && mode == PEER_CERT_AS_USERNAME_DISABLE)) {
		return (NNG_MQTT_SUCCESS);
	}
	if (rv != 0) {
		log_warn("peer_cert_as_username: cannot read listener "
		         "setting: %s",
		    nng_strerror(rv));
		return (is_v5 ? NOT_AUTHORIZED : 0x05);
	}
	field = mode == PEER_CERT_AS_USERNAME_CN ? cp->tls_peer_cn
	                                         : cp->tls_subject;
	if (nng_pipe_get_bool(np, NNG_OPT_TLS_VERIFIED, &verified) != 0 ||
	    !verified || field == NULL || field[0] == '\0') {
		log_warn("peer_cert_as_username: refusing client without a "
		         "verified certificate %s",
		    mode == PEER_CERT_AS_USERNAME_CN ? "common name"
		                                     : "subject");
		return (is_v5 ? NOT_AUTHORIZED : 0x05);
	}
	if ((username = nng_strdup(field)) == NULL) {
		return (is_v5 ? SERVER_UNAVAILABLE : 0x03);
	}
	nng_free(cp->username.body, cp->username.len + 1);
	nng_free(cp->password.body, cp->password.len + 1);
	cp->username.body = username;
	cp->username.len  = strlen(username);
	cp->password.body = NULL;
	cp->password.len  = 0;
	cp->con_flag      = (cp->con_flag | 0x80) & ~0x40;
	*cert_auth        = true;
	return (NNG_MQTT_SUCCESS);
}

bool
nmq_session_compare(conn_param *old_cp, conn_param *new_cp)
{
	if (old_cp == NULL || new_cp == NULL) {
		return false;
	}

	// The 32-bit routing key alone does not establish session identity.
	if (old_cp->clientid.body == NULL || new_cp->clientid.body == NULL ||
	    old_cp->clientid.len != new_cp->clientid.len ||
	    memcmp(old_cp->clientid.body, new_cp->clientid.body,
	        old_cp->clientid.len) != 0) {
		return false;
	}

	const uint8_t *u1   = conn_param_get_username(old_cp);
	const uint8_t *u2   = conn_param_get_username(new_cp);
	uint32_t       len1 = (u1 != NULL) ? old_cp->username.len : 0;
	uint32_t       len2 = (u2 != NULL) ? new_cp->username.len : 0;

	if (u1 != NULL || u2 != NULL) {
		if (u1 == NULL || u2 == NULL || len1 != len2 ||
		    memcmp(u1, u2, len1) != 0) {
			return false;
		}
	}

	const char *cn1 = old_cp->tls_peer_cn;
	const char *cn2 = new_cp->tls_peer_cn;
	if (cn1 != NULL || cn2 != NULL) {
		if (cn1 == NULL || cn2 == NULL || strcmp(cn1, cn2) != 0) {
			return false;
		}
	}

	const char *subject1 = old_cp->tls_subject;
	const char *subject2 = new_cp->tls_subject;
	return (subject1 == NULL || subject2 == NULL)
	    ? subject1 == subject2 : strcmp(subject1, subject2) == 0;
}

// This is the global protocol structure -- our linkage to the core.
// This should be the only global non-static symbol in this file.
static nni_proto_pipe_ops nano_pipe_ops = {
	.pipe_size  = sizeof(nano_pipe),
	.pipe_init  = nano_pipe_init,
	.pipe_fini  = nano_pipe_fini,
	.pipe_start = nano_pipe_start,
	.pipe_close = nano_pipe_close,
	.pipe_stop  = nano_pipe_stop,
};

static nni_proto_ctx_ops nano_ctx_ops = {
	.ctx_size = sizeof(nano_ctx),
	.ctx_init = nano_ctx_init,
	.ctx_fini = nano_ctx_fini,
	.ctx_send = nano_ctx_send,
	.ctx_recv = nano_ctx_recv,
};

static nni_option nano_sock_options[] = {
	{
	    .o_name = NMQ_OPT_MQTT_BROKER_SUBSCRIPTIONS,
	    .o_get  = nano_sock_get_broker_subscriptions,
	    .o_set  = nano_sock_set_broker_subscriptions,
	},
	{
	    .o_name = NNG_OPT_MAXTTL,
	    .o_get  = nano_sock_get_max_ttl,
	    .o_set  = nano_sock_set_max_ttl,
	},
	{
	    .o_name = NNG_OPT_RECVFD,
	    .o_get  = nano_sock_get_recvfd,
	},
	{
	    .o_name = NNG_OPT_SENDFD,
	    .o_get  = nano_sock_get_sendfd,
	},
	{
	    .o_name = NMQ_OPT_MQTT_PIPE_SNAPSHOT,
	    .o_get  = nano_sock_get_pipe_snapshot,
	},
#if defined(NNG_SUPP_SQLITE)
	{
	    .o_name = NMQ_OPT_MQTT_QOS_DB,
	    .o_get  = nano_sock_get_qos_db,
	},
#endif
	{
	    .o_name = NULL,
	},
};

static nni_proto_sock_ops nano_sock_ops = {
	.sock_size    = sizeof(nano_sock),
	.sock_init    = nano_sock_init,
	.sock_fini    = nano_sock_fini,
	.sock_open    = nano_sock_open,
	.sock_close   = nano_sock_close,
	.sock_options = nano_sock_options,
	.sock_send    = nano_sock_send,
	.sock_recv    = nano_sock_recv,
};

static nni_proto nano_tcp_proto = {
	.proto_version  = NNI_PROTOCOL_VERSION,
	.proto_self     = { NNG_NMQ_TCP_SELF, NNG_NMQ_TCP_SELF_NAME },
	.proto_peer     = { NNG_NMQ_TCP_PEER, NNG_NMQ_TCP_PEER_NAME },
	.proto_flags    = NNI_PROTO_FLAG_SNDRCV,
	.proto_sock_ops = &nano_sock_ops,
	.proto_pipe_ops = &nano_pipe_ops,
	.proto_ctx_ops  = &nano_ctx_ops,
};

int
nng_nmq_tcp0_open(nng_socket *sidp)
{
	log_debug("open up nmq tcp0 protocol.");
	return (nni_proto_mqtt_open(sidp, &nano_tcp_proto, nano_sock_setdb));
}
