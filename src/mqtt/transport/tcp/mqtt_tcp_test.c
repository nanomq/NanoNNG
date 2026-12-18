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
#include <nng/supplemental/util/platform.h>

#ifdef NNG_SUPP_SQLITE
#include "mqtt/protocol/mqtt/sqlite_handler.h"
#endif

#include <nuts.h>

#define MQTT_V311_NOT_AUTHORIZED 0x05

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
	int             rv;
} waiting_sender;

static void
send_while_disconnected(void *arg)
{
	waiting_sender *s = arg;
	nng_atomic_set(s->state, 1);
	s->rv = nng_mqtt_client_send_qos0(s->sock, s->msg);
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
		senders[i].sock = sock;
		senders[i].msg  = publish_msg(0, (uint8_t) i);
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
	waiting_sender sender;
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
	nng_aio_set_timeout(queued, 1000);
	nng_aio_set_msg(queued, publish_msg(1, 'B'));
	nng_send_aio(server.socket, queued);
	uint64_t deadline = nuts_clock() + 3000;
	while (nng_aio_busy(unacked) && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_ASSERT(!nng_aio_busy(unacked));
	NUTS_TRUE(nng_aio_result(unacked) == NNG_ECANCELED);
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
	nng_msg_free(nng_aio_get_msg(queued));
	nng_aio_free(unacked);
	nng_aio_free(queued);
	nng_aio_free(wire);
}

#ifdef NNG_SUPP_SQLITE
static nng_mqtt_sqlite_option *
enable_cache(nng_socket sock, conf_bridge_node *node, char *filename, size_t size)
{
	nng_mqtt_sqlite_option *opt;

	snprintf(filename, size, "mqtt-tcp-%08x.db", (unsigned) nng_random());
	NUTS_PASS(nng_mqtt_alloc_sqlite_opt(&opt));
	nng_mqtt_set_sqlite_conf(opt, node, "tcp-test",
	    MQTT_PROTOCOL_VERSION_v311, node->sqlite);
	nng_mqtt_sqlite_db_init(opt, filename);
	NUTS_PASS(nng_socket_set_ptr(sock, NNG_OPT_MQTT_SQLITE, opt));
	return opt; // Owned by the socket.
}

static void
test_full_offline_cache(void)
{
	conf_sqlite      cfg  = { .enable = true, .flush_mem_threshold = 0 };
	conf_bridge_node node = { .sqlite = &cfg };
	char             filename[64];
	nng_socket       sock;
	nng_aio         *aio;

	NUTS_PASS(nng_mqtt_client_open(&sock));
	nng_mqtt_sqlite_option *opt =
	    enable_cache(sock, &node, filename, sizeof(filename));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_msg(aio, publish_msg(1, 'X'));
	nng_send_aio(sock, aio);
	NUTS_TRUE(!nng_aio_busy(aio));
	NUTS_FAIL(nng_aio_result(aio), NNG_ECLOSED);
	NUTS_TRUE(nng_aio_get_msg(aio) == NULL);
	NUTS_TRUE(sqlite_get_cache_msg_count(opt) == 0);
	NUTS_CLOSE(sock);
	nng_aio_free(aio);
	NUTS_TRUE(remove(filename) == 0);
}
#endif

static void
test_cancel_and_reuse_send(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	nng_aio       *aio, *wire;
	nng_msg       *msg;
	uint8_t        packet[15];
	nng_mqtt_topic_qos sub = {
		.topic = { .buf = (uint8_t *) "out/test", .length = 8 }, .qos = 1
	};

	connack_server_open(&server);
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	NUTS_PASS(nng_socket_set_ms(
	    server.socket, NNG_OPT_MQTT_RETRY_INTERVAL, 60000));
	// Queue control packets if the preceding transport send is still busy.
	NUTS_PASS(nng_socket_set_bool(
	    server.socket, NNG_OPT_MQTT_RETRY_QOS_0, true));
#ifdef NNG_SUPP_SQLITE
	conf_sqlite cfg = {
		.enable = true, .flush_mem_threshold = 2, .disk_cache_size = 8
	};
	conf_bridge_node node = { .sqlite = &cfg };
	char             filename[64];
	nng_mqtt_sqlite_option *opt =
	    enable_cache(server.socket, &node, filename, sizeof(filename));
	NUTS_CASE("QoS 0 retry does not persist offline control packets");
	NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_SUBSCRIBE);
	nng_mqtt_msg_set_subscribe_topics(msg, &sub, 1);
	nng_aio_set_msg(aio, msg);
	nng_send_aio(server.socket, aio);
	NUTS_ASSERT(!nng_aio_busy(aio));
	NUTS_FAIL(nng_aio_result(aio), NNG_ECLOSED);
	NUTS_TRUE(nng_aio_get_msg(aio) == NULL);
	NUTS_TRUE(nni_lmq_empty(&opt->offline_cache));

	NUTS_CASE("offline QoS 2 publish starts the batch");
	nng_aio_set_msg(aio, publish_msg(2, 'A'));
	nng_send_aio(server.socket, aio);
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ECLOSED);
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
#endif

	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	read_connect(&server, wire);
	NUTS_CASE("explicit cancellation does not cache a publish");
	nng_aio_set_timeout(aio, 5000);
	nng_aio_set_msg(aio, publish_msg(1, 'X'));
	nng_send_aio(server.socket, aio);
	read_exact(server.stream, wire, packet, sizeof(packet));
	NUTS_ASSERT(packet[0] == 0x32 && packet[14] == 'X');
	nng_aio_cancel(aio);
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ECANCELED);
	NUTS_TRUE(nng_aio_get_msg(aio) == NULL);

	NUTS_CASE("subscription timeouts do not enter the publish cache");
	nng_aio_set_timeout(aio, 100);
	for (unsigned i = 0; i < 2; i++) {
		NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
		if (i == 0) {
			nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_SUBSCRIBE);
			nng_mqtt_msg_set_subscribe_topics(msg, &sub, 1);
		} else {
			nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_UNSUBSCRIBE);
			nng_mqtt_msg_set_unsubscribe_topics(msg, &sub.topic, 1);
		}
		nng_aio_set_msg(aio, msg);
		nng_send_aio(server.socket, aio);
		read_exact(server.stream, wire, packet, sizeof(packet) - i);
		NUTS_TRUE(packet[0] == (i == 0 ? 0x82 : 0xa2));
		nng_aio_wait(aio);
		NUTS_FAIL(nng_aio_result(aio), NNG_ECANCELED);
		NUTS_TRUE(nng_aio_get_msg(aio) == NULL);
	}
#ifdef NNG_SUPP_SQLITE
	NUTS_TRUE(sqlite_get_cache_msg_count(opt) == 0);
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 1);
#endif

	NUTS_CASE("QoS 1 acknowledgment timeout on the reused AIO");
	nng_aio_set_msg(aio, publish_msg(1, 'B'));
	nng_send_aio(server.socket, aio);
	read_exact(server.stream, wire, packet, sizeof(packet));
	NUTS_ASSERT(packet[0] == 0x32 && packet[14] == 'B');
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ECANCELED);
	NUTS_TRUE(nng_aio_get_msg(aio) == NULL);
#ifdef NNG_SUPP_SQLITE
	NUTS_TRUE(sqlite_get_cache_msg_count(opt) == 2);
	for (unsigned i = 0; i < 2; i++) {
		uint32_t len;
		msg = sqlite_get_cache_msg(opt);
		NUTS_ASSERT(msg != NULL);
		uint8_t *payload = nng_mqtt_msg_get_publish_payload(msg, &len);
		NUTS_TRUE(len == 1 && payload[0] == 'A' + i);
		NUTS_TRUE(nng_mqtt_msg_get_publish_qos(msg) == 2 - i);
		nng_msg_free(msg);
	}
#endif
	connack_server_close(&server);
	nng_aio_free(aio);
	nng_aio_free(wire);
#ifdef NNG_SUPP_SQLITE
	NUTS_TRUE(remove(filename) == 0);
#endif
}

NUTS_TESTS = {
	{ "rejected CONNACK fails negotiation",
	    test_rejected_connack_fails_negotiation },
	{ "QoS 0 send rejects invalid arguments",
	    test_qos0_send_rejects_invalid_arguments },
	{ "QoS 0 send wakes on close", test_qos0_send_wakes_on_close },
	{ "QoS 0 sends in order after connect",
	    test_qos0_sends_in_order_after_connect },
	{ "QoS 1 timeout preserves an offline queued send",
	    test_qos1_timeout_preserves_queued_send },
	{ "cancel and reuse a send AIO", test_cancel_and_reuse_send },
#ifdef NNG_SUPP_SQLITE
	{ "full offline cache releases the publish", test_full_offline_cache },
#endif
	{ NULL, NULL },
};
