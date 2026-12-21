//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include <stdio.h>
#include <string.h>

#include <nng/mqtt/mqtt_client.h>
#include <nng/nng.h>
#include <nng/supplemental/nanolib/conf.h>
#include <nng/supplemental/util/platform.h>

#include "core/nng_impl.h"
#if defined(NNG_SUPP_SQLITE)
#include "supplemental/mqtt/mqtt_qos_db.h"
#endif

#include <nuts.h>

#define MQTT_V311_NOT_AUTHORIZED 0x05

extern bool nni_mqtt_client_test_cancel_unack(nng_socket);
extern bool nni_mqtt_client_test_subscribe_when_pipe_busy(nng_socket);
extern bool nni_mqtt_client_test_queue_empty(nng_mqtt_client *);
extern bool nni_mqtt_client_test_untrack_transport_ack(nng_socket);
extern bool nni_mqtt_client_test_evicts_tracked_send(nng_socket);
#if defined(NNG_SUPP_SQLITE)
extern bool nni_mqtt_client_test_pipe_close_caches_once(nng_socket);
#endif
extern void nni_mqtt_client_test_set_cancel_hook(nni_cb, void *);
extern void nni_mqtt_client_test_set_pipe_ready_hook(nni_cb, void *);

typedef struct {
	nng_stream_listener *listener;
	nng_socket           socket;
	nng_dialer           dialer;
	nng_aio             *accept_aio;
	nng_aio             *send_aio;
	nng_stream          *stream;
	uint8_t              connack[4];
} connack_server;

static void
connack_server_accept_cb(void *arg)
{
	connack_server *server = arg;
	nng_iov         iov;

	if (nng_aio_result(server->accept_aio) != 0) {
		return;
	}
	server->stream = nng_aio_get_output(server->accept_aio, 0);
	iov.iov_buf    = server->connack;
	iov.iov_len    = sizeof(server->connack);
	if (nng_aio_set_iov(server->send_aio, 1, &iov) != 0) {
		return;
	}
	nng_stream_send(server->stream, server->send_aio);
}

static void
connack_server_open(connack_server *server)
{
	nng_msg *connmsg;
	char     url[64];
	int      port;

	NUTS_PASS(nng_aio_alloc(
	    &server->accept_aio, connack_server_accept_cb, server));
	NUTS_PASS(nng_aio_alloc(&server->send_aio, NULL, NULL));
	NUTS_PASS(nng_stream_listener_alloc(
	    &server->listener, "tcp://127.0.0.1"));
	NUTS_PASS(nng_stream_listener_listen(server->listener));
	NUTS_PASS(nng_stream_listener_get_int(
	    server->listener, NNG_OPT_TCP_BOUND_PORT, &port));
	snprintf(url, sizeof(url), "mqtt-tcp://127.0.0.1:%d", port);

	NUTS_PASS(nng_mqtt_client_open(&server->socket));
	NUTS_PASS(nng_dialer_create(&server->dialer, server->socket, url));
	NUTS_PASS(nng_mqtt_msg_alloc(&connmsg, 0));
	nng_mqtt_msg_set_packet_type(connmsg, NNG_MQTT_CONNECT);
	nng_mqtt_msg_set_connect_proto_version(
	    connmsg, MQTT_PROTOCOL_VERSION_v311);
	nng_mqtt_msg_set_connect_clean_session(connmsg, true);
	NUTS_PASS(nng_dialer_set_ptr(
	    server->dialer, NNG_OPT_MQTT_CONNMSG, connmsg));

	nng_stream_listener_accept(server->listener, server->accept_aio);
}

static void
connack_server_close(connack_server *server)
{
	nng_aio_wait(server->accept_aio);
	NUTS_PASS(nng_aio_result(server->accept_aio));
	nng_aio_wait(server->send_aio);
	NUTS_PASS(nng_aio_result(server->send_aio));
	NUTS_PASS(nng_dialer_close(server->dialer));
	NUTS_PASS(nng_close(server->socket));
	nng_stream_listener_close(server->listener);
	if (server->stream != NULL) {
		nng_stream_close(server->stream);
		nng_stream_free(server->stream);
	}
	nng_stream_listener_free(server->listener);
	nng_aio_free(server->send_aio);
	nng_aio_free(server->accept_aio);
}

void
test_rejected_connack_fails_negotiation(void)
{
	connack_server server = {
		.connack = { 0x20, 0x02, 0x00, MQTT_V311_NOT_AUTHORIZED },
	};
	int reason;

	connack_server_open(&server);
	NUTS_FAIL(nng_dialer_start(server.dialer, 0), NNG_ECONNREFUSED);
	NUTS_PASS(nng_dialer_get_int(
	    server.dialer, NNG_OPT_MQTT_CONNECT_REASON, &reason));
	NUTS_TRUE(reason == MQTT_V311_NOT_AUTHORIZED);
	connack_server_close(&server);
}

static nng_msg *
publish_msg(uint8_t qos, uint8_t payload)
{
	nng_msg *msg;
	NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_PUBLISH);
	nng_mqtt_msg_set_publish_qos(msg, qos);
	NUTS_PASS(nng_mqtt_msg_set_publish_topic(msg, "out/test"));
	NUTS_PASS(nng_mqtt_msg_set_publish_payload(msg, &payload, 1));
	return msg;
}

static void
test_qos0_send_rejects_invalid_arguments(void)
{
	nng_socket sock;
	nng_msg   *msg = publish_msg(0, 1);

#ifdef NNG_HAVE_PAIR1
	NUTS_OPEN(sock);
	NUTS_FAIL(nng_mqtt_client_send_qos0(sock, msg), NNG_ENOTSUP);
	NUTS_CLOSE(sock);
#endif
	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_FAIL(
	    nng_mqtt_client_send_qos0_timeout(sock, msg, NNG_DURATION_DEFAULT),
	    NNG_EINVAL);
	NUTS_FAIL(
	    nng_mqtt_client_send_qos0_timeout(sock, msg, (nng_duration) -3),
	    NNG_EINVAL);
	nng_mqtt_msg_set_publish_qos(msg, 1);
	NUTS_FAIL(nng_mqtt_client_send_qos0(sock, msg), NNG_EINVAL);
	nng_mqtt_msg_free_publish_buf(msg);
	nng_msg_free(msg);

	NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_PINGREQ);
	NUTS_FAIL(nng_mqtt_client_send_qos0(sock, msg), NNG_EINVAL);
	nng_msg_free(msg);
	NUTS_CLOSE(sock);
}

typedef struct {
	nng_socket      sock;
	nng_msg        *msg;
	nng_atomic_int *state;
	nng_duration    timeout;
	bool            use_timeout;
	int             rv;
} waiting_sender;

static void
send_while_disconnected(void *arg)
{
	waiting_sender *s = arg;
	nng_atomic_set(s->state, 1);
	s->rv = s->use_timeout
	    ? nng_mqtt_client_send_qos0_timeout(s->sock, s->msg, s->timeout)
	    : nng_mqtt_client_send_qos0(s->sock, s->msg);
	nng_atomic_set(s->state, 2);
}

static void
wait_for_sender(waiting_sender *s)
{
	uint64_t deadline = nuts_clock() + 5000;
	while (nng_atomic_get(s->state) == 0 && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
}

static void
test_qos0_send_wakes_on_close(void)
{
	nng_socket     sock;
	waiting_sender senders[2];
	nng_thread    *threads[2];

	NUTS_PASS(nng_mqtt_client_open(&sock));
	for (unsigned i = 0; i < 2; i++) {
		senders[i] = (waiting_sender) {
			.sock = sock,
			.msg  = publish_msg(0, (uint8_t) i),
		};
		NUTS_PASS(nng_atomic_alloc(&senders[i].state));
		nng_atomic_set(senders[i].state, 0);
		NUTS_PASS(nng_thread_create(
		    &threads[i], send_while_disconnected, &senders[i]));
	}
	wait_for_sender(&senders[0]);
	wait_for_sender(&senders[1]);
	NUTS_SLEEP(20);
	NUTS_TRUE(nng_atomic_get(senders[0].state) == 1);
	NUTS_TRUE(nng_atomic_get(senders[1].state) == 1);
	NUTS_CLOSE(sock);

	for (unsigned i = 0; i < 2; i++) {
		waiting_sender *s = &senders[i];
		nng_thread_destroy(threads[i]);
		NUTS_FAIL(s->rv, NNG_ECLOSED);
		if (s->rv != 0) {
			uint32_t len;
			uint8_t *payload =
			    nng_mqtt_msg_get_publish_payload(s->msg, &len);
			NUTS_TRUE(len == 1 && payload != NULL && payload[0] == i);
			nng_msg_free(s->msg);
		}
		nng_atomic_free(s->state);
	}
}

static void
read_exact(nng_stream *stream, nng_aio *aio, uint8_t *buf, size_t len)
{
	while (len != 0) {
		nng_iov iov = { .iov_buf = buf, .iov_len = len };
		NUTS_PASS(nng_aio_set_iov(aio, 1, &iov));
		nng_stream_recv(stream, aio);
		nng_aio_wait(aio);
		NUTS_ASSERT(nng_aio_result(aio) == 0 && nng_aio_count(aio) > 0);
		buf += nng_aio_count(aio);
		len -= nng_aio_count(aio);
	}
}

static void
read_connect(connack_server *server, nng_aio *wire)
{
	uint8_t buf[128];
	read_exact(server->stream, wire, buf, 2);
	NUTS_ASSERT(buf[0] == 0x10 && buf[1] < sizeof(buf));
	read_exact(server->stream, wire, buf, buf[1]);
}

static void
test_qos0_sends_in_order_after_connect(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	waiting_sender sender = { 0 };
	nng_thread    *thread;
	nng_aio       *aio;
	uint8_t        buf[128];
	uint8_t publish[] = {
		0x30, 11, 0, 8, 'o', 'u', 't', '/', 't', 'e', 's', 't', 0,
	};

	connack_server_open(&server);
	sender.sock = server.socket;
	sender.msg  = publish_msg(0, 0);
	NUTS_PASS(nng_atomic_alloc(&sender.state));
	nng_atomic_set(sender.state, 0);
	NUTS_PASS(nng_thread_create(&thread, send_while_disconnected, &sender));
	wait_for_sender(&sender);
	NUTS_TRUE(nng_atomic_get(sender.state) == 1);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_thread_destroy(thread);
	NUTS_PASS(sender.rv);
	nng_atomic_free(sender.state);
	for (uint8_t i = 1; i < 3; i++) {
		NUTS_PASS(nng_mqtt_client_send_qos0(
		    server.socket, publish_msg(0, i)));
	}

	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 2000);
	read_connect(&server, aio);
	for (uint8_t i = 0; i < 3; i++) {
		publish[sizeof(publish) - 1] = i;
		read_exact(server.stream, aio, buf, sizeof(publish));
		NUTS_TRUE(memcmp(buf, publish, sizeof(publish)) == 0);
	}
	nng_aio_free(aio);
	connack_server_close(&server);
}

static void
test_qos0_send_timeout_succeeds_after_connect(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	waiting_sender sender = { 0 };
	nng_thread    *thread;
	nng_aio       *aio;
	uint8_t        buf[128];
	uint8_t        publish[] = {
		0x30, 11, 0, 8, 'o', 'u', 't', '/', 't', 'e', 's', 't', 3,
	};

	connack_server_open(&server);
	sender.sock        = server.socket;
	sender.msg         = publish_msg(0, 3);
	sender.use_timeout = true;
	sender.timeout     = 2000;
	NUTS_PASS(nng_atomic_alloc(&sender.state));
	nng_atomic_set(sender.state, 0);
	NUTS_PASS(nng_thread_create(&thread, send_while_disconnected, &sender));
	wait_for_sender(&sender);
	NUTS_SLEEP(20);
	NUTS_TRUE(nng_atomic_get(sender.state) == 1);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_thread_destroy(thread);
	NUTS_PASS(sender.rv);
	nng_atomic_free(sender.state);

	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 2000);
	read_connect(&server, aio);
	read_exact(server.stream, aio, buf, sizeof(publish));
	NUTS_TRUE(memcmp(buf, publish, sizeof(publish)) == 0);

	nng_aio_free(aio);
	connack_server_close(&server);
}

static void
wake_on_disconnect(nng_pipe pipe, nng_pipe_ev ev, void *arg)
{
	(void) pipe;
	(void) ev;
	nng_aio_cancel(arg);
}

static void
test_qos1_timeout_preserves_queued_send(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	nng_aio *unacked, *queued, *wire;
	uint8_t publish[15]; // Header, "out/test", packet ID and one payload byte.
	uint8_t ack[] = { 0x40, 2, 0, 0 };
	int rv;

	connack_server_open(&server);
	NUTS_PASS(nng_aio_alloc(&unacked, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&queued, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	NUTS_PASS(nng_dialer_set_ms(server.dialer, NNG_OPT_RECONNMINT, 20));
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	read_connect(&server, wire);

	nng_aio_set_timeout(unacked, 1500);
	nng_aio_set_msg(unacked, publish_msg(1, 'A'));
	nng_send_aio(server.socket, unacked);
	read_exact(server.stream, wire, publish, sizeof(publish));
	NUTS_ASSERT(publish[0] == 0x32 && publish[14] == 'A');
	NUTS_PASS(nng_pipe_notify(server.socket, NNG_PIPE_EV_REM_POST,
	    wake_on_disconnect, wire));
	nng_sleep_aio(3000, wire);
	nng_stream_close(server.stream);
	nng_aio_wait(wire);
	NUTS_ASSERT(nng_aio_result(wire) == NNG_ECANCELED);
	NUTS_PASS(nng_pipe_notify(server.socket, NNG_PIPE_EV_REM_POST, NULL, NULL));
	nng_stream_free(server.stream);
	server.stream = NULL;
	NUTS_ASSERT(nng_aio_busy(unacked));

	// No second CONNACK until A has timed out while B shares its context.
	// Keep B's deadline beyond A's remaining timeout so this case verifies
	// that A's cancellation does not disturb B's own queued send.
	nng_aio_set_timeout(queued, 5000);
	nng_aio_set_msg(queued, publish_msg(1, 'B'));
	nng_send_aio(server.socket, queued);
	uint64_t deadline = nuts_clock() + 3000;
	while (nng_aio_busy(unacked) && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_ASSERT(!nng_aio_busy(unacked));
	NUTS_TRUE(nng_aio_result(unacked) == NNG_ETIMEDOUT);
	NUTS_ASSERT(nng_aio_busy(queued));

	nng_aio_set_timeout(server.accept_aio, 3000);
	nng_stream_listener_accept(server.listener, server.accept_aio);
	nng_aio_wait(server.accept_aio);
	NUTS_ASSERT(nng_aio_result(server.accept_aio) == 0 && server.stream != NULL);
	read_connect(&server, wire);
	NUTS_CASE("queued B is published after reconnect without another send");
	rv = nuts_stream_wait(nuts_stream_recv_start(
	    server.stream, publish, sizeof(publish)));
	NUTS_PASS(rv);
	if (rv != 0) {
		goto done;
	}
	NUTS_ASSERT(publish[0] == 0x32 && publish[14] == 'B');
	ack[2] = publish[12];
	ack[3] = publish[13];
	NUTS_PASS(nuts_stream_wait(
	    nuts_stream_send_start(server.stream, ack, sizeof(ack))));
	nng_aio_wait(queued);
	NUTS_PASS(nng_aio_result(queued));

done:
	connack_server_close(&server);
	if (nng_aio_get_msg(unacked) != NULL) {
		nng_msg_free(nng_aio_get_msg(unacked));
	}
	if (nng_aio_get_msg(queued) != NULL) {
		nng_msg_free(nng_aio_get_msg(queued));
	}
	nng_aio_free(unacked);
	nng_aio_free(queued);
	nng_aio_free(wire);
}

static void
test_qos_offline_send_times_out(void)
{
	nng_socket sock;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	for (uint8_t qos = 1; qos <= 2; qos++) {
		nng_aio *aio;

		NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
		nng_aio_set_timeout(aio, 50);
		nng_aio_set_msg(aio, publish_msg(qos, 'A'));
		nng_send_aio(sock, aio);
		nng_aio_wait(aio);
		NUTS_FAIL(nng_aio_result(aio), NNG_ETIMEDOUT);
		NUTS_ASSERT(nng_aio_get_msg(aio) != NULL);
		nng_msg_free(nng_aio_get_msg(aio));
		nng_aio_set_msg(aio, NULL);
		nng_aio_free(aio);
	}
	NUTS_CLOSE(sock);
}

static void
test_sleep_then_timeout_preserves_timeout(void)
{
	nng_socket sock;
	nng_aio   *aio;
	nng_msg   *msg;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));

	/* Reusing an AIO after a sleep must not turn the next timeout into a
	 * successful expiration. */
	nng_sleep_aio(0, aio);
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));

	nng_aio_set_timeout(aio, 50);
	nng_aio_set_msg(aio, publish_msg(1, 'S'));
	nng_send_aio(sock, aio);
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ETIMEDOUT);
	msg = nng_aio_get_msg(aio);
	NUTS_ASSERT(msg != NULL);
	nng_aio_set_msg(aio, NULL);
	nng_msg_free(msg);
	nng_aio_free(aio);
	NUTS_CLOSE(sock);
}

static void
test_qos2_handshake_completes_on_pubcomp(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	nng_aio       *aio;
	nng_aio       *wire;
	uint8_t        publish[15];
	uint8_t        pubrec[]  = { 0x50, 2, 0, 0 };
	uint8_t        pubrel[4] = { 0x62, 2, 0, 0 };
	uint8_t        pubcomp[] = { 0x70, 2, 0, 0 };

	connack_server_open(&server);
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 3000);
	nng_aio_set_msg(aio, publish_msg(2, 'Q'));

	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	read_connect(&server, wire);

	nng_send_aio(server.socket, aio);
	read_exact(server.stream, wire, publish, sizeof(publish));
	NUTS_ASSERT(publish[0] == 0x34 && publish[14] == 'Q');
	pubrec[2]  = publish[12];
	pubrec[3]  = publish[13];
	pubcomp[2] = publish[12];
	pubcomp[3] = publish[13];

	NUTS_PASS(nuts_stream_wait(
	    nuts_stream_send_start(server.stream, pubrec, sizeof(pubrec))));
	read_exact(server.stream, wire, pubrel, sizeof(pubrel));
	NUTS_TRUE(pubrel[0] == 0x62 && pubrel[1] == 2 &&
	    pubrel[2] == publish[12] && pubrel[3] == publish[13]);
	NUTS_PASS(nuts_stream_wait(
	    nuts_stream_send_start(server.stream, pubcomp, sizeof(pubcomp))));
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));

	nng_aio_free(wire);
	nng_aio_free(aio);
	connack_server_close(&server);
}

static void
test_close_fails_all_unacked_sends(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	nng_aio       *aio[3];
	nng_aio       *wire;
	uint8_t        publish[15];

	connack_server_open(&server);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	read_connect(&server, wire);

	for (uint8_t i = 0; i < 3; i++) {
		NUTS_PASS(nng_aio_alloc(&aio[i], NULL, NULL));
		nng_aio_set_timeout(aio[i], 3000);
		nng_aio_set_msg(aio[i], publish_msg(1, (uint8_t) ('A' + i)));
		nng_send_aio(server.socket, aio[i]);
		read_exact(server.stream, wire, publish, sizeof(publish));
		NUTS_TRUE(publish[14] == (uint8_t) ('A' + i));
	}

	NUTS_CLOSE(server.socket);
	for (uint8_t i = 0; i < 3; i++) {
		nng_aio_wait(aio[i]);
		NUTS_FAIL(nng_aio_result(aio[i]), NNG_ECLOSED);
		nng_msg *msg = nng_aio_get_msg(aio[i]);
		NUTS_ASSERT(msg != NULL);
		uint32_t payload_len = 0;
		uint8_t *payload =
		    nng_mqtt_msg_get_publish_payload(msg, &payload_len);
		NUTS_ASSERT(payload != NULL);
		NUTS_TRUE(
		    payload_len == 1 && payload[0] == (uint8_t) ('A' + i));
		nng_aio_set_msg(aio[i], NULL);
		nng_msg_free(msg);
		nng_aio_free(aio[i]);
	}

	(void) nng_dialer_close(server.dialer);
	nng_aio_wait(server.send_aio);
	NUTS_PASS(nng_aio_result(server.send_aio));
	nng_stream_listener_close(server.listener);
	if (server.stream != NULL) {
		nng_stream_close(server.stream);
		nng_stream_free(server.stream);
	}
	nng_stream_listener_free(server.listener);
	nng_aio_free(server.send_aio);
	nng_aio_free(server.accept_aio);
	nng_aio_free(wire);
}

static void
test_offline_send_shared_context_rejects_second(void)
{
	nng_socket sock;
	nng_aio   *first;
	nng_aio   *second;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_aio_alloc(&first, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&second, NULL, NULL));
	nng_aio_set_timeout(first, 5000);
	nng_aio_set_msg(first, publish_msg(1, 'A'));
	nng_aio_set_timeout(second, 100);
	nng_aio_set_msg(second, publish_msg(1, 'B'));

	nng_send_aio(sock, first);
	NUTS_TRUE(nng_aio_busy(first));
	nng_send_aio(sock, second);
	nng_aio_wait(second);
	NUTS_FAIL(nng_aio_result(second), NNG_EBUSY);
	NUTS_ASSERT(nng_aio_get_msg(second) != NULL);
	nng_msg_free(nng_aio_get_msg(second));
	nng_aio_set_msg(second, NULL);
	NUTS_TRUE(nng_aio_busy(first));

	NUTS_CLOSE(sock);
	nng_aio_wait(first);
	NUTS_FAIL(nng_aio_result(first), NNG_ECLOSED);
	NUTS_ASSERT(nng_aio_get_msg(first) != NULL);
	nng_msg_free(nng_aio_get_msg(first));
	nng_aio_set_msg(first, NULL);
	nng_aio_free(first);
	nng_aio_free(second);
}

static void
test_offline_send_separate_contexts_timeout(void)
{
	nng_socket sock;
	nng_ctx    ctx[2];
	nng_aio   *aio[2];

	NUTS_PASS(nng_mqtt_client_open(&sock));
	for (size_t i = 0; i < 2; i++) {
		NUTS_PASS(nng_ctx_open(&ctx[i], sock));
		NUTS_PASS(nng_aio_alloc(&aio[i], NULL, NULL));
		nng_aio_set_timeout(aio[i], 50);
		nng_aio_set_msg(aio[i], publish_msg(1, (uint8_t) i));
		nng_ctx_send(ctx[i], aio[i]);
	}
	for (size_t i = 0; i < 2; i++) {
		nng_aio_wait(aio[i]);
		NUTS_FAIL(nng_aio_result(aio[i]), NNG_ETIMEDOUT);
		NUTS_ASSERT(nng_aio_get_msg(aio[i]) != NULL);
		nng_msg_free(nng_aio_get_msg(aio[i]));
		nng_aio_set_msg(aio[i], NULL);
		nng_aio_free(aio[i]);
		nng_ctx_close(ctx[i]);
	}
	NUTS_CLOSE(sock);
}

static void
test_close_socket_with_offline_ctx_send(void)
{
	nng_socket sock;
	nng_ctx    ctx;
	nng_aio   *aio;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_ctx_open(&ctx, sock));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, NNG_DURATION_INFINITE);
	nng_aio_set_msg(aio, publish_msg(1, 'C'));

	nng_ctx_send(ctx, aio);
	NUTS_TRUE(nng_aio_busy(aio));

	NUTS_PASS(nng_close(sock));
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ECLOSED);
	NUTS_ASSERT(nng_aio_get_msg(aio) != NULL);
	nng_msg_free(nng_aio_get_msg(aio));
	nng_aio_set_msg(aio, NULL);
	nng_aio_free(aio);
}

static void
test_offline_send_timeout_not_sent_after_connect(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	nng_aio       *stale;
	nng_aio       *wire;
	uint8_t        buf[2];
	nng_iov        iov = { .iov_buf = buf, .iov_len = sizeof(buf) };

	connack_server_open(&server);
	NUTS_PASS(nng_aio_alloc(&stale, NULL, NULL));
	nng_aio_set_timeout(stale, 50);
	nng_aio_set_msg(stale, publish_msg(1, 'S'));
	nng_send_aio(server.socket, stale);
	nng_aio_wait(stale);
	NUTS_FAIL(nng_aio_result(stale), NNG_ETIMEDOUT);
	NUTS_ASSERT(nng_aio_get_msg(stale) != NULL);

	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 2000);
	read_connect(&server, wire);

	/* Reconnect must not replay the timed-out offline PUBLISH. */
	nng_aio_set_timeout(wire, 100);
	NUTS_PASS(nng_aio_set_iov(wire, 1, &iov));
	nng_stream_recv(server.stream, wire);
	nng_aio_wait(wire);
	NUTS_FAIL(nng_aio_result(wire), NNG_ETIMEDOUT);

	nng_aio_free(wire);
	nng_msg_free(nng_aio_get_msg(stale));
	nng_aio_set_msg(stale, NULL);
	nng_aio_free(stale);
	connack_server_close(&server);
}

static void
test_cached_send_context_close_is_safe(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	nng_ctx        ctx;
	nng_aio       *aio;
	nng_aio       *wire;
	uint8_t        publish[15]; // Header, "out/test", packet ID and 'C'.

	connack_server_open(&server);
	NUTS_PASS(nng_ctx_open(&ctx, server.socket));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 2000);
	nng_aio_set_msg(aio, publish_msg(1, 'C'));
	nng_ctx_send(ctx, aio);
	NUTS_TRUE(nng_aio_busy(aio));

	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	read_connect(&server, wire);
	read_exact(server.stream, wire, publish, sizeof(publish));
	NUTS_ASSERT(publish[0] == 0x32 && publish[14] == 'C');

	/* The cached AIO is now awaiting PUBACK; closing its ctx must not leave
	 * the timeout callback holding a freed context pointer. */
	NUTS_PASS(nng_ctx_close(ctx));
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ETIMEDOUT);
	NUTS_ASSERT(nng_aio_get_msg(aio) != NULL);

	nng_aio_free(wire);
	nng_msg_free(nng_aio_get_msg(aio));
	nng_aio_set_msg(aio, NULL);
	nng_aio_free(aio);
	connack_server_close(&server);
}

static void
test_qos0_send_timeout_while_disconnected(void)
{
	nng_socket sock;
	nng_msg   *msg;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	msg = publish_msg(0, 1);
	NUTS_FAIL(nng_mqtt_client_send_qos0_timeout(sock, msg, 50),
	    NNG_ETIMEDOUT);
	nng_mqtt_msg_free_publish_buf(msg);
	nng_msg_free(msg);

	msg = publish_msg(0, 2);
	NUTS_FAIL(nng_mqtt_client_send_qos0_timeout(sock, msg, 0),
	    NNG_ETIMEDOUT);
	nng_mqtt_msg_free_publish_buf(msg);
	nng_msg_free(msg);
	NUTS_CLOSE(sock);
}

static void
test_cancel_unack_removes_queued_send(void)
{
	nng_socket sock;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_TRUE(nni_mqtt_client_test_cancel_unack(sock));
	NUTS_CLOSE(sock);
}

static void
test_busy_pipe_queues_subscribe(void)
{
	nng_socket sock;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_TRUE(nni_mqtt_client_test_subscribe_when_pipe_busy(sock));
	NUTS_CLOSE(sock);
}

static void
test_transport_ack_without_proto_data(void)
{
	nng_socket sock;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_TRUE(nni_mqtt_client_test_untrack_transport_ack(sock));
	NUTS_CLOSE(sock);
}

static void
test_full_pipe_queue_evicts_tracked_send(void)
{
	nng_socket sock;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_TRUE(nni_mqtt_client_test_evicts_tracked_send(sock));
	NUTS_CLOSE(sock);
}

static void
test_lmq_remove_preserves_order(void)
{
	nni_lmq  q;
	nng_msg *a;
	nng_msg *b;
	nng_msg *c;
	nng_msg *out;

	NUTS_PASS(nng_msg_alloc(&a, 0));
	NUTS_PASS(nng_msg_alloc(&b, 0));
	NUTS_PASS(nng_msg_alloc(&c, 0));

	nni_lmq_init(&q, 4);
	NUTS_PASS(nni_lmq_put(&q, a));
	nni_msg_clone(b);
	NUTS_PASS(nni_lmq_put(&q, b));
	NUTS_PASS(nni_lmq_put(&q, c));
	nni_msg_clone(b);
	NUTS_PASS(nni_lmq_put(&q, b));

	NUTS_TRUE(nni_lmq_remove(&q, b) == 2);
	NUTS_TRUE(nni_lmq_len(&q) == 2);
	NUTS_PASS(nni_lmq_get(&q, &out));
	NUTS_TRUE(out == a);
	nni_msg_free(out);
	NUTS_PASS(nni_lmq_get(&q, &out));
	NUTS_TRUE(out == c);
	nni_msg_free(out);
	NUTS_TRUE(nni_lmq_empty(&q));

	nni_lmq_fini(&q);
	nni_msg_free(b);
}

static void
test_sendmsg_failure_preserves_message_ownership(void)
{
	nng_socket sock;
	nng_msg   *msg;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_socket_set_ms(sock, NNG_OPT_SENDTIMEO, 50));
	msg = publish_msg(1, 'M');
	NUTS_FAIL(nng_sendmsg(sock, msg, 0), NNG_ETIMEDOUT);
	NUTS_ASSERT(msg != NULL);
	nng_msg_free(msg);

	msg = publish_msg(2, 'N');
	NUTS_FAIL(nng_sendmsg(sock, msg, NNG_FLAG_NONBLOCK), NNG_EAGAIN);
	NUTS_ASSERT(msg != NULL);
	nng_msg_free(msg);
	NUTS_CLOSE(sock);
}

static void
test_mqtt_disconnect_failure_does_not_double_free(void)
{
	nng_socket sock;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_socket_set_ms(sock, NNG_OPT_SENDTIMEO, 50));
	NUTS_FAIL(nng_mqtt_disconnect(&sock, 0, NULL), NNG_ETIMEDOUT);
}

static void
test_bridge_queue_delays_offline_send_timeout(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	nng_aio       *aio;
	nng_aio       *wire;
	uint8_t        publish[15];
	int            bridge_queue;

	connack_server_open(&server);
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 80);
	nng_aio_set_input(aio, 0, &bridge_queue);
	nng_aio_set_msg(aio, publish_msg(1, 'D'));
	nng_send_aio(server.socket, aio);

	/* A bridge AIO stays queued while disconnected regardless of its
	 * eventual ACK timeout. */
	NUTS_SLEEP(250);
	NUTS_TRUE(nng_aio_busy(aio));

	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	read_connect(&server, wire);
	read_exact(server.stream, wire, publish, sizeof(publish));
	NUTS_ASSERT(publish[0] == 0x32 && publish[14] == 'D');

	/* No PUBACK: the timeout starts only after transmission. */
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ETIMEDOUT);
	NUTS_ASSERT(nng_aio_get_msg(aio) != NULL);
	nng_msg_free(nng_aio_get_msg(aio));
	nng_aio_set_msg(aio, NULL);

	nng_aio_free(wire);
	nng_aio_free(aio);
	connack_server_close(&server);
}

static void
test_bridge_queue_can_be_canceled_while_disconnected(void)
{
	nng_socket sock;
	nng_aio   *aio;
	nng_msg   *msg;
	int        bridge_queue;

	NUTS_PASS(nng_mqtt_client_open(&sock));

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 80);
	nng_aio_set_input(aio, 0, &bridge_queue);
	nng_aio_set_msg(aio, publish_msg(1, 'C'));
	nng_send_aio(sock, aio);
	NUTS_SLEEP(150);
	NUTS_TRUE(nng_aio_busy(aio));

	nng_aio_cancel(aio);
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ECANCELED);
	msg = nng_aio_get_msg(aio);
	NUTS_ASSERT(msg != NULL);
	nng_aio_set_msg(aio, NULL);
	nng_msg_free(msg);
	nng_aio_free(aio);

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 50);
	nng_aio_set_input(aio, 0, &bridge_queue);
	nng_aio_set_msg(aio, publish_msg(1, 'D'));
	nng_send_aio(sock, aio);
	NUTS_SLEEP(100);
	NUTS_TRUE(nng_aio_busy(aio));

	nng_aio_stop(aio);
	NUTS_TRUE(!nng_aio_busy(aio));
	NUTS_FAIL(nng_aio_result(aio), NNG_ECANCELED);
	msg = nng_aio_get_msg(aio);
	NUTS_ASSERT(msg != NULL);
	nng_aio_set_msg(aio, NULL);
	nng_msg_free(msg);
	nng_aio_free(aio);

	NUTS_CLOSE(sock);
}

#ifdef NNG_HAVE_MQTT_BROKER
static void
test_bridge_config_delays_offline_send_timeout(void)
{
	conf_bridge_node node = { 0 };
	nng_socket       sock;
	nng_aio         *aio;
	nng_msg         *msg;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_socket_set_ptr(sock, NNG_OPT_MQTT_BRIDGE_CONF, &node));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 50);
	nng_aio_set_msg(aio, publish_msg(1, 'E'));
	nng_send_aio(sock, aio);
	NUTS_SLEEP(120);
	NUTS_TRUE(nng_aio_busy(aio));

	NUTS_CLOSE(sock);
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ECLOSED);
	msg = nng_aio_get_msg(aio);
	NUTS_ASSERT(msg != NULL);
	nng_aio_set_msg(aio, NULL);
	nng_msg_free(msg);
	nng_aio_free(aio);
}

static void
test_bridge_lmq_cache_ownership(void)
{
	nng_socket  sock;
	nng_socket  reject_sock;
	nng_lmq    *lmq;
	nng_lmq    *reject_lmq;
	nng_lmq    *retry_lmq;
	nng_aio    *first;
	nng_aio    *second;
	nng_aio    *retry;
	nng_msg    *msg;
	uint32_t    topic_len   = 0;
	uint32_t    payload_len = 0;
	const char *topic;
	uint8_t    *payload;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_lmq_alloc(&lmq, 4));
	NUTS_PASS(nng_aio_alloc(&first, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&second, NULL, NULL));
	nng_aio_set_timeout(first, 1000);
	nng_aio_set_input(first, 0, lmq);
	nng_aio_set_msg(first, publish_msg(1, 'A'));
	nng_send_aio(sock, first);
	NUTS_TRUE(nng_aio_busy(first));

	/* The second send uses the offline bridge queue while the context's
	 * first send is pending. Acceptance completes successfully and
	 * transfers ownership to the queue. */
	nng_aio_set_timeout(second, 1000);
	nng_aio_set_input(second, 0, lmq);
	nng_aio_set_msg(second, publish_msg(1, 'B'));
	nng_send_aio(sock, second);
	nng_aio_wait(second);
	NUTS_PASS(nng_aio_result(second));
	NUTS_TRUE(nng_aio_get_msg(second) == NULL);
	NUTS_TRUE(nng_lmq_len(lmq) == 1);
	NUTS_PASS(nng_lmq_get(lmq, &msg));
	topic   = nng_mqtt_msg_get_publish_topic(msg, &topic_len);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(topic != NULL && payload != NULL);
	NUTS_TRUE(topic_len == strlen("out/test") &&
	    memcmp(topic, "out/test", topic_len) == 0);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'B');
	nng_msg_free(msg);

	NUTS_CLOSE(sock);
	nng_aio_wait(first);
	NUTS_FAIL(nng_aio_result(first), NNG_ECLOSED);
	msg = nng_aio_get_msg(first);
	NUTS_ASSERT(msg != NULL);
	nng_aio_set_msg(first, NULL);
	nng_msg_free(msg);
	nng_aio_free(first);
	nng_aio_free(second);
	nng_lmq_free(lmq);

	/* A rejected cache entry retains the message on the AIO so the caller
	 * can retry it. */
	NUTS_PASS(nng_mqtt_client_open(&reject_sock));
	NUTS_PASS(nng_lmq_alloc(&reject_lmq, 0));
	NUTS_PASS(nng_lmq_alloc(&retry_lmq, 1));
	NUTS_PASS(nng_aio_alloc(&first, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&second, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&retry, NULL, NULL));
	nng_aio_set_input(first, 0, reject_lmq);
	nng_aio_set_msg(first, publish_msg(1, 'A'));
	nng_send_aio(reject_sock, first);
	NUTS_TRUE(nng_aio_busy(first));

	nng_aio_set_input(second, 0, reject_lmq);
	nng_aio_set_msg(second, publish_msg(1, 'B'));
	nng_send_aio(reject_sock, second);
	nng_aio_wait(second);
	NUTS_FAIL(nng_aio_result(second), NNG_EAGAIN);
	msg = nng_aio_get_msg(second);
	NUTS_ASSERT(msg != NULL);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'B');
	nng_aio_set_msg(second, NULL);
	NUTS_TRUE(nng_lmq_len(reject_lmq) == 0);

	/* The caller may retry the retained message once cache space is
	 * available. */
	nng_aio_set_input(retry, 0, retry_lmq);
	nng_aio_set_msg(retry, msg);
	msg = NULL;
	nng_send_aio(reject_sock, retry);
	nng_aio_wait(retry);
	NUTS_PASS(nng_aio_result(retry));
	NUTS_TRUE(nng_aio_get_msg(retry) == NULL);
	NUTS_TRUE(nng_lmq_len(retry_lmq) == 1);
	NUTS_PASS(nng_lmq_get(retry_lmq, &msg));
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'B');
	nng_msg_free(msg);

	NUTS_CLOSE(reject_sock);
	nng_aio_wait(first);
	NUTS_FAIL(nng_aio_result(first), NNG_ECLOSED);
	msg = nng_aio_get_msg(first);
	NUTS_ASSERT(msg != NULL);
	nng_aio_set_msg(first, NULL);
	nng_msg_free(msg);
	nng_aio_free(first);
	nng_aio_free(second);
	nng_aio_free(retry);
	nng_lmq_free(reject_lmq);
	nng_lmq_free(retry_lmq);
}

static void
test_bridge_lmq_full_rejects_new_message(void)
{
	nng_socket sock;
	nng_lmq   *lmq;
	nng_aio   *first;
	nng_aio   *second;
	nng_aio   *third;
	nng_msg   *msg;
	uint8_t   *payload;
	uint32_t   payload_len;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_lmq_alloc(&lmq, 1));
	NUTS_PASS(nng_aio_alloc(&first, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&second, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&third, NULL, NULL));

	nng_aio_set_timeout(first, 5000);
	nng_aio_set_input(first, 0, lmq);
	nng_aio_set_msg(first, publish_msg(1, 'A'));
	nng_send_aio(sock, first);
	NUTS_TRUE(nng_aio_busy(first));

	nng_aio_set_timeout(second, 1000);
	nng_aio_set_input(second, 0, lmq);
	nng_aio_set_msg(second, publish_msg(1, 'B'));
	nng_send_aio(sock, second);
	nng_aio_wait(second);
	NUTS_PASS(nng_aio_result(second));
	NUTS_TRUE(nng_aio_get_msg(second) == NULL);
	NUTS_TRUE(nng_lmq_len(lmq) == 1);

	/* A full bridge queue must reject the new send instead of silently
	 * evicting a message whose AIO was already completed successfully. */
	nng_aio_set_timeout(third, 1000);
	nng_aio_set_input(third, 0, lmq);
	nng_aio_set_msg(third, publish_msg(1, 'C'));
	nng_send_aio(sock, third);
	nng_aio_wait(third);
	NUTS_FAIL(nng_aio_result(third), NNG_EAGAIN);
	msg = nng_aio_get_msg(third);
	NUTS_ASSERT(msg != NULL);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'C');
	nng_aio_set_msg(third, NULL);
	nng_msg_free(msg);
	NUTS_TRUE(nng_lmq_len(lmq) == 1);

	NUTS_PASS(nng_lmq_get(lmq, &msg));
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'B');
	nng_msg_free(msg);

	NUTS_CLOSE(sock);
	nng_aio_wait(first);
	NUTS_FAIL(nng_aio_result(first), NNG_ECLOSED);
	msg = nng_aio_get_msg(first);
	NUTS_ASSERT(msg != NULL);
	nng_aio_set_msg(first, NULL);
	nng_msg_free(msg);
	nng_aio_free(first);
	nng_aio_free(second);
	nng_aio_free(third);
	nng_lmq_free(lmq);
}
#endif

#if defined(NNG_SUPP_SQLITE)
static void
sqlite_cache_test_db_remove(const char *db_name)
{
	char path[128];
	char side[144];

	snprintf(path, sizeof(path), "/tmp/%s", db_name);
	snprintf(side, sizeof(side), "%s-wal", path);
	(void) remove(side);
	snprintf(side, sizeof(side), "%s-shm", path);
	(void) remove(side);
	(void) remove(path);
}

static void
sqlite_cache_test_init(nng_mqtt_sqlite_option **opt, conf_sqlite *sqlite,
    conf_bridge_node *bridge, char *db_name, size_t db_name_len,
    uint32_t threshold)
{
	sqlite->enable              = true;
	sqlite->disk_cache_size     = 8;
	sqlite->mounted_file_path   = "/tmp";
	sqlite->flush_mem_threshold = threshold;
	snprintf(db_name, db_name_len, "nng_mqtt_cache_%08x.db",
	    (unsigned) nni_random());
	NUTS_PASS(nng_mqtt_alloc_sqlite_opt(opt));
	nng_mqtt_set_sqlite_conf(
	    *opt, bridge, "sqlite-test", MQTT_PROTOCOL_VERSION_v311, sqlite);
	nng_mqtt_sqlite_db_init(*opt, db_name);
}

static bool
wait_sqlite_count(
    nni_mqtt_sqlite_option *opt, uint32_t expected, nng_time timeout)
{
	nng_time deadline = nng_clock() + timeout;

	for (;;) {
		if ((uint32_t) nni_mqtt_qos_db_get_client_offline_msg_count(
		        opt->db, opt->bridge_name) == expected) {
			return true;
		}
		if (nng_clock() >= deadline) {
			return false;
		}
		nng_msleep(5);
	}
}

static void
test_sqlite_cache_persists_on_close(void)
{
	conf_sqlite             sqlite = { 0 };
	conf_bridge_node        bridge = { 0 };
	nng_mqtt_sqlite_option *opt    = NULL;
	nng_socket              sock;
	nng_aio                *aio;
	sqlite3                *db = NULL;
	nng_msg                *msg;
	uint8_t                *payload;
	uint32_t                payload_len;
	int64_t                 row_id = 0;
	char                    db_name[64];

	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 4);
	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_socket_set_ptr(sock, NNG_OPT_MQTT_SQLITE, opt));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_msg(aio, publish_msg(1, 'P'));
	nng_send_aio(sock, aio);
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));
	NUTS_TRUE(nng_aio_get_msg(aio) == NULL);
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	nng_aio_free(aio);

	/* Closing the socket must persist a not-yet-full memory cache. */
	NUTS_CLOSE(sock);
	nni_mqtt_qos_db_init(&db, "/tmp", db_name, false);
	NUTS_TRUE(nni_mqtt_qos_db_get_client_offline_msg_count(
	              db, "sqlite-test") == 1);
	msg = nni_mqtt_qos_db_get_client_offline_msg(
	    db, &row_id, "sqlite-test");
	NUTS_ASSERT(msg != NULL);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'P');
	nni_msg_free(msg);
	nni_mqtt_qos_db_close(db);
	sqlite_cache_test_db_remove(db_name);
}

static void
test_sqlite_qos1_replay_survives_reconnect(void)
{
	connack_server          server = { .connack = { 0x20, 0x02, 0, 0 } };
	conf_sqlite             sqlite = { 0 };
	conf_bridge_node        bridge = { 0 };
	nng_mqtt_sqlite_option *opt    = NULL;
	nng_aio                *aio;
	nng_aio                *wire;
	uint8_t                 publish[15];
	uint8_t                 ack[] = { 0x40, 2, 0, 0 };
	char                    db_name[64];

	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 4);
	connack_server_open(&server);
	NUTS_PASS(nng_socket_set_ptr(server.socket, NNG_OPT_MQTT_SQLITE, opt));
	NUTS_PASS(nng_socket_set_ms(
	    server.socket, NNG_OPT_MQTT_RETRY_INTERVAL, 20));
	NUTS_PASS(nng_socket_set_uint64(
	    server.socket, NNG_OPT_MQTT_RETRY_WAIT_TIME, 1));
	NUTS_PASS(
	    nng_dialer_set_ms(server.dialer, NNG_OPT_RECONNMINT, 20));

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_msg(aio, publish_msg(1, 'Q'));
	nng_send_aio(server.socket, aio);
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	NUTS_PASS(nni_mqtt_qos_db_set_client_offline_msg_batch(opt->db,
	    &opt->offline_cache, "sqlite-test", MQTT_PROTOCOL_VERSION_v311));
	NUTS_TRUE(nni_lmq_empty(&opt->offline_cache));
	NUTS_TRUE(nni_mqtt_qos_db_get_client_offline_msg_count(
	              opt->db, "sqlite-test") == 1);
	nng_aio_free(aio);

	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	nng_aio_wait(server.send_aio);
	NUTS_PASS(nng_aio_result(server.send_aio));
	read_connect(&server, wire);
	read_exact(server.stream, wire, publish, sizeof(publish));
	NUTS_ASSERT(publish[0] == 0x32 && publish[14] == 'Q');

	/* The row must remain in SQLite until PUBACK. */
	NUTS_TRUE(nni_mqtt_qos_db_get_client_offline_msg_count(
	              opt->db, "sqlite-test") == 1);

	/* Disconnect before the ACK and verify the same record is replayed. */
	nng_stream_close(server.stream);
	nng_stream_free(server.stream);
	server.stream = NULL;
	nng_aio_set_timeout(server.accept_aio, 3000);
	nng_stream_listener_accept(server.listener, server.accept_aio);
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	nng_aio_wait(server.send_aio);
	NUTS_PASS(nng_aio_result(server.send_aio));
	read_connect(&server, wire);
	read_exact(server.stream, wire, publish, sizeof(publish));
	/* A retransmission after reconnect must retain the packet id and set
	 * the MQTT DUP flag. */
	NUTS_ASSERT(publish[0] == 0x3A && publish[14] == 'Q');
	NUTS_TRUE(nni_mqtt_qos_db_get_client_offline_msg_count(
	              opt->db, "sqlite-test") == 1);

	ack[2] = publish[12];
	ack[3] = publish[13];
	NUTS_PASS(nuts_stream_wait(
	    nuts_stream_send_start(server.stream, ack, sizeof(ack))));
	NUTS_TRUE(wait_sqlite_count(opt, 0, 3000));

	nng_aio_free(wire);
	connack_server_close(&server);
	sqlite_cache_test_db_remove(db_name);
}

static void
test_sqlite_qos0_replay_deletes_after_send(void)
{
	connack_server          server = { .connack = { 0x20, 0x02, 0, 0 } };
	conf_sqlite             sqlite = { 0 };
	conf_bridge_node        bridge = { 0 };
	nng_mqtt_sqlite_option *opt    = NULL;
	nng_aio                *aio;
	nng_aio                *wire;
	uint8_t                 publish[13];
	char                    db_name[64];

	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 4);
	connack_server_open(&server);
	NUTS_PASS(nng_socket_set_ptr(server.socket, NNG_OPT_MQTT_SQLITE, opt));
	NUTS_PASS(nng_socket_set_bool(
	    server.socket, NNG_OPT_MQTT_RETRY_QOS_0, true));
	NUTS_PASS(nng_socket_set_ms(
	    server.socket, NNG_OPT_MQTT_RETRY_INTERVAL, 20));

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_msg(aio, publish_msg(0, 'Z'));
	nng_send_aio(server.socket, aio);
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	NUTS_PASS(nni_mqtt_qos_db_set_client_offline_msg_batch(opt->db,
	    &opt->offline_cache, "sqlite-test", MQTT_PROTOCOL_VERSION_v311));
	nng_aio_free(aio);

	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	nng_aio_wait(server.send_aio);
	NUTS_PASS(nng_aio_result(server.send_aio));
	read_connect(&server, wire);
	read_exact(server.stream, wire, publish, sizeof(publish));
	NUTS_ASSERT(publish[0] == 0x30 && publish[12] == 'Z');

	/* QoS 0 has no ACK; the row is removed after the transport send finishes. */
	NUTS_TRUE(wait_sqlite_count(opt, 0, 3000));

	nng_aio_free(wire);
	connack_server_close(&server);
	sqlite_cache_test_db_remove(db_name);
}

static void
test_sqlite_pipe_close_caches_once(void)
{
	conf_sqlite             sqlite = { 0 };
	conf_bridge_node        bridge = { 0 };
	nng_mqtt_sqlite_option *opt    = NULL;
	nng_socket              sock;
	char                    db_name[64];

	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 4);
	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_socket_set_ptr(sock, NNG_OPT_MQTT_SQLITE, opt));
	NUTS_TRUE(nni_mqtt_client_test_pipe_close_caches_once(sock));
	NUTS_CLOSE(sock);
	sqlite_cache_test_db_remove(db_name);
}

static void
test_sqlite_flush_failure_preserves_messages(void)
{
	conf_sqlite             sqlite = { 0 };
	conf_bridge_node        bridge = { 0 };
	nng_mqtt_sqlite_option *opt    = NULL;
	nng_socket              sock;
	nng_aio                *first;
	nng_aio                *second;
	nng_aio                *retry;
	nng_msg                *msg;
	nng_msg                *cached;
	uint8_t                *payload;
	uint32_t                payload_len;
	char                    db_name[64];

	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 1);
	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_socket_set_ptr(sock, NNG_OPT_MQTT_SQLITE, opt));

	NUTS_PASS(nng_aio_alloc(&first, NULL, NULL));
	nng_aio_set_msg(first, publish_msg(1, 'A'));
	nng_send_aio(sock, first);
	nng_aio_wait(first);
	NUTS_PASS(nng_aio_result(first));
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);

	/* Force the cache flush to fail and verify the new message is retained. */
	NUTS_PASS(sqlite3_exec(opt->db, "PRAGMA query_only = ON;", NULL,
	    NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&second, NULL, NULL));
	nng_aio_set_msg(second, publish_msg(1, 'B'));
	nng_send_aio(sock, second);
	nng_aio_wait(second);
	NUTS_TRUE(nng_aio_result(second) != 0);
	msg = nng_aio_get_msg(second);
	NUTS_ASSERT(msg != NULL);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'B');
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	NUTS_PASS(nni_lmq_peek(&opt->offline_cache, 0, &cached));
	payload = nng_mqtt_msg_get_publish_payload(cached, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'A');
	NUTS_TRUE(nni_mqtt_qos_db_get_client_offline_msg_count(
	              opt->db, "sqlite-test") == 0);

	NUTS_PASS(sqlite3_exec(opt->db, "PRAGMA query_only = OFF;", NULL,
	    NULL, NULL));
	nng_aio_set_msg(second, NULL);
	NUTS_PASS(nng_aio_alloc(&retry, NULL, NULL));
	nng_aio_set_msg(retry, msg);
	msg = NULL;
	nng_send_aio(sock, retry);
	nng_aio_wait(retry);
	NUTS_PASS(nng_aio_result(retry));
	NUTS_TRUE(nng_aio_get_msg(retry) == NULL);
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	NUTS_TRUE(nni_mqtt_qos_db_get_client_offline_msg_count(
	              opt->db, "sqlite-test") == 1);
	NUTS_PASS(nni_lmq_peek(&opt->offline_cache, 0, &cached));
	payload = nng_mqtt_msg_get_publish_payload(cached, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'B');

	nng_aio_free(first);
	nng_aio_free(second);
	nng_aio_free(retry);
	NUTS_CLOSE(sock);
	sqlite_cache_test_db_remove(db_name);
}

static void
test_sqlite_cache_ownership(void)
{
	conf_sqlite             sqlite = { 0 };
	conf_bridge_node        bridge = { 0 };
	nng_mqtt_sqlite_option *opt    = NULL;
	nng_socket              sock;
	nng_socket              retry_sock;
	nng_aio                *aio;
	nng_aio                *retry;
	nng_msg                *msg;
	uint8_t                *payload;
	uint32_t                payload_len;
	char                    db_name[64];

	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 4);
	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_socket_set_ptr(sock, NNG_OPT_MQTT_SQLITE, opt));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_msg(aio, publish_msg(1, 'S'));
	nng_send_aio(sock, aio);
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));
	NUTS_TRUE(nng_aio_get_msg(aio) == NULL);
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	NUTS_ASSERT(nni_lmq_get(&opt->offline_cache, &msg) == 0);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'S');
	nng_msg_free(msg);

	/* nng_sendmsg() must also observe cache acceptance as success so it
	 * does not free a message owned by the offline cache. */
	NUTS_PASS(nng_sendmsg(sock, publish_msg(1, 'M'), 0));
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	NUTS_ASSERT(nni_lmq_get(&opt->offline_cache, &msg) == 0);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'M');
	nng_msg_free(msg);

	/* Flushing the pipe send queue must discard raw transport ACKs rather
	 * than dereferencing their absent MQTT protocol data. */
	nni_lmq  raw_q;
	nni_msg *raw;
	nni_lmq_init(&raw_q, 1);
	NUTS_PASS(nni_msg_alloc(&raw, 0));
	NUTS_PASS(nni_lmq_put(&raw_q, raw));
	NUTS_PASS(nni_mqtt_qos_db_set_client_offline_msg_batch(
	    opt->db, &raw_q, "sqlite-test", MQTT_PROTOCOL_VERSION_v311));
	NUTS_TRUE(nni_lmq_empty(&raw_q));
	NUTS_TRUE(nni_mqtt_qos_db_get_client_offline_msg_count(
	              opt->db, "sqlite-test") == 0);
	nni_lmq_fini(&raw_q);

	nng_aio_free(aio);
	NUTS_CLOSE(sock);
	sqlite_cache_test_db_remove(db_name);

	opt = NULL;
	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 0);
	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_socket_set_ptr(sock, NNG_OPT_MQTT_SQLITE, opt));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_msg(aio, publish_msg(1, 'R'));
	nng_send_aio(sock, aio);
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_EAGAIN);
	msg = nng_aio_get_msg(aio);
	NUTS_ASSERT(msg != NULL);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'R');
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 0);
	nng_aio_set_msg(aio, NULL);
	nng_aio_free(aio);
	NUTS_CLOSE(sock);
	sqlite_cache_test_db_remove(db_name);

	/* Retrying the retained message once cache space is available
	 * transfers it to the cache exactly once. */
	opt = NULL;
	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 4);
	NUTS_PASS(nng_mqtt_client_open(&retry_sock));
	NUTS_PASS(nng_socket_set_ptr(retry_sock, NNG_OPT_MQTT_SQLITE, opt));
	NUTS_PASS(nng_aio_alloc(&retry, NULL, NULL));
	nng_aio_set_msg(retry, msg);
	msg = NULL;
	nng_send_aio(retry_sock, retry);
	nng_aio_wait(retry);
	NUTS_PASS(nng_aio_result(retry));
	NUTS_TRUE(nng_aio_get_msg(retry) == NULL);
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	NUTS_ASSERT(nni_lmq_get(&opt->offline_cache, &msg) == 0);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'R');
	nng_msg_free(msg);
	nng_aio_free(retry);
	NUTS_CLOSE(retry_sock);
	sqlite_cache_test_db_remove(db_name);
}

static void
test_sqlite_timeout_cache_ownership(void)
{
	connack_server          server = { .connack = { 0x20, 0x02, 0, 0 } };
	conf_sqlite             sqlite = { 0 };
	conf_bridge_node        bridge = { 0 };
	nng_mqtt_sqlite_option *opt    = NULL;
	nng_aio                *aio;
	nng_aio                *wire;
	nng_msg                *msg;
	uint8_t                 publish[15];
	uint8_t                *payload;
	uint32_t                payload_len;
	char                    db_name[64];

	connack_server_open(&server);
	sqlite_cache_test_init(
	    &opt, &sqlite, &bridge, db_name, sizeof(db_name), 4);
	NUTS_PASS(nng_socket_set_ptr(server.socket, NNG_OPT_MQTT_SQLITE, opt));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	read_connect(&server, wire);

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 500);
	nng_aio_set_msg(aio, publish_msg(1, 'T'));
	nng_send_aio(server.socket, aio);
	read_exact(server.stream, wire, publish, sizeof(publish));
	NUTS_TRUE(publish[14] == 'T');

	/* An ACK timeout accepted by the offline cache transfers ownership and
	 * completes successfully instead of leaving a duplicate for retry. */
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));
	NUTS_TRUE(nng_aio_get_msg(aio) == NULL);
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
	NUTS_ASSERT(nni_lmq_get(&opt->offline_cache, &msg) == 0);
	payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'T');
	nng_msg_free(msg);

	nng_aio_free(aio);
	nng_aio_free(wire);
	connack_server_close(&server);
	sqlite_cache_test_db_remove(db_name);
}
#endif

typedef struct {
	nng_atomic_int *entered;
	nng_atomic_int *release;
	nng_atomic_int *done;
	nng_duration    delay;
} test_hook_gate;

static void
test_blocking_hook(void *arg)
{
	test_hook_gate *gate = arg;

	nng_atomic_set(gate->entered, 1);
	if (gate->delay > 0) {
		NUTS_SLEEP(gate->delay);
	} else {
		while (nng_atomic_get(gate->release) == 0) {
			NUTS_SLEEP(1);
		}
	}
	nng_atomic_set(gate->done, 1);
}

static void
wait_hook_entered(test_hook_gate *gate)
{
	uint64_t deadline = nuts_clock() + 3000;
	while (nng_atomic_get(gate->entered) == 0 && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_TRUE(nng_atomic_get(gate->entered) == 1);
}

typedef struct {
	nng_socket      sock;
	nng_atomic_int *done;
} close_socket_ctx;

static void
close_socket_thread(void *arg)
{
	close_socket_ctx *ctx = arg;

	nng_close(ctx->sock);
	nng_atomic_set(ctx->done, 1);
}

typedef struct {
	nng_aio        *aio;
	nng_atomic_int *done;
} cancel_aio_ctx;

static void
cancel_aio_thread(void *arg)
{
	cancel_aio_ctx *ctx = arg;

	nng_aio_cancel(ctx->aio);
	nng_aio_wait(ctx->aio);
	nng_atomic_set(ctx->done, 1);
}

typedef struct {
	test_hook_gate *gate;
	nng_atomic_int *calls;
} client_callback_state;

static void
free_wait_callback(nng_mqtt_client *client, nng_msg *msg, void *arg)
{
	client_callback_state *state = arg;

	NNI_ARG_UNUSED(client);
	NNI_ARG_UNUSED(msg);
	nng_atomic_set(state->calls, nng_atomic_get(state->calls) + 1);
	test_blocking_hook(state->gate);
}

typedef struct {
	nng_atomic_int *calls;
	nng_atomic_int *nulls;
} client_count_state;

static void
count_client_callback(nng_mqtt_client *client, nng_msg *msg, void *arg)
{
	client_count_state *state = arg;

	NNI_ARG_UNUSED(client);
	nng_atomic_set(state->calls, nng_atomic_get(state->calls) + 1);
	if (msg == NULL) {
		nng_atomic_set(state->nulls, nng_atomic_get(state->nulls) + 1);
	}
}

typedef struct {
	nng_mqtt_client *client;
	nng_atomic_int  *done;
} free_client_ctx;

static void
free_client_thread(void *arg)
{
	free_client_ctx *ctx = arg;

	nng_mqtt_client_free(ctx->client, true);
	nng_atomic_set(ctx->done, 1);
}

static void
test_qos0_timeout_wakes_all_waiters(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	waiting_sender senders[2];
	nng_thread    *threads[2];
	test_hook_gate gate;
	nng_aio       *wire;
	uint8_t        publish[] = {
		0x30, 11, 0, 8, 'o', 'u', 't', '/', 't', 'e', 's', 't', 1,
	};

	connack_server_open(&server);
	memset(&gate, 0, sizeof(gate));
	NUTS_PASS(nng_atomic_alloc(&gate.entered));
	NUTS_PASS(nng_atomic_alloc(&gate.release));
	NUTS_PASS(nng_atomic_alloc(&gate.done));
	nng_atomic_set(gate.entered, 0);
	nng_atomic_set(gate.release, 0);
	nng_atomic_set(gate.done, 0);
	gate.delay = 150;

	for (unsigned i = 0; i < 2; i++) {
		senders[i] = (waiting_sender) {
			.sock        = server.socket,
			.msg         = publish_msg(0, (uint8_t) (i + 1)),
			.use_timeout = true,
			.timeout     = i == 0 ? 50 : 3000,
		};
		NUTS_PASS(nng_atomic_alloc(&senders[i].state));
		nng_atomic_set(senders[i].state, 0);
		NUTS_PASS(nng_thread_create(
		    &threads[i], send_while_disconnected, &senders[i]));
		wait_for_sender(&senders[i]);
		NUTS_SLEEP(20);
	}

	nni_mqtt_client_test_set_pipe_ready_hook(test_blocking_hook, &gate);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	wait_hook_entered(&gate);
	uint64_t deadline = nuts_clock() + 3000;
	while (nng_atomic_get(gate.done) == 0 && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_TRUE(nng_atomic_get(gate.done) == 1);
	nni_mqtt_client_test_set_pipe_ready_hook(NULL, NULL);

	nng_thread_destroy(threads[0]);
	nng_thread_destroy(threads[1]);
	NUTS_FAIL(senders[0].rv, NNG_ETIMEDOUT);
	NUTS_PASS(senders[1].rv);

	nng_msg_free(senders[0].msg);
	if (senders[1].rv != 0) {
		nng_msg_free(senders[1].msg);
	}
	nng_atomic_free(senders[0].state);
	nng_atomic_free(senders[1].state);

	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	if (senders[1].rv == 0) {
		NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
		nng_aio_set_timeout(wire, 2000);
		read_connect(&server, wire);
		read_exact(server.stream, wire, publish, sizeof(publish));
		NUTS_TRUE(publish[12] == 2);
		nng_aio_free(wire);
	}

	nng_atomic_free(gate.entered);
	nng_atomic_free(gate.release);
	nng_atomic_free(gate.done);
	connack_server_close(&server);
}

typedef struct {
	nng_socket      sock;
	nng_aio        *aio;
	nng_atomic_int *state;
} reuse_sender;

static void
reuse_aio_sender(void *arg)
{
	reuse_sender *sender = arg;

	nng_atomic_set(sender->state, 1);
	nng_send_aio(sender->sock, sender->aio);
	nng_atomic_set(sender->state, 2);
}

static void
test_expired_cancel_blocks_aio_reuse(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	test_hook_gate gate;
	reuse_sender   reuse;
	nng_thread    *thread;
	nng_aio       *aio;
	nng_aio       *wire;
	nng_msg       *msg;
	uint8_t        publish[15];
	uint8_t        ack[] = { 0x40, 2, 0, 0 };

	connack_server_open(&server);
	memset(&gate, 0, sizeof(gate));
	NUTS_PASS(nng_atomic_alloc(&gate.entered));
	NUTS_PASS(nng_atomic_alloc(&gate.release));
	NUTS_PASS(nng_atomic_alloc(&gate.done));
	NUTS_PASS(nng_atomic_alloc(&reuse.state));
	nng_atomic_set(gate.entered, 0);
	nng_atomic_set(gate.release, 0);
	nng_atomic_set(gate.done, 0);
	nng_atomic_set(reuse.state, 0);
	nni_mqtt_client_test_set_cancel_hook(test_blocking_hook, &gate);

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 30);
	nng_aio_set_msg(aio, publish_msg(1, 'A'));
	nng_send_aio(server.socket, aio);
	wait_hook_entered(&gate);

	/* Reconnect finishes the AIO while the old cancel is running. */
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ETIMEDOUT);
	msg = nng_aio_get_msg(aio);
	NUTS_ASSERT(msg != NULL);
	nng_aio_set_msg(aio, NULL);
	nng_msg_free(msg);

	nng_aio_set_timeout(aio, 2000);
	nng_aio_set_msg(aio, publish_msg(1, 'B'));
	reuse.sock = server.socket;
	reuse.aio  = aio;
	NUTS_PASS(nng_thread_create(&thread, reuse_aio_sender, &reuse));
	uint64_t deadline = nuts_clock() + 3000;
	while (nng_atomic_get(reuse.state) == 0 && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_SLEEP(100);
	/* Reuse must wait for the old cancellation callback. */
	NUTS_TRUE(nng_atomic_get(reuse.state) == 1);

	nng_atomic_set(gate.release, 1);
	deadline = nuts_clock() + 3000;
	while (nng_atomic_get(gate.done) == 0 && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_TRUE(nng_atomic_get(gate.done) == 1);
	nng_thread_destroy(thread);
	NUTS_TRUE(nng_atomic_get(reuse.state) == 2);
	nni_mqtt_client_test_set_cancel_hook(NULL, NULL);

	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	read_connect(&server, wire);
	read_exact(server.stream, wire, publish, sizeof(publish));
	NUTS_ASSERT(publish[0] == 0x32 && publish[14] == 'B');
	ack[2] = publish[12];
	ack[3] = publish[13];
	NUTS_PASS(nuts_stream_wait(
	    nuts_stream_send_start(server.stream, ack, sizeof(ack))));
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));

	if (nng_aio_get_msg(aio) != NULL) {
		nng_msg_free(nng_aio_get_msg(aio));
	}
	nng_aio_free(wire);
	nng_aio_free(aio);
	nng_atomic_free(gate.entered);
	nng_atomic_free(gate.release);
	nng_atomic_free(gate.done);
	nng_atomic_free(reuse.state);
	connack_server_close(&server);
}

static void
test_mqtt_client_free_waits_for_send_callback(void)
{
	nng_socket         sock;
	nng_mqtt_client   *client;
	nng_mqtt_topic_qos subscription = {
		.qos   = 1,
		.topic = { .buf = (uint8_t *) "out/test",
		    .length     = strlen("out/test") },
	};
	test_hook_gate        gate;
	client_callback_state cb_state;
	free_client_ctx       free_ctx;
	nng_thread           *thread;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	memset(&gate, 0, sizeof(gate));
	NUTS_PASS(nng_atomic_alloc(&gate.entered));
	NUTS_PASS(nng_atomic_alloc(&gate.release));
	NUTS_PASS(nng_atomic_alloc(&gate.done));
	NUTS_PASS(nng_atomic_alloc(&cb_state.calls));
	NUTS_PASS(nng_atomic_alloc(&free_ctx.done));
	nng_atomic_set(gate.entered, 0);
	nng_atomic_set(gate.release, 0);
	nng_atomic_set(gate.done, 0);
	nng_atomic_set(cb_state.calls, 0);
	nng_atomic_set(free_ctx.done, 0);

	client = nng_mqtt_client_alloc(sock, free_wait_callback, true);
	NUTS_ASSERT(client != NULL);
	cb_state.gate = &gate;
	client->obj   = &cb_state;
	nng_aio_set_timeout(client->send_aio, 50);
	NUTS_TRUE(
	    nng_mqtt_subscribe_async(client, &subscription, 1, NULL) == 0);

	/* Timeout must notify the caller once instead of retrying forever. */
	wait_hook_entered(&gate);
	NUTS_TRUE(nng_atomic_get(cb_state.calls) == 1);

	free_ctx.client = client;
	NUTS_PASS(nng_thread_create(&thread, free_client_thread, &free_ctx));
	NUTS_SLEEP(80);
	/* Free must wait for the active callback before reclaiming client. */
	NUTS_TRUE(nng_atomic_get(free_ctx.done) == 0);

	nng_atomic_set(gate.release, 1);
	nng_thread_destroy(thread);
	NUTS_TRUE(nng_atomic_get(free_ctx.done) == 1);
	NUTS_SLEEP(50);
	NUTS_TRUE(nng_atomic_get(cb_state.calls) == 1);

	NUTS_CLOSE(sock);
	nng_atomic_free(gate.entered);
	nng_atomic_free(gate.release);
	nng_atomic_free(gate.done);
	nng_atomic_free(cb_state.calls);
	nng_atomic_free(free_ctx.done);
}

static void
test_async_client_failure_drains_queue(void)
{
	nng_socket         sock;
	nng_mqtt_client   *client;
	client_count_state state;
	nng_mqtt_topic_qos subscription = {
		.qos   = 1,
		.topic = { .buf = (uint8_t *) "out/test",
		    .length     = strlen("out/test") },
	};

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_atomic_alloc(&state.calls));
	NUTS_PASS(nng_atomic_alloc(&state.nulls));
	nng_atomic_set(state.calls, 0);
	nng_atomic_set(state.nulls, 0);

	client = nng_mqtt_client_alloc(sock, count_client_callback, true);
	NUTS_ASSERT(client != NULL);
	client->obj = &state;
	nng_aio_set_timeout(client->send_aio, 50);

	NUTS_TRUE(
	    nng_mqtt_subscribe_async(client, &subscription, 1, NULL) == 0);
	NUTS_TRUE(
	    nng_mqtt_subscribe_async(client, &subscription, 1, NULL) == 1);
	NUTS_TRUE(
	    nng_mqtt_subscribe_async(client, &subscription, 1, NULL) == 1);

	uint64_t deadline = nuts_clock() + 3000;
	while (nng_atomic_get(state.calls) < 3 && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_TRUE(nng_atomic_get(state.calls) == 3);
	NUTS_TRUE(nng_atomic_get(state.nulls) == 3);
	NUTS_TRUE(nni_mqtt_client_test_queue_empty(client));

	nng_mqtt_client_free(client, true);
	NUTS_CLOSE(sock);
	nng_atomic_free(state.calls);
	nng_atomic_free(state.nulls);
}

static void
test_async_client_full_queue_frees_request(void)
{
	nng_socket         sock;
	nng_mqtt_client   *client;
	client_count_state state;
	nng_mqtt_topic_qos subscription = {
		.qos   = 1,
		.topic = { .buf = (uint8_t *) "out/test",
		    .length     = strlen("out/test") },
	};

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_PASS(nng_atomic_alloc(&state.calls));
	NUTS_PASS(nng_atomic_alloc(&state.nulls));
	nng_atomic_set(state.calls, 0);
	nng_atomic_set(state.nulls, 0);

	client = nng_mqtt_client_alloc(sock, count_client_callback, true);
	NUTS_ASSERT(client != NULL);
	client->obj = &state;

	NUTS_TRUE(
	    nng_mqtt_subscribe_async(client, &subscription, 1, NULL) == 0);
	for (size_t i = 0; i < NNG_MAX_SEND_LMQ; i++) {
		NUTS_TRUE(nng_mqtt_subscribe_async(
		              client, &subscription, 1, NULL) == 1);
	}
	/* The rejected message is freed before it is ever encoded. */
	NUTS_TRUE(
	    nng_mqtt_subscribe_async(client, &subscription, 1, NULL) == -1);
	nng_aio_cancel(client->send_aio);

	uint64_t deadline = nuts_clock() + 5000;
	while (nng_atomic_get(state.calls) < NNG_MAX_SEND_LMQ + 1 &&
	    nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_TRUE(nng_atomic_get(state.calls) == NNG_MAX_SEND_LMQ + 1);
	NUTS_TRUE(nng_atomic_get(state.nulls) == NNG_MAX_SEND_LMQ + 1);
	NUTS_TRUE(nni_mqtt_client_test_queue_empty(client));

	nng_mqtt_client_free(client, true);
	NUTS_CLOSE(sock);
	nng_atomic_free(state.calls);
	nng_atomic_free(state.nulls);
}

static void
test_cancel_callback_keeps_socket_alive(void)
{
	nng_socket       sock;
	nng_aio         *aio;
	nng_msg         *msg;
	test_hook_gate   gate;
	cancel_aio_ctx   cancel_ctx;
	close_socket_ctx close_ctx;
	nng_thread      *cancel_thread;
	nng_thread      *close_thread;
	uint32_t         payload_len = 0;
	int              rv;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	memset(&gate, 0, sizeof(gate));
	NUTS_PASS(nng_atomic_alloc(&gate.entered));
	NUTS_PASS(nng_atomic_alloc(&gate.release));
	NUTS_PASS(nng_atomic_alloc(&gate.done));
	NUTS_PASS(nng_atomic_alloc(&cancel_ctx.done));
	NUTS_PASS(nng_atomic_alloc(&close_ctx.done));
	nng_atomic_set(gate.entered, 0);
	nng_atomic_set(gate.release, 0);
	nng_atomic_set(gate.done, 0);
	nng_atomic_set(cancel_ctx.done, 0);
	nng_atomic_set(close_ctx.done, 0);

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 5000);
	nng_aio_set_msg(aio, publish_msg(1, 'S'));
	nng_send_aio(sock, aio);
	NUTS_TRUE(nng_aio_busy(aio));

	nni_mqtt_client_test_set_cancel_hook(test_blocking_hook, &gate);
	cancel_ctx.aio = aio;
	NUTS_PASS(
	    nng_thread_create(&cancel_thread, cancel_aio_thread, &cancel_ctx));
	wait_hook_entered(&gate);

	close_ctx.sock = sock;
	NUTS_PASS(
	    nng_thread_create(&close_thread, close_socket_thread, &close_ctx));
	NUTS_SLEEP(80);
	/* The cancellation operation holds a socket reference. */
	NUTS_TRUE(nng_atomic_get(close_ctx.done) == 0);

	nng_atomic_set(gate.release, 1);
	nng_thread_destroy(cancel_thread);
	nng_thread_destroy(close_thread);
	nni_mqtt_client_test_set_cancel_hook(NULL, NULL);

	NUTS_TRUE(nng_atomic_get(cancel_ctx.done) == 1);
	NUTS_TRUE(nng_atomic_get(close_ctx.done) == 1);
	NUTS_TRUE(!nng_aio_busy(aio));
	rv = nng_aio_result(aio);
	NUTS_TRUE(rv == NNG_ECANCELED || rv == NNG_ECLOSED);
	msg = nng_aio_get_msg(aio);
	NUTS_ASSERT(msg != NULL);
	uint8_t *payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
	NUTS_ASSERT(payload != NULL);
	NUTS_TRUE(payload_len == 1 && payload[0] == 'S');
	nng_aio_set_msg(aio, NULL);
	nng_msg_free(msg);
	nng_aio_free(aio);

	nng_atomic_free(gate.entered);
	nng_atomic_free(gate.release);
	nng_atomic_free(gate.done);
	nng_atomic_free(cancel_ctx.done);
	nng_atomic_free(close_ctx.done);
}

NUTS_TESTS = {
	{ "rejected CONNACK fails negotiation",
	    test_rejected_connack_fails_negotiation },
	{ "QoS 0 send rejects invalid arguments",
	    test_qos0_send_rejects_invalid_arguments },
	{ "QoS 0 send wakes on close", test_qos0_send_wakes_on_close },
	{ "QoS 0 sends in order after connect",
	    test_qos0_sends_in_order_after_connect },
	{ "QoS 0 send timeout succeeds after connect",
	    test_qos0_send_timeout_succeeds_after_connect },
	{ "QoS 1 timeout preserves an offline queued send",
	    test_qos1_timeout_preserves_queued_send },
	{ "QoS 1 and 2 offline sends time out",
	    test_qos_offline_send_times_out },
	{ "sleep reuse preserves send timeout",
	    test_sleep_then_timeout_preserves_timeout },
	{ "QoS 2 handshake completes on PUBCOMP",
	    test_qos2_handshake_completes_on_pubcomp },
	{ "closing socket fails all unacked sends",
	    test_close_fails_all_unacked_sends },
	{ "offline send rejects a second send on one context",
	    test_offline_send_shared_context_rejects_second },
	{ "offline sends on separate contexts time out",
	    test_offline_send_separate_contexts_timeout },
	{ "close socket with offline ctx send",
	    test_close_socket_with_offline_ctx_send },
	{ "timed-out offline send is not replayed after connect",
	    test_offline_send_timeout_not_sent_after_connect },
	{ "closing ctx after cached send is safe",
	    test_cached_send_context_close_is_safe },
	{ "QoS 0 send timeout while disconnected",
	    test_qos0_send_timeout_while_disconnected },
	{ "timeout removes a queued unacknowledged send",
	    test_cancel_unack_removes_queued_send },
	{ "busy pipe queues subscribe", test_busy_pipe_queues_subscribe },
	{ "transport ack without proto data",
	    test_transport_ack_without_proto_data },
	{ "full pipe queue evicts tracked send",
	    test_full_pipe_queue_evicts_tracked_send },
	{ "lmq remove preserves remaining order",
	    test_lmq_remove_preserves_order },
	{ "nng_sendmsg failure preserves message ownership",
	    test_sendmsg_failure_preserves_message_ownership },
	{ "MQTT disconnect failure does not double-free",
	    test_mqtt_disconnect_failure_does_not_double_free },
	{ "bridge queue delays offline send timeout",
	    test_bridge_queue_delays_offline_send_timeout },
	{ "bridge queue can be canceled while disconnected",
	    test_bridge_queue_can_be_canceled_while_disconnected },
#ifdef NNG_HAVE_MQTT_BROKER
	{ "bridge config delays offline send timeout",
	    test_bridge_config_delays_offline_send_timeout },
	{ "bridge lmq cache ownership", test_bridge_lmq_cache_ownership },
	{ "bridge lmq full rejects new message",
	    test_bridge_lmq_full_rejects_new_message },
#endif
#if defined(NNG_SUPP_SQLITE)
	{ "sqlite cache persists on close",
	    test_sqlite_cache_persists_on_close },
	{ "sqlite QoS 1 replay survives reconnect",
	    test_sqlite_qos1_replay_survives_reconnect },
	{ "sqlite QoS 0 replay deletes after send",
	    test_sqlite_qos0_replay_deletes_after_send },
	{ "sqlite pipe close caches once",
	    test_sqlite_pipe_close_caches_once },
	{ "sqlite flush failure preserves messages",
	    test_sqlite_flush_failure_preserves_messages },
	{ "sqlite cache ownership", test_sqlite_cache_ownership },
	{ "sqlite timeout cache ownership",
	    test_sqlite_timeout_cache_ownership },
#endif
	{ "QoS 0 timeout wakes all transport waiters",
	    test_qos0_timeout_wakes_all_waiters },
	{ "expired cancel blocks AIO reuse",
	    test_expired_cancel_blocks_aio_reuse },
	{ "client free waits for send callback",
	    test_mqtt_client_free_waits_for_send_callback },
	{ "async client failure drains queued requests",
	    test_async_client_failure_drains_queue },
	{ "async client full queue frees request",
	    test_async_client_full_queue_frees_request },
	{ "cancel callback keeps socket alive",
	    test_cancel_callback_keeps_socket_alive },
	{ NULL, NULL },
};
