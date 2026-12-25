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

typedef struct nano_pipe   nano_pipe;
typedef struct nano_sock   nano_sock;
typedef struct nano_ctx    nano_ctx;
typedef struct cs_msg_list cs_msg_list;

static void        nano_pipe_send_cb(void *);
static void        nano_pipe_recv_cb(void *);
static void        nano_pipe_fini(void *);
static int         nano_pipe_close(void *);

static inline void close_pipe(nano_pipe *p);

static uint16_t tmp_id = 1000;
static uint32_t rotate = 0, rotate2 = 0;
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
	nni_msg       *pingmsg;
	nni_atomic_int ttl;
#if defined(SUPP_LICENSE_DK) || defined(SUPP_LICENSE_STD)
	uint64_t       lc;
	bool           lic_valid;
#endif
	nni_id_map     pipes;
	nni_id_map     cached_sessions;
	nni_lmq        waitlmq;   // this is for receving
	nni_list       recvpipes; // list of pipes with data to receive
	nni_list       recvq;
	nano_ctx       ctx; // base socket
	nni_pollable   readable;
	nni_pollable   writable;
	conf          *conf;
	void          *db;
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
	// disconnect reason; set from cb threads, read while closing
	nni_atomic_int reason_code;
	uint32_t    id;  // pipe id of nni_pipe
	uint16_t    rid; // index of packet ID for resending
	uint16_t    keepalive;
	uint16_t 	ka_refresh; // ka_refresh count how many times the keepalive
	                     	// timer has been triggered
	bool          busy;
	bool          event; // indicates if exposure disconnect event is valid
	bool          connacked; // indicates if broker has replied CONNACK
	bool          admitted; // session installed under the broker lock
	void         *tree;  // root node of db tree
	void         *nano_qos_db; // 'sqlite' or 'nni_id_hash_map'
	nni_aio       aio_send;
	nni_aio       aio_recv;
	nni_aio       aio_timer;
	// Under broker->lk: queued on recvpipes, or on a receiver's stack-local
	// resume list during synchronous backlog delivery. Close/fini unlinks it.
	nni_list_node rnode;
	nni_atomic_bool closed;
};

// Flush lmq and conn_param
void
nano_nni_lmq_flush(nni_lmq *lmq, bool cp)
{
	while (lmq->lmq_len > 0) {
		nng_msg *msg = lmq->lmq_msgs[lmq->lmq_get++];
		lmq->lmq_get &= lmq->lmq_mask;
		lmq->lmq_len--;
		if (cp)
			conn_param_free(nni_msg_get_conn_param(msg));
		nni_msg_free(msg);
	}
}


// only use for sending lmq
static int
nano_nni_lmq_resize(nni_lmq *lmq, size_t cap)
{
	nng_msg  *msg;
	nng_msg **newq;
	size_t    alloc;
	size_t    len;

	alloc = 2;
	while (alloc < cap) {
		alloc *= 2;
	}

	newq = nni_alloc(sizeof(nng_msg *) * alloc);
	if (newq == NULL) {
		return (NNG_ENOMEM);
	}

	len = 0;
	while ((len < cap) && (nni_lmq_get(lmq, &msg) == 0)) {
		newq[len++] = msg;
	}

	// Flush anything left over.
	nano_nni_lmq_flush(lmq, false);

	nni_free(lmq->lmq_msgs, lmq->lmq_alloc * sizeof(nng_msg *));
	lmq->lmq_msgs  = newq;
	lmq->lmq_cap   = cap;
	lmq->lmq_alloc = alloc;
	lmq->lmq_mask  = alloc - 1;
	lmq->lmq_len   = len;
	lmq->lmq_put   = len;
	lmq->lmq_get   = 0;

	return (0);
}

void
nano_nni_lmq_fini(nni_lmq *lmq)
{
	if (lmq == NULL) {
		return;
	}

	/* Free any orphaned messages. */
	while (lmq->lmq_len > 0) {
		nng_msg *msg = lmq->lmq_msgs[lmq->lmq_get++];
		lmq->lmq_get &= lmq->lmq_mask;
		lmq->lmq_len--;
		nni_msg_free(msg);
	}

	nni_free(lmq->lmq_msgs, lmq->lmq_alloc * sizeof(nng_msg *));
}

static void
nano_pipe_timer_cb(void *arg)
{
	nano_pipe *      p            = arg;
	uint32_t         qos_duration = p->broker->conf->qos_duration;
	float            qos_backoff  = p->broker->conf->backoff;
	nni_pipe        *npipe        = p->pipe;
	nni_time         time;
	int 		 rv = 0;

#ifdef NNG_SUPP_SQLITE
	bool is_sqlite = p->broker->conf->sqlite.enable;
#endif
	rv = nng_aio_result(&p->aio_timer);
	if (rv != 0) {
		if (rv == NNG_ECONNABORTED) {
			log_warn("closing pipe due to session conflict");
			nni_pipe_close(p->pipe);
		}
		return;
	}
	// lock sock first for cached_sessions
	nano_sock *sock = p->broker;
	if (nni_atomic_get_bool(&npipe->cache)) {
		nni_mtx_lock(&sock->lk);
		nng_time will_intval = p->conn_param->will_delay_interval;
		nng_time session_int = p->conn_param->session_expiry_interval;
		p->ka_refresh++;
		time = (uint64_t)(p->ka_refresh * (qos_duration));
		rv += will_intval > 0 ? (nng_clock() > will_intval ? 1 : 0) : 0;
		if (p->conn_param->pro_ver == MQTT_PROTOCOL_VERSION_v311)
			rv += session_int > 0 ? (time > session_int ? 1 : 0) : 0;
		else
			rv += (time > session_int ? 1 : 0);
		// check session expiry interval
		log_trace("check session alive time %lu", time);
		if (rv) {
			// EXPIRED. close pipe & clean previous session
			nano_pipe *old;
			nano_sock *s = p->broker;

			old = nni_id_get(&s->cached_sessions, p->pipe->p_id);
			if (old != NULL) {
				old->event       = true;
				nni_atomic_set_bool(&old->pipe->cache, false);
#ifdef NNG_SUPP_SQLITE
				nni_qos_db_remove_by_pipe(is_sqlite,
				    old->nano_qos_db, old->pipe->p_id);
				nni_qos_db_remove_pipe(is_sqlite,
				    old->nano_qos_db, old->pipe->p_id);
				nni_qos_db_remove_unused_msg(
				    is_sqlite, old->nano_qos_db);
#endif
				nni_id_remove(
				    &s->cached_sessions, p->pipe->p_id);
			}
			nni_atomic_set(&p->reason_code, 0x8E);
			nni_mtx_unlock(&sock->lk);
			nni_pipe_close(p->pipe);
			return;
		}
		nni_sleep_aio(qos_duration * 1000, &p->aio_timer);
		nni_mtx_unlock(&sock->lk);
		return;
	}
	nni_mtx_lock(&p->lk);
	if (nni_atomic_get_bool(&p->closed)) {
		// stop sending msg to closed pipe
		nni_mtx_unlock(&p->lk);
		log_warn("pipe is already closed");
		return;
	}
	// According to the MQTT protocol, when keepalive is 0, the server should not check the keepalive timeout.
	if (p->keepalive != 0) {
		float time_diff = p->ka_refresh * (qos_duration) * 1000 - p->keepalive * qos_backoff * 1000;
		log_trace("check pipe keepalive interval %d backoff %f, ka %d",
		    p->keepalive, qos_backoff, p->ka_refresh);
		if (time_diff > 0) {
			log_warn("Warning: close pipe %u & kick client due to "
			         "KeepAlive timeout!", p->id);
			nni_atomic_set(&p->reason_code, NMQ_KEEP_ALIVE_TIMEOUT);
			nni_mtx_unlock(&p->lk);
			nni_pipe_close(p->pipe);
			return;
		}
	}
	p->ka_refresh++;

	if (!p->busy && p->connacked) {
		uint16_t pid = p->rid;
		nmq_req  req = { .packet_id = pid };
		size_t         sz = sizeof(nmq_req);
		int rv_opt = nni_pipe_getopt(p->pipe, NMQ_OPT_MQTT_GET_QOS_RESEND,
		    &req, &sz, NNI_TYPE_OPAQUE);
		if (rv_opt == 0 && req.msg != NULL) {
			nni_msg *rmsg = req.msg;
			uint16_t real_pid  = req.packet_id;
			p->rid        = real_pid == 0xFFFF ? 1 : real_pid + 1;
			p->busy       = true;
			if (!req.transport_sets_dup) {
				nano_msg_set_dup(rmsg);
			}
			nni_aio_set_prov_data(
			    &p->aio_send, (void *) (uintptr_t) real_pid);
			nni_aio_set_msg(&p->aio_send, rmsg);
			log_info("resending qos msg id %u to pipe %u",
				pid, p->id);
			nni_pipe_send(p->pipe, &p->aio_send);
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
			if (nni_msg_get_type(msg) == CMD_PUBLISH &&
			    nni_msg_get_pub_qos(msg) > 0) {
				nni_msg_clone(msg);
				nni_qos_db_set(is_sqlite, qos_db,
				    pipe, tmp_id, msg);
				tmp_id ++;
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
	if (nni_msg_cmd_type(msg) == CMD_CONNACK)
		p->connacked = true;
	if (!p->busy && p->connacked == true) {
		p->busy = true;
		nni_aio_set_msg(&p->aio_send, msg);
		nni_pipe_send(p->pipe, &p->aio_send);
		nni_mtx_unlock(&p->lk);
		nni_aio_set_msg(aio, NULL);
		return;
	}

	// Honor cancellation and a zero timeout without retaining the context.
	if ((rv = nni_aio_schedule(aio, NULL, NULL)) != 0) {
		nni_msg_free(msg);
		nni_mtx_unlock(&p->lk);
		nni_aio_set_msg(aio, NULL);
		return;
	}
	log_debug("pipe %d occupied! resending in cb!", pipe);
	if (nni_lmq_full(&p->rlmq)) {
		// Make space for the new message.
		if (nni_lmq_cap(&p->rlmq) <= NANO_MAX_QOS_PACKET) {
			if ((rv = nano_nni_lmq_resize(
			         &p->rlmq, nni_lmq_cap(&p->rlmq) * 2)) != 0) {
				log_warn("warning msg dropped!");
				nni_msg *old;
				nni_lmq_get(&p->rlmq, &old);
				nni_msg_free(old);
			}
		} else {
			rotate2 ++;
			// Warning msg lost due to reach the limit of lmq
			if (rotate2 >> LOG_REDUCE_FACTOR & 0x01) {
				log_warn("Warning: msg lost due to reach the limit of lmq");
				rotate2 = rotate2 >> LOG_REDUCE_FACTOR;
			}

			nni_msg_free(msg);
			nni_mtx_unlock(&p->lk);
			nni_aio_set_msg(aio, NULL);
			return;
		}
	}

	nni_lmq_put(&p->rlmq, msg);

	nni_mtx_unlock(&p->lk);
	nni_aio_set_msg(aio, NULL);
	return;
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
	nni_id_map_fini(&s->cached_sessions);
	// flush msg and conn params in waitlmq
	nano_nni_lmq_flush(&s->waitlmq, true);
	nni_lmq_fini(&s->waitlmq);
	nano_ctx_fini(&s->ctx);
	nni_pollable_fini(&s->writable);
	nni_pollable_fini(&s->readable);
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

	nni_id_map_init(&s->pipes, 0, 0, false);
	nni_id_map_init(&s->cached_sessions, 0, 0, false);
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
	nano_nni_lmq_fini(&p->rlmq);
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
	p->broker      = s;
	p->ka_refresh  = 0;
	p->event       = true;
	p->connacked   = false;
	p->admitted    = false;
	p->tree        = sock->db;
	if (p->conn_param != NULL)
		p->keepalive   = p->conn_param->keepalive_mqtt;
	if (!p->broker->conf->sqlite.enable && pipe->nano_qos_db == NULL) {
		nni_qos_db_init_id_hash(pipe->nano_qos_db);
	}

	return (0);
}

static int
nano_pipe_start(void *arg)
{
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

	nni_msg_alloc(&msg, 0);
	conn_param_clone(p->conn_param);

#ifdef NNG_SUPP_SQLITE
	if (is_sqlite) {
		npipe->nano_qos_db = s->sqlite_db;
		p->nano_qos_db     = s->sqlite_db;
	}
#endif
	// Get IPv4 ADDR of client
	nng_sockaddr addr = { 0 };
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
	} else if (addr.s_family == NNG_AF_IPC) {
		snprintf(p->conn_param->ip_addr_v4,
		    sizeof(p->conn_param->ip_addr_v4), "%s", "uds");
		snprintf(p->conn_param->server_port,
		    sizeof(p->conn_param->server_port), "%s", "0");
	}
auth_verify:
	rv = verify_connect(p->conn_param, s->conf);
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
#if defined(SUPP_LICENSE_DK) || defined(SUPP_LICENSE_STD)
	if (rv == 0) {
		nni_mtx_lock(&s->lk);
		if (nni_id_count(&s->pipes) + 1 > s->lc || !s->lic_valid) {
			rv = QUOTA_EXCEEDED;
			log_warn("Client quota exceeded or license expired");
		}
		nni_mtx_unlock(&s->lk);
	}
#endif
	if (rv == 0) {
		// Must set pid after ACL/Auth & quota check, before s->lock!
		clientid_key = nanomq_siphash_32(
			clientid, conn_param_get_clientid_len(p->conn_param), NULL);
		int err = nni_pipe_set_pid(npipe, clientid_key);
		if (err != 0) {
			conn_param_free(p->conn_param);
			nni_msg_free(msg);
			return err;
		}
	}

	nni_mtx_lock(&s->lk);
	p->id = nni_pipe_id(npipe);
	// Dont register pipe during the racing window in case of zombie pipe
	if (nni_pipe_is_closed(npipe) || nni_atomic_get_bool(&npipe->cache)) {
		if (nni_atomic_get_bool(&npipe->cache)) {
			if (rv != NNG_MQTT_SUCCESS) {
				if (nni_id_get(&s->cached_sessions, npipe->p_id) == p) {
					nni_id_remove(&s->cached_sessions, npipe->p_id);
				}
				nni_atomic_set_bool(&npipe->cache, false);
			} else {
				nni_sleep_aio(
				    s->conf->qos_duration * 1500, &p->aio_timer);
			}
		}
		nni_mtx_unlock(&s->lk);
		conn_param_free(p->conn_param);
		nni_msg_free(msg);
		return NNG_ECLOSED;
	}
#if defined(SUPP_LICENSE_DK) || defined(SUPP_LICENSE_STD)
	if (rv == 0 && (nni_id_count(&s->pipes) + 1 > s->lc || !s->lic_valid)) {
		rv = QUOTA_EXCEEDED;
		log_warn("Client quota exceeded or license expired");
	}
#endif
	nmq_connack_encode(msg, s->conf, p->conn_param, rv);
	if (rv != 0) {
		// Send rejection CONNACK directly on the transport without
		// registering p in s->pipes or emitting an online event.
		// Return 0 so the listener keeps the pipe open until aio_send
		// completes (or times out) and nano_pipe_send_cb closes it.
		log_warn("Invalid auth info or authentication denied");
		p->conn_param->will_flag   = 0;
		p->conn_param->clean_start = 1;
		p->event                   = false;
		nni_msg_set_cmd_type(msg, CMD_CONNACK);
		conn_param_free(p->conn_param);
		nni_mtx_lock(&p->lk);
		p->busy = true;
		nni_mtx_unlock(&p->lk);
		nni_mtx_unlock(&s->lk);
		nni_aio_set_timeout(&p->aio_send, 5000);
		nni_aio_set_msg(&p->aio_send, msg);
		nni_pipe_send(p->pipe, &p->aio_send);
		return (0);
	}

	log_debug("change p_id by hashing %d rv %d", clientid_key, rv);
	bool swap = false;
	old = nni_id_get(&s->cached_sessions, p->pipe->p_id);
	if (old != NULL)
		swap = nmq_session_compare(old->conn_param, p->conn_param);
	if (p->conn_param->clean_start == 0 && swap == true) {
		// The transport moves the subscription list and QoS state together
		// under its lock. The new pipe has not started receiving yet.
		void *empty_db = npipe->nano_qos_db;
		old->pipe->tpipe = npipe;
		int err = nni_pipe_peer(old->pipe);
		old->pipe->tpipe = NULL;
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
		// set event to false so that no notification will be sent
		p->event = false;
		// set event of old pipe to false and discard it.
		old->event = false;
		// a resumed session keeps its pending Will only until the delay elapses
		if (conn_param_get_will_delay_timestamp(old->conn_param) >
		    nng_clock()) {
			// it is not your time yet, do not send will msg
			old->conn_param->will_flag = 0;
		}
		nni_id_remove(&s->cached_sessions, p->pipe->p_id);
	} else if (old != NULL) {
		// clean previous session
		old->event = true;
		nni_atomic_swap_bool(&old->pipe->cache, false);
#ifdef NNG_SUPP_SQLITE
		nni_qos_db_remove_by_pipe(
			is_sqlite, old->nano_qos_db, old->pipe->p_id);
		nni_qos_db_remove_pipe(
			is_sqlite, old->nano_qos_db, old->pipe->p_id);
		nni_qos_db_remove_unused_msg(
			is_sqlite, old->nano_qos_db);
#endif
		nni_id_remove(&s->cached_sessions, p->pipe->p_id);
		log_info("cleaning session %u from cache", p->pipe->p_id);
	}
#ifdef NNG_SUPP_SQLITE
	nni_qos_db_set_pipe(is_sqlite, p->pipe->nano_qos_db, p->id, clientid);
#endif
	// pipe_id is just random value of id_dyn_val with self-increment.
	nni_id_set(&s->pipes, p->id, p);
	p->admitted = true;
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

	// close old one (bool to prevent disconnect_ev)
	// check if pointer is different later
	if (old) {
		// Try aio abort to close old pipe due to data racing in reaper.
		nni_aio_abort(&old->aio_timer, NNG_ECONNABORTED);
	}
	nni_sleep_aio(s->conf->qos_duration * 1500, &p->aio_timer);
	nni_msg_set_cmd_type(msg, CMD_CONNACK);
	if (p->event == false) {
		// set session present in connack
		nmq_connack_session(msg, true);
	}
	nni_msg_set_conn_param(msg, p->conn_param);
	conn_param_free(p->conn_param);
	// There is no need to check the  state of aio_recv
	// Since pipe_start is definetly the first cb to be excuted of pipe.
	nni_aio_set_msg(&p->aio_recv, msg);
	nni_mtx_unlock(&s->lk);
	// connection rate is not fast enough in this way.
	nni_aio_finish_sync(&p->aio_recv, 0, nni_msg_len(msg));
	nni_atomic_set_bool(&p->closed, false);
	return (0);
}

// please use it within a pipe+sock lock
static inline void
close_pipe(nano_pipe *p)
{
	nano_pipe *t = NULL;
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
	// only remove matched pipe, could have been overwritten
	t = nni_id_get(&s->pipes, nni_pipe_id(p->pipe));
	if (t == p) {
#ifdef NNG_SUPP_SQLITE
		// A clean session has no offline recipient. Drop its deliveries
		// and mapping before the same client ID can be admitted again.
		// Cached sessions return before close_pipe. A configured preset
		// or a nonzero MQTT 5 expiry still owns the persistent rows.
		if (s->conf->sqlite.enable && p->conn_param->clean_start &&
		    (p->conn_param->pro_ver != MQTT_PROTOCOL_VERSION_v5 ||
		        p->conn_param->session_expiry_interval == 0) &&
		    (s->conf->ext_qos_db == NULL ||
		        nng_id_get(s->conf->ext_qos_db, p->id) == NULL)) {
			nni_qos_db_remove_by_pipe(true, p->nano_qos_db, p->id);
			nni_qos_db_remove_pipe(true, p->nano_qos_db, p->id);
			nni_qos_db_remove_unused_msg(true, p->nano_qos_db);
		}
#endif
		nni_id_remove(&s->pipes, nni_pipe_id(p->pipe));
		nng_atomic_set(s->conf->lc, nni_id_count(&s->pipes));
	}
	nano_nni_lmq_flush(&p->rlmq, false);
}

static int
nano_pipe_close(void *arg)
{
	nano_pipe *p = arg;
	nano_sock *s = p->broker;
	nano_ctx  *ctx;
	nni_aio   *aio = NULL;
	nni_msg   *msg;
	nni_pipe  *npipe        = p->pipe;
	char      *clientid     = NULL;

	log_trace(" ########### nano_pipe_close clock [%p] ########### ", p);
	if (nni_atomic_get_bool(&npipe->cache)) {
		// not first time we trying to close stored session pipe
		nni_atomic_swap_bool(&npipe->p_closed, false);
		return -1;
	}
	nni_mtx_lock(&s->lk);
	nni_mtx_lock(&p->lk);
	// we freed the conn_param when restoring pipe
	// so check status of conn_param. just let it close silently
	if (!p->admitted) {
		// A pending connection owns no session to cache or retire.
		p->event = false;
	} else if (p->conn_param->clean_start == 0) {
		// cache this pipe
		clientid = (char *) conn_param_get_clientid(p->conn_param);
	}
	if (clientid) {
		nni_pipe *new_pipe = NULL;
		if (nni_pipe_find(&new_pipe, npipe->p_id) == 0) {
			nni_pipe_rele(new_pipe);
			if (new_pipe == npipe) {
				log_info("A keeping Session is step down");
			} else {
				// client with session stored is kicking itself
				log_info("A keeping Session is kicked out");
				// also cache kicked session
				// merging 2 pipes together in pipe start
			}
			log_info("session stored %u", npipe->p_id);
			nni_id_set(&s->cached_sessions, npipe->p_id, p);
			// set event to false avoid of sending the disconnecting msg
			p->event     = false;
			nni_atomic_set_bool(&npipe->cache, true);
			// set clean start to 1, prevent caching session twice
			p->conn_param->clean_start = 1;
			nni_atomic_swap_bool(&npipe->p_closed, false);
			if (nni_list_node_active(&p->rnode)) {
				nni_msg *tmsg = nni_aio_get_msg(&p->aio_recv);
				if (tmsg) {
					uint8_t type = nng_msg_cmd_type(tmsg);
					if (type == CMD_SUBSCRIBE ||
					    type == CMD_UNSUBSCRIBE ||
					    type == CMD_CONNACK ||
					    type == CMD_PUBLISH)
						conn_param_free(p->conn_param);
					nni_msg_free(tmsg);
					nni_aio_set_msg(&p->aio_recv, NULL);
				}
				// A cached source must not resume an in-progress delivery.
				nni_list_node_remove(&p->rnode);
			}
			nano_nni_lmq_flush(&p->rlmq, false);
			nni_mtx_unlock(&p->lk);
			nni_mtx_unlock(&s->lk);
			return -1;
		} else {
			// An Unknown pipe with session keeping shall never happen
			log_error("A untracked pipe is closing!");
		}
	} else {
		nni_aio_close(&p->aio_send);
		nni_aio_close(&p->aio_recv);
		nni_aio_close(&p->aio_timer);
	}
	close_pipe(p);

	// TODO send disconnect msg to client if needed.
	// depends on MQTT V5 reason code
	// create disconnect event msg
	if (p->event) {
		msg = nano_msg_notify(p->conn_param,
		    (uint8_t) nni_atomic_get(&p->reason_code), 0, false);
		if (msg == NULL) {
			p->event = false; // pipe_fini still owns the session.
			nni_mtx_unlock(&p->lk);
			nni_mtx_unlock(&s->lk);
			return 0;
		}
		nni_msg_set_conn_param(msg, p->conn_param);
		nni_msg_set_cmd_type(msg, CMD_DISCONNECT_EV);
		nni_msg_set_pipe(msg, p->id);

		// expose disconnect event
		if ((ctx = nni_list_first(&s->recvq)) != NULL) {
			// The application takes both the session and the event.
			conn_param_clone(p->conn_param);
			aio       = ctx->raio;
			ctx->raio = NULL;
			nni_list_remove(&s->recvq, ctx);
			nni_mtx_unlock(&p->lk);
			nni_mtx_unlock(&s->lk);
			nni_aio_set_msg(aio, msg);
			nni_aio_finish(aio, 0, nni_msg_len(msg));
			return 0;
		}
		// The queue holds only the session reference until delivery.
		if ((nni_lmq_full(&s->waitlmq) &&
		        nni_lmq_resize(&s->waitlmq,
		            nni_lmq_cap(&s->waitlmq) * 2) != 0) ||
		    nni_lmq_put(&s->waitlmq, msg) != 0) {
			log_error("Failed to queue disconnect event");
			p->event = false;
			nni_msg_free(msg);
		}
	}
	nni_mtx_unlock(&p->lk);
	nni_mtx_unlock(&s->lk);
	return 0;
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
		nni_atomic_set(&p->reason_code, rv);
		nni_pipe_close(p->pipe);
		return;
	}
	nni_mtx_lock(&p->lk);
	if (!p->admitted) {
		p->busy = false;
		nni_mtx_unlock(&p->lk);
		nni_pipe_close(p->pipe);
		return;
	}

	nni_aio_set_prov_data(&p->aio_send, 0);
	if (p->connacked)
		if (nni_lmq_get(&p->rlmq, &msg) == 0) {
			nni_aio_set_msg(&p->aio_send, msg);
			log_trace("rlmq msg resending! %ld msgs left\n",
				nni_lmq_len(&p->rlmq));
			nni_pipe_send(p->pipe, &p->aio_send);
			nni_mtx_unlock(&p->lk);
			return;
		}

	p->busy = false;
	nni_mtx_unlock(&p->lk);
	return;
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
		// Match the two references transferred by direct delivery.
		conn_param_clone(nni_msg_get_conn_param(msg));
		ctx->recv_active = false;
		nni_mtx_unlock(&s->lk);
		nni_aio_set_msg(aio, msg);
		// Each synchronous delivery has detached its resume registration before reaching "again".
		nni_aio_finish(aio, 0, nni_msg_len(msg));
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
	if (nni_msg_get_type(msg) != CMD_PUBLISH) {
		// Control packets retain their asynchronous completion semantics.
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
		if (!nni_pipe_is_closed(p->pipe) &&
		    !nni_atomic_get_bool(&p->closed) &&
		    !nni_atomic_get_bool(&p->pipe->cache)) {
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

static inline void
nano_pipe_recv_rearm(nano_pipe *p)
{
	nni_mtx_lock(&p->lk);
	if (!nni_pipe_is_closed(p->pipe) &&
	    !nni_atomic_get_bool(&p->closed) &&
	    !nni_atomic_get_bool(&p->pipe->cache)) {
		nni_pipe_recv(p->pipe, &p->aio_recv);
	}
	nni_mtx_unlock(&p->lk);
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
	int         rv = 0;

	if ((rv = nni_aio_result(&p->aio_recv)) != 0) {
		// unexpected disconnect
		nni_atomic_set(&p->reason_code, rv);
		nni_pipe_close(p->pipe);
		return;
	}
	log_trace(" ######### nano_pipe_recv_cb ######### ");
	nni_mtx_lock(&p->lk);
	p->ka_refresh = 0;
	msg           = nni_aio_get_msg(&p->aio_recv);
	ack_msg       = nni_aio_get_prov_data(&p->aio_recv);
	nni_aio_set_prov_data(&p->aio_recv, NULL);
	// Do not set aio_recv msg NULL here, breaks CI.
	// nng_ctx_recv could get msg from aio_recv directly
	if (nni_atomic_get_bool(&p->closed) ||
	    nni_atomic_get_bool(&p->pipe->cache)) {
		// If we are closed, then we can't return data.
		// This drops DISCONNECT packet.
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
	if (ack_msg  != NULL) {
		if (!p->busy) {
			p->busy = true;
			nni_aio_set_msg(&p->aio_send, ack_msg);
			nni_pipe_send(p->pipe, &p->aio_send);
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
				if (prop_data) {
					p->conn_param
					    ->session_expiry_interval =
					    prop_data->p_value.u32;
				}
				if(mqtt->var_header.disconnect.reason_code == 0) {
					p->conn_param->will_flag = 0;
					if (p->conn_param->session_expiry_interval == 0)
						p->conn_param->clean_start = 1;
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
		nni_pipe_close(p->pipe);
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
		if (s->conf->batch_resend && !p->busy) {
			uint16_t pid = p->rid;
			nmq_req  req = { .packet_id = pid };
			size_t         sz = sizeof(nmq_req);
			int rv_opt = nni_pipe_getopt(p->pipe, NMQ_OPT_MQTT_GET_QOS_RESEND,
				&req, &sz, NNI_TYPE_OPAQUE);
			if (rv_opt == 0 && req.msg != NULL) {
				nni_msg *rmsg = req.msg;
				uint16_t real_pid  = req.packet_id;
				// Packet ID is lost if put it to lmq
				// only resend when pipe is free
				p->busy = true;
				if (!req.transport_sets_dup) {
					nano_msg_set_dup(rmsg);
				}
				p->rid = real_pid == 0xFFFF ? 1 : real_pid + 1;
				nni_aio_set_prov_data(&p->aio_send,
					(void *) (uintptr_t) real_pid);
				nni_aio_set_msg(&p->aio_send, rmsg);
				log_info("resending qos msg id %u to "
							"pipe %u", pid, p->id);
				nni_pipe_send(p->pipe, &p->aio_send);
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
		if (!p->busy) {
			p->busy = true;
			nni_aio_set_msg(&p->aio_send, s->pingmsg);
			nni_pipe_send(p->pipe, &p->aio_send);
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
	if (nni_atomic_get_bool(&p->closed) ||
	    nni_atomic_get_bool(&p->pipe->cache)) {
		nni_aio_set_msg(&p->aio_recv, NULL);
		nni_msg_free(msg);
		if (type == CMD_SUBSCRIBE || type == CMD_UNSUBSCRIBE ||
		    type == CMD_CONNACK || type == CMD_PUBLISH) {
			conn_param_free(cparam);
		}
		log_trace("pipe is closed abruptly!");
		nni_mtx_unlock(&s->lk);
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
		nni_mtx_unlock(&s->lk);
		// this gonna cause broker lagging, so we reduce outputs 1 in 256
		rotate ++;
		if (rotate >> LOG_REDUCE_FACTOR & 0x01) {
			log_warn("no ctx found!! create more ctxs!");
			rotate  = rotate >> LOG_REDUCE_FACTOR;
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
	if (type != CMD_PUBLISH) {
		// schedule another receive
		nano_pipe_recv_rearm(p);
	}
	// The broker must fan out PUBLISH synchronously before this returns.
	// Starting the next receive before completion would let another worker
	// overtake it, even though this completion itself is synchronous.
	// nano_ctx_recv applies the same ordering to backlogged PUBLISH.
	nni_aio_set_msg(aio, msg);
	nni_aio_finish_sync(aio, 0, nni_msg_len(msg));
	if (type == CMD_PUBLISH) {
		// The active receive callback protects p until we return. Rearm
		// outside the socket lock, so independent publishers stay parallel.
		nano_pipe_recv_rearm(p);
	}
	log_trace("end of nano_pipe_recv_cb %p", ctx);
	return;

drop:
	nni_msg_free(msg);
end:
	nni_aio_set_msg(&p->aio_recv, NULL);
	nano_pipe_recv_rearm(p);
	return;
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

#if defined(SUPP_LICENSE_DK) || defined(SUPP_LICENSE_STD)
static int
nano_sock_set_max_client(void *arg, const void *v, size_t sz, nni_opt_type t)
{
	nano_sock *s = arg;
	uint64_t   tmp;
	int rv;

	if ((rv = nni_copyin_u64(&tmp, v, sz, t)) == 0) {
		s->lc = tmp;
	}
	return (rv);
}

static int
nano_sock_get_num_client(void *arg, void *v, size_t *szp, nni_opt_type t)
{
	nano_sock *s = arg;
	int        rv;

	rv = nni_copyout_int(nni_id_count(&s->pipes), v, szp, t);
	return (rv);
}

static int
nano_sock_set_lic_valid(void *arg, const void *v, size_t sz, nni_opt_type t)
{
	nano_sock *s = arg;
	bool tmp;
	int rv;

	if ((rv = nni_copyin_bool(&tmp, v, sz, t)) == 0) {
		s->lic_valid = tmp;
	}
	return (rv);
}

#endif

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
	s->db   = nano_conf->db_root;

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


bool
nmq_session_compare(conn_param *old_cp, conn_param *new_cp)
{
	if (old_cp == NULL || new_cp == NULL) {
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
#if defined(SUPP_LICENSE_DK) || defined(SUPP_LICENSE_STD)
	{
	    .o_name = NMQ_OPT_MAX_CLIENTS,
	    .o_set  = nano_sock_set_max_client,
	},
	{
	    .o_name = NMQ_OPT_GET_CLIENTS,
	    .o_get  = nano_sock_get_num_client,
	},
	{
	    .o_name = NMQ_OPT_LIC_VALID,
	    .o_set  = nano_sock_set_lic_valid,
	},
#endif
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
