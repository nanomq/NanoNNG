//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "nng/protocol/mqtt/nmq_mqtt.h"
#include "nng/supplemental/nanolib/hash_table.h"
#include "nng/supplemental/nanolib/mqtt_db.h"
#include "supplemental/mqtt/mqtt_msg.h"
#include "supplemental/mqtt/mqtt_qos_db_api.h"
#include <nuts.h>

typedef struct {
	nni_pipe   *pipe;
	conn_param *cp;
	nni_aio    *recv;
	nni_aio    *send;
	unsigned    submissions;
	unsigned    wire_closes;
	unsigned    final_closes;
	bool        closed_on_entry;
	nni_pipe   *resume_on_close;
	nni_mtx     lock;
	nni_list    filters;
} source;

// Only interrupt the injecting thread. Both nano_sock and nano_pipe start
// with their mutex. Disarm before calling back into the protocol.
static __thread struct {
	nni_mtx  *lock;
	nni_pipe *pipe;
	void    (*action)(nni_pipe *);
} hook;
static __thread nni_aio **capture_timer;
static __thread nni_thr *pending_close;

extern void __real_nni_mtx_lock(nni_mtx *);
extern void __real_nni_sleep_aio(nng_duration, nni_aio *);

void
__wrap_nni_mtx_lock(nni_mtx *lock)
{
	if (lock == hook.lock) {
		hook.lock = NULL;
		if (pending_close != NULL) {
			__real_nni_mtx_lock(lock);
			nni_thr_run(pending_close);
			pending_close = NULL;
			return;
		}
		hook.action(hook.pipe);
	}
	__real_nni_mtx_lock(lock);
}

void
__wrap_nni_sleep_aio(nng_duration ms, nni_aio *aio)
{
	if (capture_timer != NULL) {
		// The test completes this tick synchronously at the handoff.
		*capture_timer = aio;
		capture_timer  = NULL;
		NUTS_PASS(nni_aio_begin(aio));
		return;
	}
	__real_nni_sleep_aio(ms, aio);
}

static int
source_init(void *arg, nni_pipe *pipe)
{
	source *src = arg;
	src->pipe = pipe;
	// A real listener holds the socket until its pipes have been reaped.
	// Our synthetic listener is detached and a timer can queue a late reap.
	nni_sock_hold(pipe->p_sock);
	nni_mtx_init(&src->lock);
	NNI_LIST_INIT(&src->filters, struct subinfo, node);
	pipe->sub_lock = &src->lock;
	pipe->subinfol = &src->filters;
	nni_pipe_set_conn_param(pipe, src->cp);
	conn_param_clone(src->cp);
	return 0;
}

static void
source_recv(void *arg, nni_aio *aio)
{
	source *src = arg;
	src->submissions++;
	if (nni_aio_begin(aio) == 0) {
		src->recv = aio;
	}
}

static void
source_send(void *arg, nni_aio *aio)
{
	source *src = arg;
	NUTS_ASSERT(src->send == NULL);
	NUTS_PASS(nni_aio_begin(aio));
	src->send = aio;
}

static void
source_end_recv(source *src)
{
	if (src->recv != NULL) {
		nni_aio_finish_error(src->recv, NNG_ECLOSED);
		src->recv = NULL;
	}
}

static void
source_close(void *arg)
{
	source *src = arg;
	src->final_closes++;
	source_end_recv(src);
}

static void
source_close_cached(void *arg)
{
	source *src = arg;
	src->wire_closes++;
	// The test harness's assertion counters are not thread safe.
	src->closed_on_entry = nni_pipe_is_closed(src->pipe);
	if (src->resume_on_close != NULL) {
		nni_pipe *next = src->resume_on_close;
		src->resume_on_close = NULL;
		NUTS_PASS(next->p_proto_ops.pipe_start(next->p_proto_data));
		NUTS_TRUE(!nni_pipe_get_status(src->pipe));
		// Simulate the aborted timer running before wire close returns.
		nni_pipe_close(src->pipe);
		NUTS_TRUE(src->final_closes == 0);
	}
	source_end_recv(src);
}

static void
source_fini(void *arg)
{
	source *src = arg;
	nni_mqtt_subinfo_clear(src->pipe->subinfol);
	nni_mtx_fini(&src->lock);
	if (src->pipe->nano_qos_db != NULL) {
		nni_qos_db_fini_id_hash(src->pipe->nano_qos_db);
	}
	nni_sock_rele(src->pipe->p_sock);
}

static uint16_t
source_peer(void *arg)
{
	source   *src  = arg;
	nni_pipe *next = src->pipe->tpipe;

	nni_mqtt_subinfo_move(&next->subinfol, &src->pipe->subinfol);
	next->nano_qos_db      = src->pipe->nano_qos_db;
	src->pipe->nano_qos_db = NULL;
	nni_atomic_set_bool(&src->pipe->cache, false);
	return 0;
}

static int
source_getopt(void *arg, const char *name, void *buf, size_t *sz, nni_opt_type t)
{
	(void) arg;
	(void) name;
	(void) buf;
	(void) sz;
	(void) t;
	return NNG_ENOTSUP;
}

static void
cache_in_fanout(void *arg)
{
	source *src = arg;
	nni_pipe_close(src->pipe);
}

static nng_socket
open_broker(nni_listener *listener)
{
	static nni_sp_pipe_ops ops = {
		.p_init = source_init, .p_fini = source_fini,
		.p_close = source_close, .p_recv = source_recv,
		.p_send = source_send,
		.p_close_cached = source_close_cached,
		.p_getopt = source_getopt, .p_peer = source_peer,
	};
	static nni_sp_tran transport = { .tran_pipe = &ops };
	conf              *cfg = nng_zalloc(sizeof(*cfg));
	nng_socket         sock = { .data = cfg };

	NUTS_ASSERT(cfg != NULL);
	conf_init(cfg);
	cfg->qos_duration = 60;
	cfg->allow_anonymous = true;
	listener->l_tran = &transport;
	nanomq_init_hash_seed();
	NUTS_PASS(nng_nmq_tcp0_open(&sock));
	NUTS_PASS(nng_socket_set_ms(sock, NNG_OPT_RECVTIMEO, 1000));
	NUTS_PASS(nni_sock_find(&listener->l_sock, sock.id));
	return sock;
}

static void
source_create(source *src, nni_listener *listener, const char *id, bool clean)
{
	NUTS_PASS(conn_param_alloc(&src->cp));
	conn_param_set_clientid(src->cp, id);
	src->cp->pro_name.body = nng_strdup("MQTT");
	src->cp->pro_name.len  = 4;
	src->cp->pro_ver       = MQTT_PROTOCOL_VERSION_v311;
	src->cp->clean_start   = clean;
	NUTS_PASS(nni_pipe_create_listener(&src->pipe, listener, src));
	src->pipe->p_listener = NULL;
}

static void
source_start(nni_pipe *pipe)
{
	NUTS_PASS(pipe->p_proto_ops.pipe_start(pipe->p_proto_data));
}

static void
check_connack(nng_socket sock, source *src)
{
	nng_msg *msg;

	NUTS_PASS(nng_recvmsg(sock, &msg, 0));
	NUTS_ASSERT(nng_msg_cmd_type(msg) == CMD_CONNACK);
	NUTS_TRUE(nng_msg_get_conn_param(msg) == src->cp);
	conn_param_free(nng_msg_get_conn_param(msg));
	nng_msg_free(msg);
	NUTS_ASSERT(src->recv != NULL && src->submissions == 1);
}

static void
check_receive(bool cache, bool fanout)
{
	nni_listener listener = { 0 };
	source       src      = { 0 };
	nng_socket   sock     = open_broker(&listener);
	nng_aio     *first, *second;
	nng_ctx      ctx;
	nng_msg     *msg;

	source_create(&src, &listener, "receive-close", !cache);
	source_start(src.pipe);
	check_connack(sock, &src);

	NUTS_PASS(nng_ctx_open(&ctx, sock));
	NUTS_PASS(nng_aio_alloc(&first, fanout ? cache_in_fanout : NULL, &src));
	NUTS_PASS(nng_aio_alloc(&second, NULL, NULL));
	if (!cache || fanout) {
		nng_recv_aio(sock, first);
	}
	if (!cache) {
		// Only DISCONNECT may consume a waiter. A late SUBSCRIBE must
		// neither take the second one nor install a new subscription.
		nng_ctx_recv(ctx, second);
	}

	nni_aio *recv = src.recv;
	src.recv = NULL;
	NUTS_PASS(nng_msg_alloc(&msg, 0));
	NUTS_PASS(nng_msg_append_u16(msg, 1));
	nng_msg_set_cmd_type(msg, fanout ? CMD_PUBLISH : CMD_SUBSCRIBE);
	nng_msg_set_conn_param(msg, src.cp);
	nni_aio_set_msg(recv, msg);
	if (!fanout) {
		hook.pipe   = src.pipe;
		hook.action = nni_pipe_close;
		hook.lock   = nni_sock_proto_data(listener.l_sock);
	}
	nni_aio_finish_sync(recv, 0, nng_msg_len(msg));
	NUTS_ASSERT(hook.lock == NULL);
	NUTS_TRUE(nni_aio_get_msg(recv) == NULL);
	NUTS_TRUE(src.submissions == 1);

	if (!cache || fanout) {
		nng_aio_wait(first);
		msg = nng_aio_get_msg(first);
		NUTS_ASSERT(msg != NULL);
		NUTS_TRUE(nng_msg_cmd_type(msg) ==
		    (fanout ? CMD_PUBLISH : CMD_DISCONNECT_EV));
		conn_param_free(nng_msg_get_conn_param(msg));
		if (!fanout) {
			conn_param_free(nng_msg_get_conn_param(msg));
		}
		nng_msg_free(msg);
	}
	if (cache) {
		NUTS_TRUE(nni_atomic_get_bool(&src.pipe->cache));
		NUTS_TRUE(conn_param_ref(src.cp) == 2);
		nni_atomic_set_bool(&src.pipe->cache, false);
		nni_pipe_close(src.pipe);
	} else {
		NUTS_TRUE(nng_aio_busy(second));
		nng_aio_cancel(second);
		nng_aio_wait(second);
		NUTS_TRUE(nng_aio_result(second) == NNG_ECANCELED);
	}
	nng_aio_free(first);
	nng_aio_free(second);
	NUTS_PASS(nng_ctx_close(ctx));
	nni_pipe_rele(src.pipe);
	nni_reap_drain();
	NUTS_TRUE(conn_param_ref(src.cp) == 1);
	conn_param_free(src.cp);
	nni_sock_rele(listener.l_sock);
	NUTS_CLOSE(sock);
}

static void test_close(void) { check_receive(false, false); }
static void test_cache(void) { check_receive(true, false); }
static void test_fanout(void) { check_receive(true, true); }

static void
fail_send_during_close(nni_pipe *pipe)
{
	source  *src = pipe->p_tran_data;
	nni_aio *send = src->send;

	NUTS_ASSERT(nni_pipe_is_closed(pipe) && !nni_pipe_get_status(pipe));
	src->send = NULL;
	nni_aio_finish_sync(send, NNG_ECLOSED, 0);
	// The close owner has not yet acquired the broker lock. The callback
	// must return without sending the queued PUBLISH on the failed wire.
	NUTS_TRUE(src->send == NULL);
}

static void
test_send_during_close(void)
{
	nni_listener listener = { 0 };
	source       src = { 0 };
	nng_socket   sock = open_broker(&listener);
	nng_ctx      ctx;
	nng_aio     *aio;
	nng_msg     *msg;

	source_create(&src, &listener, "send-close", false);
	source_start(src.pipe);
	uint32_t id = nni_pipe_id(src.pipe);
	NUTS_PASS(nng_ctx_open(&ctx, sock));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_PASS(nng_recvmsg(sock, &msg, 0));
	NUTS_ASSERT(nng_msg_cmd_type(msg) == CMD_CONNACK);
	conn_param_free(nng_msg_get_conn_param(msg));
	nng_aio_set_prov_data(aio, &id);
	nng_aio_set_msg(aio, msg);
	nng_ctx_send(ctx, aio);
	NUTS_ASSERT(src.send != NULL && nni_aio_get_msg(src.send) == msg);

	uint8_t header[] = { CMD_PUBLISH | 2, 0 };
	NUTS_PASS(nng_msg_alloc(&msg, 0));
	NUTS_PASS(nng_msg_header_append(msg, header, sizeof(header)));
	nng_msg_set_cmd_type(msg, CMD_PUBLISH);
	nng_aio_set_prov_data(aio, &id);
	nng_aio_set_msg(aio, msg);
	nng_ctx_send(ctx, aio);
	NUTS_ASSERT(nng_aio_get_msg(aio) == NULL);
	hook.pipe   = src.pipe;
	hook.action = fail_send_during_close;
	hook.lock   = nni_sock_proto_data(listener.l_sock);
	nni_pipe_close(src.pipe);
	NUTS_ASSERT(hook.lock == NULL && nni_pipe_get_status(src.pipe));
	NUTS_ASSERT(src.send != NULL && nni_aio_get_msg(src.send) == msg);
	nni_aio_set_msg(src.send, NULL);
	nng_msg_free(msg);
	nni_aio_finish_sync(src.send, 0, 0);
	src.send = NULL;

	nng_aio_free(aio);
	NUTS_PASS(nng_ctx_close(ctx));
	nni_atomic_set_bool(&src.pipe->cache, false);
	nni_pipe_close(src.pipe);
	nni_pipe_rele(src.pipe);
	nni_reap_drain();
	conn_param_free(src.cp);
	nni_sock_rele(listener.l_sock);
	NUTS_CLOSE(sock);
}

// CONNECT now holds the broker lock. Let the real close take over from
// the simulated exchange so that it also performs the core close epilogue.
static void
finish_close(void *arg)
{
	nni_pipe *p = arg;
	nni_atomic_set_bool(&p->p_closed, false);
	nni_pipe_close(p);
}

static void
test_close_handoff(void)
{
	nni_listener listener = { 0 };
	source       old = { 0 }, next = { 0 };
	nng_socket   sock = open_broker(&listener);
	nni_thr      closer;
	nng_msg     *msg;

	source_create(&old, &listener, "closing", false);
	source_start(old.pipe);
	check_connack(sock, &old);
	source_create(&next, &listener, "closing", false);
	// The first close owns the wire, but CONNECT wins the broker lock.
	// Its duplicate close is a no-op and cannot install the session.
	nni_atomic_set_bool(&old.pipe->p_closed, true);
	NUTS_PASS(nni_thr_init(&closer, finish_close, old.pipe));
	hook.lock = nni_sock_proto_data(listener.l_sock);
	pending_close = &closer;
	source_start(next.pipe);
	NUTS_ASSERT(pending_close == NULL);
	nni_thr_fini(&closer);
	NUTS_TRUE(old.wire_closes == 1 && old.closed_on_entry);
	NUTS_PASS(nng_recvmsg(sock, &msg, 0));
	NUTS_ASSERT(nng_msg_cmd_type(msg) == CMD_CONNACK);
	NUTS_TRUE(*(uint8_t *) nng_msg_body(msg) == 1);
	conn_param_free(nng_msg_get_conn_param(msg));
	nng_msg_free(msg);

	nni_pipe_close(next.pipe);
	nni_atomic_set_bool(&next.pipe->cache, false);
	nni_pipe_close(next.pipe);
	nni_pipe_rele(old.pipe);
	nni_pipe_rele(next.pipe);
	nni_reap_drain();
	conn_param_free(old.cp);
	conn_param_free(next.cp);
	nni_sock_rele(listener.l_sock);
	NUTS_CLOSE(sock);
	NUTS_TRUE(old.final_closes == 1 && next.final_closes == 1);
}

static void
test_resume_during_wire_close(void)
{
	nni_listener listener = { 0 };
	source       old = { 0 }, next = { 0 };
	nng_socket   sock = open_broker(&listener);

	source_create(&old, &listener, "wire-close", false);
	source_start(old.pipe);
	check_connack(sock, &old);
	source_create(&next, &listener, "wire-close", false);
	old.resume_on_close = next.pipe;
	nni_pipe_close(old.pipe);
	NUTS_TRUE(old.wire_closes == 1 && old.closed_on_entry);
	NUTS_TRUE(nni_pipe_is_closed(old.pipe));
	check_connack(sock, &next);

	nni_pipe_close(next.pipe);
	nni_pipe_close(next.pipe);
	NUTS_TRUE(next.wire_closes == 1 && next.closed_on_entry);
	NUTS_TRUE(next.final_closes == 0);
	nni_atomic_set_bool(&next.pipe->cache, false);
	nni_pipe_close(next.pipe);
	nni_pipe_rele(old.pipe);
	nni_pipe_rele(next.pipe);
	nni_reap_drain();
	NUTS_TRUE(old.final_closes == 1);
	NUTS_TRUE(next.final_closes == 1);
	conn_param_free(old.cp);
	conn_param_free(next.cp);
	nni_sock_rele(listener.l_sock);
	NUTS_CLOSE(sock);
}

static void
test_transport_subscriptions(void)
{
	nni_listener listener = { 0 };
	source       src = { 0 };
	nng_socket   sock = open_broker(&listener);
	dbtree      *tree;
	bool         enabled;
	nni_msg     *msg;

	NUTS_TRUE(nng_socket_set_bool(sock,
	              NMQ_OPT_MQTT_BROKER_SUBSCRIPTIONS, true) == NNG_EINVAL);
	dbhash_init_pipe_table();
	dbtree_create(&tree);
	((conf *) sock.data)->db_root = tree;
	NUTS_PASS(nng_socket_get_bool(
	    sock, NMQ_OPT_MQTT_BROKER_SUBSCRIPTIONS, &enabled));
	NUTS_TRUE(!enabled);
	source_create(&src, &listener, "transport-sub", false);
	source_start(src.pipe);
	check_connack(sock, &src);

	// A broker using only db_root relies on the transport to install and
	// remove delivery options before handing each packet to the broker.
	uint8_t body[] = { 0, 1, 0, 3, 'a', '/', 'b', 1 };
	NUTS_PASS(nni_msg_alloc(&msg, 0));
	NUTS_PASS(nni_msg_append(msg, body, sizeof(body)));
	NUTS_TRUE(nni_mqtt_receive_filters(src.pipe, msg, true) == 1);
	subinfo *sn = nni_list_first(src.pipe->subinfol);
	NUTS_ASSERT(sn != NULL);
	NUTS_TRUE(sn->qos == 1 && strcmp(sn->topic, "a/b") == 0);
	NUTS_PASS(nni_msg_chop(msg, 1));
	NUTS_TRUE(nni_mqtt_receive_filters(src.pipe, msg, false) == 1);
	NUTS_TRUE(nni_list_empty(src.pipe->subinfol));
	nni_msg_free(msg);

	nni_aio *recv = src.recv;
	src.recv = NULL;
	nni_aio_finish_sync(recv, NNG_ECLOSED, 0);
	NUTS_TRUE(nni_pipe_get_status(src.pipe));
	NUTS_TRUE(nng_socket_set_bool(sock,
	              NMQ_OPT_MQTT_BROKER_SUBSCRIPTIONS, true) == NNG_EBUSY);
	nni_atomic_set_bool(&src.pipe->cache, false);
	nni_pipe_close(src.pipe);
	nni_pipe_rele(src.pipe);
	nni_reap_drain();
	conn_param_free(src.cp);
	nni_sock_rele(listener.l_sock);
	NUTS_CLOSE(sock);
	dbtree_destory(tree);
	dbhash_destroy_pipe_table();
}

static void
test_timer_handoff(void)
{
	nni_listener listener = { 0 };
	source       old = { 0 }, next = { 0 };
	nng_socket   sock  = open_broker(&listener);
	nni_aio     *timer = NULL;
	nni_aio     *recv;
	dbtree      *tree;
	bool         existed;

	dbhash_init_pipe_table();
	dbtree_create(&tree);
	((conf *) sock.data)->db_root = tree;
	NUTS_PASS(nng_socket_set_bool(
	    sock, NMQ_OPT_MQTT_BROKER_SUBSCRIPTIONS, true));
	source_create(&old, &listener, "receive-close", false);
	capture_timer = &timer;
	source_start(old.pipe);
	NUTS_ASSERT(timer != NULL);
	check_connack(sock, &old);
	NUTS_TRUE(nng_socket_set_bool(sock,
	              NMQ_OPT_MQTT_BROKER_SUBSCRIPTIONS, false) == NNG_EBUSY);
	uint8_t body[] = { 0, 1, 0, 4, 'k', 'e', 'e', 'p', 1 };
	nni_msg *sub;
	NUTS_PASS(nni_msg_alloc(&sub, 0));
	NUTS_PASS(nni_msg_append(sub, body, sizeof(body)));
	NUTS_TRUE(nni_mqtt_receive_filters(old.pipe, sub, true) == 1);
	NUTS_TRUE(nni_list_empty(old.pipe->subinfol));
	nni_msg_free(sub);
	uint32_t id = nni_pipe_id(old.pipe);
	topic_node filter = { .qos = 1, .topic = { .body = "keep", .len = 4 } };
	nmq_subscription_batch batch = { .db = tree, .id = id, .cp = old.cp };
	NUTS_PASS(nmq_subscription_apply(
	    &batch, "keep", &filter, CMD_SUBSCRIBE, 0, &existed));
	NUTS_TRUE(!existed);
	NUTS_TRUE(batch.pipe == old.pipe);
	// A valid UNSUBSCRIBE can still be overtaken before the broker runs.
	nni_msg *unsub;
	NUTS_PASS(nni_msg_alloc(&unsub, 0));
	NUTS_PASS(nng_msg_append_u16(unsub, 1));
	NUTS_PASS(nng_msg_append_u16(unsub, 4));
	NUTS_PASS(nni_msg_append(unsub, "keep", 4));
	NUTS_TRUE(nni_mqtt_receive_filters(old.pipe, unsub, false) == 1);
	nni_msg_free(unsub);
	NUTS_TRUE(!nni_list_empty(old.pipe->subinfol));
	recv     = old.recv;
	old.recv = NULL;
	nni_aio_finish_sync(recv, NNG_ECLOSED, 0);
	NUTS_ASSERT(nni_atomic_get_bool(&old.pipe->cache));

	// Resume the same client after the old timer has fired but before it
	// gets the pipe lock. Closing the timer cannot dispatch a second tick.
	source_create(&next, &listener, "receive-close", false);
	next.cp->pro_ver = MQTT_PROTOCOL_VERSION_v5;
	next.cp->session_expiry_interval = 0;
	hook.pipe   = next.pipe;
	hook.action = source_start;
	hook.lock   = old.pipe->p_proto_data;
	nni_aio_finish_sync(timer, 0, 0);
	NUTS_ASSERT(hook.lock == NULL);
	NUTS_TRUE(!nni_atomic_get_bool(&old.pipe->cache));
	NUTS_TRUE(nni_pipe_is_closed(old.pipe));
	NUTS_TRUE(!nni_aio_busy(timer));
	check_connack(sock, &next);

	// An old worker can finish after resumption. It may neither install a
	// late filter nor remove the subscription inherited by this session.
	NUTS_TRUE(dbhash_subscribe(tree, id, old.cp, "late", 1, &existed) ==
	    NNG_ECLOSED);
	NUTS_TRUE(dbhash_unsubscribe(tree, id, old.cp, "keep") == NNG_ECLOSED);
	// The old packet still pins its transport across the handoff.
	filter.qos = 0;
	NUTS_TRUE(nmq_subscription_apply(&batch, "keep", &filter,
	              CMD_SUBSCRIBE, 7, &existed) == NNG_ECLOSED);
	NUTS_TRUE(nmq_subscription_apply(&batch, "keep", &filter,
	              CMD_UNSUBSCRIBE, 0, NULL) == NNG_ECLOSED);
	nmq_subscription_finish(&batch);
	NUTS_NULL(batch.pipe);
	NUTS_TRUE(nmq_apply_subscription(tree, id, old.cp, "keep", &filter,
	    CMD_UNSUBSCRIBE, 0, NULL) == NNG_ECLOSED);
	NUTS_TRUE(dbhash_check_topic(id, "keep"));
	NUTS_TRUE(!dbhash_check_topic(id, "late"));
	struct subinfo *sn = nni_list_first(next.pipe->subinfol);
	NUTS_ASSERT(sn != NULL && sn->qos == 1);
	filter.qos = 2;
	filter.no_local = 1;
	NUTS_PASS(nmq_apply_subscription(tree, id, next.cp, "keep", &filter,
	    CMD_SUBSCRIBE, 42, &existed));
	NUTS_TRUE(existed);
	NUTS_TRUE(sn->qos == 2 && sn->no_local && sn->subid == 42);
	topic_queue *topics = dbhash_copy_topic_queue(id);
	NUTS_ASSERT(topics != NULL && topics->qos == 2);
	topic_queue_release(topics);

	nni_pipe_close(old.pipe);
	nni_pipe_close(next.pipe);
	NUTS_TRUE(!dbhash_check_id(id));
	NUTS_NULL(dbtree_find_clients(tree, "keep"));
	// The resumed connection owns its own terminal disconnect event.
	nng_msg *event;
	NUTS_PASS(nng_recvmsg(sock, &event, 0));
	NUTS_ASSERT(nng_msg_cmd_type(event) == CMD_DISCONNECT_EV);
	NUTS_TRUE(nng_msg_get_conn_param(event) == next.cp);
	conn_param_free(next.cp);
	conn_param_free(next.cp);
	nng_msg_free(event);
	nni_pipe_rele(old.pipe);
	nni_pipe_rele(next.pipe);
	nni_reap_drain();
	conn_param_free(old.cp);
	conn_param_free(next.cp);
	nni_sock_rele(listener.l_sock);
	NUTS_CLOSE(sock);
	dbtree_destory(tree);
	dbhash_destroy_pipe_table();
}

typedef struct {
	dbtree   *tree;
	source   *subs;
	unsigned  hits[3];
} shared_reader;

static void
dispatch_shared(void *arg)
{
	shared_reader *r = arg;
	for (unsigned j = 0; j < 600; j++) {
		uint32_t *ids = dbtree_find_shared_clients(r->tree, "work");
		if (cvector_size(ids) == 1) {
			for (unsigned k = 0; k < 3; k++) {
				if (ids[0] == nni_pipe_id(r->subs[k].pipe)) {
					r->hits[k]++;
				}
			}
		}
		cvector_free(ids);
	}
}

static void
test_shared_session(void)
{
	nni_listener listener = { 0 };
	nng_socket   sock     = open_broker(&listener);
	source       subs[3] = { 0 };
	const char  *names[] = { "share-a", "share-b", "share-c" };
	dbtree      *tree;

	dbtree_create(&tree);
	for (unsigned i = 0; i < 3; i++) {
		source_create(&subs[i], &listener, names[i], true);
		subs[i].cp->pro_ver = MQTT_PROTOCOL_VERSION_v5;
		subs[i].cp->session_expiry_interval = 60;
		source_start(subs[i].pipe);
		check_connack(sock, &subs[i]);
		NUTS_TRUE(!nni_pipe_get_status(subs[i].pipe));
		dbtree_insert_client(
		    tree, "$share/g/work", nni_pipe_id(subs[i].pipe));
	}

	// Prefer live members, preserving round robin across any offline gaps.
	// When the entire group is offline, retain one target for QoS storage.
	const unsigned expected[3][3] = {
		{ 0, 1200, 1200 }, { 0, 0, 2400 }, { 800, 800, 800 }
	};
	for (unsigned i = 0; i < 3; i++) {
		source  *src  = &subs[i];
		nni_aio *recv = src->recv;
		src->recv     = NULL;
		nni_aio_finish_sync(recv, NNG_ECLOSED, 0);
		NUTS_ASSERT(nni_pipe_get_status(src->pipe));
		// The offline notification owns one reference. The cached
		// session remains available for shared dispatch and resumption.
		nng_msg *event;
		NUTS_PASS(nng_recvmsg(sock, &event, 0));
		NUTS_ASSERT(nng_msg_cmd_type(event) == CMD_CACHED_DISCONNECT);
		NUTS_TRUE(nng_msg_get_conn_param(event) == src->cp);
		conn_param_free(nng_msg_get_conn_param(event));
		nng_msg_free(event);
		NUTS_TRUE(conn_param_ref(src->cp) == 2);
		// Independent publishers can finish in any order. Each lookup
		// still consumes exactly one turn of this filter's cursor.
		shared_reader readers[4] = { 0 };
		nng_thread *threads[4];
		unsigned hits[3] = { 0 };
		for (unsigned j = 0; j < 4; j++) {
			readers[j].tree = tree;
			readers[j].subs = subs;
			NUTS_PASS(nng_thread_create(
			    &threads[j], dispatch_shared, &readers[j]));
		}
		for (unsigned j = 0; j < 4; j++) {
			nng_thread_destroy(threads[j]);
			for (unsigned k = 0; k < 3; k++) {
				hits[k] += readers[j].hits[k];
			}
		}
		for (unsigned k = 0; k < 3; k++) {
			NUTS_TRUE(hits[k] == expected[i][k]);
		}
	}

	dbtree_destory(tree);
	for (unsigned i = 0; i < 3; i++) {
		nni_atomic_set_bool(&subs[i].pipe->cache, false);
		nni_pipe_close(subs[i].pipe);
		nni_pipe_rele(subs[i].pipe);
	}
	nni_reap_drain();
	for (unsigned i = 0; i < 3; i++) {
		conn_param_free(subs[i].cp);
	}
	nni_sock_rele(listener.l_sock);
	NUTS_CLOSE(sock);
}

NUTS_TESTS = {
	{ "db_root preserves transport subscription handling", test_transport_subscriptions },
	{ "close before SUBSCRIBE delivery", test_close },
	{ "cache before queuing SUBSCRIBE", test_cache },
	{ "cache during direct PUBLISH fanout", test_fanout },
	{ "CONNECT overtakes a close in progress", test_close_handoff },
	{ "failed send yields queued QoS to the close owner", test_send_during_close },
	{ "resume before cached transport close returns", test_resume_during_wire_close },
	{ "old timer completes during session handoff", test_timer_handoff },
	{ "shared dispatch prefers online sessions", test_shared_session },
	{ NULL, NULL },
};
