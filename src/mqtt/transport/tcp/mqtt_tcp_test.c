//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nng/mqtt/mqtt_client.h>
#include <nng/nng.h>
#include <nng/supplemental/util/platform.h>
#ifdef NNG_HAVE_MQTT_BROKER
#include <nng/protocol/mqtt/mqtt_parser.h>
#endif

#include "core/nng_impl.h"

#ifdef NNG_SUPP_SQLITE
#include "mqtt/protocol/mqtt/sqlite_handler.h"
#endif

#include <nuts.h>

#include "mqtt/transport/mqtt_close_test.h"
#include "mqtt/transport/mqtt_io_test.h"

extern bool  nni_mqtt_tcptran_test_has_pipe(void *, bool);
extern void *nni_mqtt_tcptran_test_pipe(void *, nng_stream *, uint8_t);

#define MQTT_V311_NOT_AUTHORIZED 0x05

typedef struct {
	nng_stream_listener *listener;
	nng_socket           socket;
	nng_dialer           dialer;
	nng_aio             *accept_aio;
	nng_aio             *send_aio;
	nng_stream          *stream;
	uint8_t              connack[8];
	size_t               connack_len;
	bool                 fragment;
	int                  lookup_rv;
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
	if (server->fragment) {
		for (size_t i = 0; i < server->connack_len; i++) {
			iov.iov_buf = &server->connack[i];
			iov.iov_len = 1;
			nng_aio_set_iov(server->send_aio, 1, &iov);
			nng_stream_send(server->stream, server->send_aio);
			nng_aio_wait(server->send_aio);
			if (nng_aio_result(server->send_aio) != 0) {
				return;
			}
			nng_msleep(5);
		}
		return;
	}
	iov.iov_buf    = server->connack;
	iov.iov_len    = server->connack_len ? server->connack_len : 4;
	if (nng_aio_set_iov(server->send_aio, 1, &iov) != 0) {
		return;
	}
	nng_stream_send(server->stream, server->send_aio);
}

static void
connack_server_open(connack_server *server, uint8_t version, bool scram)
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

	if (version == MQTT_PROTOCOL_VERSION_v5) {
		NUTS_PASS(nng_mqttv5_client_open(&server->socket));
	} else {
		NUTS_PASS(nng_mqtt_client_open(&server->socket));
	}
	NUTS_PASS(nng_dialer_create(&server->dialer, server->socket, url));
	NUTS_PASS(nng_mqtt_msg_alloc(&connmsg, 0));
	nng_mqtt_msg_set_packet_type(connmsg, NNG_MQTT_CONNECT);
	nng_mqtt_msg_set_connect_proto_version(connmsg, version);
	nng_mqtt_msg_set_connect_clean_session(connmsg, true);
	if (scram) {
		nng_mqtt_msg_set_connect_user_name(connmsg, "user");
		nng_mqtt_msg_set_connect_password(connmsg, "pass");
		NUTS_PASS(nng_dialer_set_bool(
		    server->dialer, NNG_OPT_MQTT_ENABLE_SCRAM, true));
	}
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

	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v311, false);
	NUTS_FAIL(nng_dialer_start(server.dialer, 0), NNG_ECONNREFUSED);
	NUTS_PASS(nng_dialer_get_int(
	    server.dialer, NNG_OPT_MQTT_CONNECT_REASON, &reason));
	NUTS_TRUE(reason == MQTT_V311_NOT_AUTHORIZED);
	connack_server_close(&server);
}

// Connect an MQTT 5 client to a server that answers with the given bytes,
// and return the reason code the dialer recorded. scram turns on SCRAM for
// the CONNECT, which needs a user name and password.
static int
v5_negotiate(const uint8_t *reply, size_t reply_len, bool scram)
{
	connack_server server = { 0 };
	int            reason;

	NUTS_ASSERT(reply_len <= sizeof(server.connack));
	memcpy(server.connack, reply, reply_len);
	server.connack_len = reply_len;

	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v5, scram);
	// A rejected handshake may fail the dial or close the pipe right
	// after it; either way the reason code tells the outcome.
	(void) nng_dialer_start(server.dialer, 0);
	NUTS_PASS(nng_dialer_get_int(
	    server.dialer, NNG_OPT_MQTT_CONNECT_REASON, &reason));

	connack_server_close(&server);
	return (reason);
}

// MQTT 5 allows a CONNACK with a Property Length of 0.
void
test_v5_connack_without_properties(void)
{
	const uint8_t connack[] = { 0x20, 0x03, 0x00, 0x00, 0x00 };
	NUTS_TRUE(v5_negotiate(connack, sizeof(connack), false) == 0);
}

void
test_v5_connack_with_properties(void)
{
	// Receive Maximum = 65534
	const uint8_t connack[] = { 0x20, 0x06, 0x00, 0x00, 0x03, 0x21, 0xff,
		0xfe };
	NUTS_TRUE(v5_negotiate(connack, sizeof(connack), false) == 0);
}

// Without enhanced authentication the server must not send AUTH, and an
// AUTH must never complete the handshake as if it were a CONNACK.
void
test_v5_auth_instead_of_connack(void)
{
	const uint8_t auth[]       = { 0xf0, 0x02, 0x18, 0x00 };
	const uint8_t auth_props[] = { 0xf0, 0x05, 0x18, 0x03, 0x1f, 0x00,
		0x00 };
	NUTS_TRUE(v5_negotiate(auth, sizeof(auth), false) != 0);
	NUTS_TRUE(v5_negotiate(auth_props, sizeof(auth_props), false) != 0);
}

#ifdef SUPP_SCRAM
// With SCRAM the CONNACK must carry the server-final message.
void
test_v5_scram_connack_without_properties(void)
{
	const uint8_t connack[] = { 0x20, 0x03, 0x00, 0x00, 0x00 };
	NUTS_TRUE(v5_negotiate(connack, sizeof(connack), true) != 0);
}
#endif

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

	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v311, false);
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
test_ack_results(uint8_t version)
{
	enum { V311 = MQTT_PROTOCOL_VERSION_v311, V5 = MQTT_PROTOCOL_VERSION_v5 };
	static const struct {
		uint8_t version;
		uint8_t ack[8];
		int     result;
	} cases[] = {
		{ V311, { CMD_PUBACK, 2 }, 0 },
		{ V311, { CMD_PUBCOMP, 2 }, 0 },
		{ V311, { CMD_SUBACK, 4, 0, 0, 1, 0x80 }, NNG_EPROTO },
		{ V311, { CMD_UNSUBACK, 2 }, 0 },
		{ V5, { CMD_PUBACK, 2 }, 0 },
		{ V5, { CMD_PUBACK, 3, 0, 0, NO_MATCHING_SUBSCRIBERS }, 0 },
		{ V5, { CMD_PUBACK, 3, 0, 0, NOT_AUTHORIZED }, NNG_EPROTO },
		{ V5, { CMD_PUBCOMP, 4, 0, 0, PACKET_IDENTIFIER_NOT_FOUND, 0 }, NNG_EPROTO },
		{ V5, { CMD_SUBACK, 5, 0, 0, 0, 1, 2 }, 0 },
		{ V5, { CMD_SUBACK, 5, 0, 0, 0, 1, NOT_AUTHORIZED }, NNG_EPROTO },
		{ V5, { CMD_UNSUBACK, 5, 0, 0, 0, 0, NO_SUBSCRIPTION_EXISTED }, 0 },
		{ V5, { CMD_UNSUBACK, 5, 0, 0, 0, 0, NOT_AUTHORIZED }, NNG_EPROTO },
	};
	connack_server server = {
		.connack = { CMD_CONNACK, version == V5 ? 3 : 2, 0, 0, 0 },
		.connack_len = version == V5 ? 5 : 4,
	};
	nng_mqtt_topic topics[] = {
		{ 1, (uint8_t *) "a" }, { 1, (uint8_t *) "b" },
	};
	nng_mqtt_topic_qos subs[] = {
		{ .topic = topics[0], .qos = 1 }, { .topic = topics[1], .qos = 2 },
	};
	nng_aio *aio, *wire;
	connack_server_open(&server, version, false);
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(aio, 3000);
	nng_aio_set_timeout(wire, 3000);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_ASSERT(nng_aio_result(server.accept_aio) == 0 && server.stream != NULL);
	read_connect(&server, wire);
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(cases); i++) {
		if (cases[i].version != version) {
			continue;
		}
		nng_msg *msg;
		uint8_t  ack[8], buf[64];
		memcpy(ack, cases[i].ack, sizeof(ack));
		bool sub = ack[0] == CMD_SUBACK || ack[0] == CMD_UNSUBACK;
		if (!sub) {
			msg = publish_msg(ack[0] == CMD_PUBCOMP ? 2 : 1, 'A');
		} else {
			NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
			if (ack[0] == CMD_SUBACK) {
				nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_SUBSCRIBE);
				nng_mqtt_msg_set_subscribe_topics(msg, subs, 2);
			} else {
				nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_UNSUBSCRIBE);
				nng_mqtt_msg_set_unsubscribe_topics(msg, topics, 2);
			}
		}
		nng_aio_set_msg(aio, msg);
		nng_send_aio(server.socket, aio);
		NUTS_ASSERT(nng_aio_busy(aio));
		size_t offset = sub ? 0 : 2 + strlen("out/test");
		read_exact(server.stream, wire, buf, 2);
		NUTS_ASSERT(buf[1] >= offset + 2 && buf[1] <= sizeof(buf));
		read_exact(server.stream, wire, buf, buf[1]);
		memcpy(ack + 2, buf + offset, 2);
		if (ack[0] == CMD_PUBCOMP) {
			uint8_t pubrec[] = { CMD_PUBREC, 2, 0, 0 };
			memcpy(pubrec + 2, ack + 2, 2);
			NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(
			    server.stream, pubrec, sizeof(pubrec))));
			read_exact(server.stream, wire, buf, 2);
			NUTS_ASSERT(buf[0] == (CMD_PUBREL | 2) &&
			    buf[1] >= 2 && buf[1] <= sizeof(buf));
			read_exact(server.stream, wire, buf, buf[1]);
			NUTS_ASSERT(memcmp(buf, pubrec + 2, 2) == 0);
		}
		NUTS_PASS(nuts_stream_wait(
		    nuts_stream_send_start(server.stream, ack, ack[1] + 2)));
		nng_aio_wait(aio);
		NUTS_TRUE(nng_aio_result(aio) == cases[i].result);
		msg = nng_aio_get_msg(aio);
		NUTS_TRUE(sub ? msg != NULL && nng_msg_get_type(msg) == ack[0]
		              : msg == NULL);
		nng_aio_set_msg(aio, NULL);
		nng_msg_free(msg);
	}
	nng_aio_free(aio);
	nng_aio_free(wire);
	connack_server_close(&server);
}

static void
test_client_ack_results(void)
{
	test_ack_results(MQTT_PROTOCOL_VERSION_v311);
	test_ack_results(MQTT_PROTOCOL_VERSION_v5);
}

static void
test_offline_subscriptions(void)
{
	static const struct {
		nng_mqtt_packet_type type;
		int                  result;
	} cases[] = {
		{ NNG_MQTT_SUBSCRIBE, NNG_ETIMEDOUT },
		{ NNG_MQTT_UNSUBSCRIBE, NNG_ETIMEDOUT },
		{ NNG_MQTT_SUBSCRIBE, NNG_ECANCELED },
		{ NNG_MQTT_UNSUBSCRIBE, NNG_ECANCELED },
		{ NNG_MQTT_SUBSCRIBE, 0 },
	};
	connack_server server = {
		.connack     = { CMD_CONNACK, 2, 0, 0 },
	};
	nng_mqtt_topic_qos sub = {
		.topic = { .buf = (uint8_t *) "a", .length = 1 }, .qos = 1
	};
	nng_aio *aio, *wire;
	nng_ctx  ctx;
	nng_msg *msg;

	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v311, false);
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);

	NUTS_CASE("closing an offline context releases both operations");
	NUTS_PASS(nng_ctx_open(&ctx, server.socket));
	NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_SUBSCRIBE);
	nng_mqtt_msg_set_subscribe_topics(msg, &sub, 1);
	nng_aio_set_msg(aio, msg);
	nng_ctx_recv(ctx, wire);
	nng_ctx_send(ctx, aio);
	NUTS_PASS(nng_ctx_close(ctx));
	NUTS_ASSERT(!nng_aio_busy(aio) && !nng_aio_busy(wire));
	NUTS_FAIL(nng_aio_result(aio), NNG_ECLOSED);
	NUTS_FAIL(nng_aio_result(wire), NNG_ECLOSED);
	nng_msg_free(nng_aio_get_msg(aio));

	// Each request must release the same offline queue slot and AIO.
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(cases); i++) {
		int result = cases[i].result;

		NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
		nng_mqtt_msg_set_packet_type(msg, cases[i].type);
		if (cases[i].type == NNG_MQTT_SUBSCRIBE) {
			nng_mqtt_msg_set_subscribe_topics(msg, &sub, 1);
		} else {
			nng_mqtt_msg_set_unsubscribe_topics(msg, &sub.topic, 1);
		}
		nng_aio_set_msg(aio, msg);
		nng_aio_set_timeout(aio, result == NNG_ETIMEDOUT ? 20 : 3000);
		nng_send_aio(server.socket, aio);
		if (result == NNG_ECANCELED) {
			nng_aio_cancel(aio);
		} else if (result == 0) {
			uint8_t packet[8];
			uint8_t ack[] = { CMD_SUBACK, 3, 0, 0, 1 };
			NUTS_CASE("queued SUBSCRIBE completes after connecting");
			NUTS_ASSERT(nng_aio_busy(aio));
			NUTS_PASS(nng_dialer_start(server.dialer, 0));
			nng_aio_wait(server.accept_aio);
			NUTS_ASSERT(server.stream != NULL);
			read_connect(&server, wire);
			read_exact(server.stream, wire, packet, sizeof(packet));
			NUTS_ASSERT(packet[0] == 0x82 && packet[6] == 'a');
			memcpy(ack + 2, packet + 2, 2);
			NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(
			    server.stream, ack, sizeof(ack))));
		}
		// A missing cancel callback must fail the test instead of hanging.
		uint64_t deadline = nuts_clock() + 3000;
		while (nng_aio_busy(aio) && nuts_clock() < deadline) {
			NUTS_SLEEP(1);
		}
		NUTS_ASSERT(!nng_aio_busy(aio));
		NUTS_TRUE(nng_aio_result(aio) == result);
		msg = nng_aio_get_msg(aio);
		NUTS_TRUE(result != 0 ? msg == NULL
		                      : msg != NULL && nng_msg_get_type(msg) == CMD_SUBACK);
		nng_msg_free(msg);
	}
	connack_server_close(&server);
	nng_aio_free(aio);
	nng_aio_free(wire);
}

#ifdef NNG_HAVE_MQTT_BROKER
typedef struct {
	nng_ctx ctx;
	nni_aio next;
} bridge_receiver;

static void
recv_on_disconnect(void *arg)
{
	bridge_receiver *receiver = arg;
	nng_ctx_recv(receiver->ctx, &receiver->next);
}

static void
test_recv_on_disconnect(void)
{
	connack_server server = {
		.connack = { CMD_CONNACK, 2, 0, 0 },
	};
	bridge_receiver receiver;
	nni_aio         notify;
	nng_msg        *msg;

	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v311, false);
	NUTS_PASS(nng_ctx_open(&receiver.ctx, server.socket));
	NUTS_ASSERT(nng_dialer_start(server.dialer, 0) == 0);
	nng_aio_wait(server.accept_aio);
	NUTS_ASSERT(nng_ctx_recvmsg(receiver.ctx, &msg, 0) == 0);
	NUTS_TRUE(nni_msg_get_cmd_type(msg) == CMD_CONNACK);
	conn_param_free(nni_msg_get_conn_param(msg));
	nng_msg_free(msg);

	nni_aio_init(&receiver.next, NULL, NULL);
	nni_aio_init(&notify, recv_on_disconnect, &receiver);
	nng_ctx_recv(receiver.ctx, &notify);
	nng_stream_close(server.stream);
	// The notification callback must be able to rearm the same context.
	uint64_t deadline = nuts_clock() + 3000;
	while (nng_aio_busy(&notify) && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_ASSERT(!nng_aio_busy(&notify));
	NUTS_FAIL(nng_aio_result(&notify), NNG_ECONNSHUT);
	msg = nng_aio_get_msg(&notify);
	NUTS_ASSERT(msg != NULL &&
	    nni_msg_get_cmd_type(msg) == CMD_DISCONNECT_EV);
	conn_param_free(nni_msg_get_conn_param(msg));
	nng_msg_free(msg);
	NUTS_ASSERT(nng_aio_busy(&receiver.next));
	NUTS_PASS(nng_ctx_close(receiver.ctx));
	NUTS_FAIL(nng_aio_result(&receiver.next), NNG_ECLOSED);
	nni_aio_fini(&notify);
	nni_aio_fini(&receiver.next);
	connack_server_close(&server);
}
#endif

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
	connack_server server = {
		.connack     = { 0x20, 0x02, 0, 0 },
		.connack_len = 4,
	};
	nng_aio *unacked, *queued, *wire;
	uint8_t publish[15]; // Header, "out/test", packet ID and one payload byte.
	uint8_t ack[] = { 0x40, 2, 0, 0 };
	int rv;

	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v311, false);
	NUTS_PASS(nng_aio_alloc(&unacked, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&queued, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&wire, NULL, NULL));
	nng_aio_set_timeout(wire, 3000);
	NUTS_PASS(nng_dialer_set_ms(server.dialer, NNG_OPT_RECONNMINT, 20));
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	nng_aio_wait(server.accept_aio);
	NUTS_ASSERT(nng_aio_result(server.accept_aio) == 0 && server.stream != NULL);
	nng_aio_wait(server.send_aio);
	NUTS_PASS(nng_aio_result(server.send_aio));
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
	NUTS_TRUE(nng_aio_get_msg(unacked) == NULL);
	NUTS_TRUE(nng_aio_get_prov_data(unacked) == NULL);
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
	NUTS_TRUE(nng_aio_get_msg(queued) == NULL);
	NUTS_TRUE(nng_aio_get_prov_data(queued) == NULL);

done:
	connack_server_close(&server);
	nng_msg_free(nng_aio_get_msg(queued));
	nng_aio_free(unacked);
	nng_aio_free(queued);
	nng_aio_free(wire);
}

static void
test_close_during_io(void)
{
	mqtt_test_close_io("mqtt-tcp://127.0.0.1:1883",
	    nni_mqtt_tcptran_test_pipe);
}

static const mqtt_close_config tcp_config = {
	.has_pipe = nni_mqtt_tcptran_test_has_pipe,
};

static void
test_close_while_receiving(void)
{
	close_while_receiving(&tcp_config, 200);
}

static void
test_close_while_negotiating(void)
{
	close_while_negotiating(&tcp_config, false);
}

static void
test_close_unmatched_pipe(void)
{
	close_while_negotiating(&tcp_config, true);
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
	nng_msg *msg = publish_msg(1, 'Y');
	NUTS_FAIL(nng_sendmsg(sock, msg, 0), NNG_ECLOSED);
	NUTS_TRUE(!nni_msg_shared(msg));
	NUTS_TRUE(nni_lmq_empty(&opt->offline_cache));
	nng_msg_free(msg);
	NUTS_CLOSE(sock);
	nng_aio_free(aio);
	NUTS_TRUE(remove(filename) == 0);
}
#endif

static void
test_offline_nonblock(void)
{
	nng_socket sock;
	nng_msg   *msg = publish_msg(1, 'A');

	NUTS_PASS(nng_mqtt_client_open(&sock));
	NUTS_FAIL(nng_sendmsg(sock, msg, NNG_FLAG_NONBLOCK), NNG_EAGAIN);
	NUTS_TRUE(nng_mqtt_msg_get_publish_qos(msg) == 1);
	nng_msg_free(msg);
	NUTS_CLOSE(sock);
}

static void
lookup_on_send_close(void *arg)
{
	connack_server *server = arg;
	nng_duration    timeout;

	server->lookup_rv = nng_socket_get_ms(
	    server->socket, NNG_OPT_SENDTIMEO, &timeout);
}

static void
test_sendmsg_errors(void)
{
	connack_server server = { .connack = { 0x20, 0x02, 0, 0 } };
	nng_msg *msg;
	nni_aio  pending, async_send;

	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v311, false);
	NUTS_PASS(nng_socket_set_ms(
	    server.socket, NNG_OPT_MQTT_RETRY_INTERVAL, 60000));

	NUTS_CASE("MQTT 3.1.1 cannot encode AUTH");
	NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_AUTH);
	NUTS_FAIL(nng_sendmsg(server.socket, msg, 0), NNG_EPROTO);
	NUTS_TRUE(nng_mqtt_msg_get_packet_type(msg) == NNG_MQTT_AUTH);
	nng_msg_free(msg);

#ifdef NNG_SUPP_SQLITE
	conf_sqlite cfg = {
		.enable = true, .flush_mem_threshold = 4, .disk_cache_size = 8
	};
	conf_bridge_node node = { .sqlite = &cfg };
	char             filename[64];
	nng_mqtt_sqlite_option *opt =
	    enable_cache(server.socket, &node, filename, sizeof(filename));

	NUTS_CASE("offline cache holds a separate reference");
	msg = publish_msg(1, 'A');
	NUTS_FAIL(nng_sendmsg(server.socket, msg, 0), NNG_ECLOSED);
	NUTS_ASSERT(nni_msg_shared(msg));
	nng_msg_free(msg);
#endif
	NUTS_PASS(nng_dialer_start(server.dialer, 0));

	NUTS_CASE("unsupported outgoing packet");
	NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_PINGRESP);
	NUTS_FAIL(nng_sendmsg(server.socket, msg, 0), NNG_EPROTO);
	NUTS_TRUE(nng_mqtt_msg_get_packet_type(msg) == NNG_MQTT_PINGRESP);
	nng_msg_free(msg);

	NUTS_CASE("nonblocking send cannot wait for an ACK");
	msg = publish_msg(1, 'B');
	NUTS_FAIL(nng_sendmsg(server.socket, msg, NNG_FLAG_NONBLOCK), NNG_EAGAIN);
	NUTS_TRUE(nng_mqtt_msg_get_publish_qos(msg) == 1);
	nng_msg_free(msg);

	NUTS_CASE("nonblocking context send also preserves its request");
	nng_ctx ctx;
	NUTS_PASS(nng_ctx_open(&ctx, server.socket));
	msg = publish_msg(1, 'X');
	NUTS_FAIL(nng_ctx_sendmsg(ctx, msg, NNG_FLAG_NONBLOCK), NNG_EAGAIN);
	NUTS_TRUE(nng_mqtt_msg_get_publish_qos(msg) == 1);
	nng_msg_free(msg);
	NUTS_PASS(nng_ctx_close(ctx));

	NUTS_CASE("ACK timeout");
	NUTS_PASS(nng_socket_set_ms(server.socket, NNG_OPT_SENDTIMEO, 100));
	msg = publish_msg(1, 'C');
	NUTS_FAIL(nng_sendmsg(server.socket, msg, 0), NNG_ECANCELED);
	NUTS_TRUE(nng_mqtt_msg_get_publish_qos(msg) == 1);
#ifdef NNG_SUPP_SQLITE
	NUTS_ASSERT(nni_msg_shared(msg));
	NUTS_TRUE(nni_lmq_len(&opt->offline_cache) == 2);
#endif
	nng_msg_free(msg);

	NUTS_CASE("close with an unacknowledged sendmsg");
	// Use the same AIO as sendmsg so we can close before waiting.
	msg = publish_msg(1, 'D');
	nni_aio_init_sendmsg(&pending, msg);
	nng_send_aio(server.socket, &pending);
	NUTS_ASSERT(nng_aio_busy(&pending));
	// An async completion can query the same socket during close.
	nni_aio_init(&async_send, lookup_on_send_close, &server);
	nni_aio_set_msg(&async_send, publish_msg(1, 'E'));
	nng_send_aio(server.socket, &async_send);
	NUTS_ASSERT(nng_aio_busy(&async_send));
	connack_server_close(&server);
	nni_aio_wait(&async_send);
	NUTS_FAIL(server.lookup_rv, NNG_ECLOSED);
	NUTS_FAIL(nni_aio_result(&async_send), NNG_ECLOSED);
	NUTS_NULL(nni_aio_get_msg(&async_send));
	nni_aio_fini(&async_send);
	nni_aio_wait(&pending);
	NUTS_FAIL(nni_aio_result(&pending), NNG_ECLOSED);
	NUTS_TRUE(nni_aio_get_msg(&pending) == msg);
	nni_aio_fini(&pending);
	nng_msg_free(msg);
#ifdef NNG_SUPP_SQLITE
	NUTS_TRUE(remove(filename) == 0);
#endif
}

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

	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v311, false);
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

static void
test_fragmented_connack(void)
{
	connack_server server = {
		.connack = { 0x20, 6, 0, 0, 3, 0x21, 0xff, 0xfe },
		.connack_len = 8,
		.fragment = true,
	};
	int reason;
	connack_server_open(&server, MQTT_PROTOCOL_VERSION_v5, false);
	NUTS_PASS(nng_dialer_start(server.dialer, 0));
	NUTS_PASS(nng_dialer_get_int(
	    server.dialer, NNG_OPT_MQTT_CONNECT_REASON, &reason));
	NUTS_TRUE(reason == 0);
	connack_server_close(&server);
}

NUTS_TESTS = {
	{ "v5 CONNACK without properties", test_v5_connack_without_properties },
	{ "v5 CONNACK with properties", test_v5_connack_with_properties },
	{ "v5 AUTH instead of CONNACK", test_v5_auth_instead_of_connack },
#ifdef SUPP_SCRAM
	{ "v5 SCRAM CONNACK without properties",
	    test_v5_scram_connack_without_properties },
#endif
	{ "close during I/O completion", test_close_during_io },
	{ "close while receiving", test_close_while_receiving },
	{ "close while negotiating", test_close_while_negotiating },
	{ "close unmatched pipe", test_close_unmatched_pipe },
	{ "client ACK results", test_client_ack_results },
	{ "fragmented CONNACK", test_fragmented_connack },
	{ "rejected CONNACK fails negotiation",
	    test_rejected_connack_fails_negotiation },
	{ "QoS 0 send rejects invalid arguments",
	    test_qos0_send_rejects_invalid_arguments },
	{ "QoS 0 send wakes on close", test_qos0_send_wakes_on_close },
	{ "QoS 0 sends in order after connect",
	    test_qos0_sends_in_order_after_connect },
	{ "offline subscription timeout, cancel and reconnect",
	    test_offline_subscriptions },
#ifdef NNG_HAVE_MQTT_BROKER
	{ "bridge receive from disconnect callback", test_recv_on_disconnect },
#endif
	{ "QoS 1 timeout preserves an offline queued send",
	    test_qos1_timeout_preserves_queued_send },
	{ "cancel and reuse a send AIO", test_cancel_and_reuse_send },
	{ "offline nonblocking publish", test_offline_nonblock },
	{ "sendmsg errors preserve caller ownership", test_sendmsg_errors },
#ifdef NNG_SUPP_SQLITE
	{ "full offline cache releases the publish", test_full_offline_cache },
#endif
	{ NULL, NULL },
};
