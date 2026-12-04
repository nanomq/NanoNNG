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

#include <nuts.h>

#define MQTT_V311_NOT_AUTHORIZED 0x05

typedef struct {
	nng_aio    *accept_aio;
	nng_aio    *send_aio;
	nng_stream *stream;
	uint8_t     connack[8];
	size_t      connack_len;
} reject_server;

static void
reject_server_accept_cb(void *arg)
{
	reject_server *server = arg;
	nng_iov        iov;

	if (nng_aio_result(server->accept_aio) != 0) {
		return;
	}
	server->stream = nng_aio_get_output(server->accept_aio, 0);
	iov.iov_buf    = server->connack;
	iov.iov_len    = server->connack_len;
	if (nng_aio_set_iov(server->send_aio, 1, &iov) != 0) {
		return;
	}
	nng_stream_send(server->stream, server->send_aio);
}

void
test_rejected_connack_fails_negotiation(void)
{
	reject_server server = {
		.connack     = { 0x20, 0x02, 0x00, MQTT_V311_NOT_AUTHORIZED },
		.connack_len = 4,
	};
	nng_stream_listener *listener = NULL;
	nng_socket           socket;
	nng_dialer           dialer;
	nng_msg             *connmsg = NULL;
	char                 url[64];
	int                  port;
	int                  reason;

	NUTS_PASS(nng_aio_alloc(
	    &server.accept_aio, reject_server_accept_cb, &server));
	NUTS_PASS(nng_aio_alloc(&server.send_aio, NULL, NULL));
	NUTS_PASS(nng_stream_listener_alloc(&listener, "tcp://127.0.0.1"));
	NUTS_PASS(nng_stream_listener_listen(listener));
	NUTS_PASS(nng_stream_listener_get_int(
	    listener, NNG_OPT_TCP_BOUND_PORT, &port));
	snprintf(url, sizeof(url), "mqtt-tcp://127.0.0.1:%d", port);

	NUTS_PASS(nng_mqtt_client_open(&socket));
	NUTS_PASS(nng_dialer_create(&dialer, socket, url));
	NUTS_PASS(nng_mqtt_msg_alloc(&connmsg, 0));
	nng_mqtt_msg_set_packet_type(connmsg, NNG_MQTT_CONNECT);
	nng_mqtt_msg_set_connect_proto_version(
	    connmsg, MQTT_PROTOCOL_VERSION_v311);
	nng_mqtt_msg_set_connect_clean_session(connmsg, true);
	NUTS_PASS(nng_dialer_set_ptr(dialer, NNG_OPT_MQTT_CONNMSG, connmsg));

	nng_stream_listener_accept(listener, server.accept_aio);
	NUTS_FAIL(nng_dialer_start(dialer, 0), NNG_ECONNREFUSED);
	NUTS_PASS(
	    nng_dialer_get_int(dialer, NNG_OPT_MQTT_CONNECT_REASON, &reason));
	NUTS_TRUE(reason == MQTT_V311_NOT_AUTHORIZED);

	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	nng_aio_wait(server.send_aio);
	NUTS_PASS(nng_aio_result(server.send_aio));

	NUTS_PASS(nng_dialer_close(dialer));
	NUTS_PASS(nng_close(socket));
	nng_stream_listener_close(listener);
	if (server.stream != NULL) {
		nng_stream_close(server.stream);
		nng_stream_free(server.stream);
	}
	nng_stream_listener_free(listener);
	nng_aio_free(server.send_aio);
	nng_aio_free(server.accept_aio);
}

// Connect an MQTT 5 client to a server that answers with the given bytes,
// and return the reason code the dialer recorded. scram turns on SCRAM for
// the CONNECT, which needs a user name and password.
static int
v5_negotiate(const uint8_t *reply, size_t reply_len, bool scram)
{
	reject_server        server = { 0 };
	nng_stream_listener *listener = NULL;
	nng_socket           socket;
	nng_dialer           dialer;
	nng_msg             *connmsg = NULL;
	char                 url[64];
	int                  port;
	int                  reason;

	NUTS_TRUE(reply_len <= sizeof(server.connack));
	memcpy(server.connack, reply, reply_len);
	server.connack_len = reply_len;

	NUTS_PASS(nng_aio_alloc(
	    &server.accept_aio, reject_server_accept_cb, &server));
	NUTS_PASS(nng_aio_alloc(&server.send_aio, NULL, NULL));
	NUTS_PASS(nng_stream_listener_alloc(&listener, "tcp://127.0.0.1"));
	NUTS_PASS(nng_stream_listener_listen(listener));
	NUTS_PASS(nng_stream_listener_get_int(
	    listener, NNG_OPT_TCP_BOUND_PORT, &port));
	snprintf(url, sizeof(url), "mqtt-tcp://127.0.0.1:%d", port);

	NUTS_PASS(nng_mqttv5_client_open(&socket));
	NUTS_PASS(nng_dialer_create(&dialer, socket, url));
	NUTS_PASS(nng_mqtt_msg_alloc(&connmsg, 0));
	nng_mqtt_msg_set_packet_type(connmsg, NNG_MQTT_CONNECT);
	nng_mqtt_msg_set_connect_proto_version(
	    connmsg, MQTT_PROTOCOL_VERSION_v5);
	nng_mqtt_msg_set_connect_clean_session(connmsg, true);
	if (scram) {
		nng_mqtt_msg_set_connect_user_name(connmsg, "user");
		nng_mqtt_msg_set_connect_password(connmsg, "pass");
		NUTS_PASS(nng_dialer_set_bool(
		    dialer, NNG_OPT_MQTT_ENABLE_SCRAM, true));
	}
	NUTS_PASS(nng_dialer_set_ptr(dialer, NNG_OPT_MQTT_CONNMSG, connmsg));

	nng_stream_listener_accept(listener, server.accept_aio);
	// A rejected handshake may fail the dial or close the pipe right
	// after it; either way the reason code tells the outcome.
	(void) nng_dialer_start(dialer, 0);
	NUTS_PASS(
	    nng_dialer_get_int(dialer, NNG_OPT_MQTT_CONNECT_REASON, &reason));

	nng_aio_wait(server.accept_aio);
	NUTS_PASS(nng_aio_result(server.accept_aio));
	nng_aio_wait(server.send_aio);
	NUTS_PASS(nng_aio_result(server.send_aio));

	NUTS_PASS(nng_dialer_close(dialer));
	NUTS_PASS(nng_close(socket));
	nng_stream_listener_close(listener);
	if (server.stream != NULL) {
		nng_stream_close(server.stream);
		nng_stream_free(server.stream);
	}
	nng_stream_listener_free(listener);
	nng_aio_free(server.send_aio);
	nng_aio_free(server.accept_aio);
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

NUTS_TESTS = {
	{ "rejected CONNACK fails negotiation",
	    test_rejected_connack_fails_negotiation },
	{ "v5 CONNACK without properties", test_v5_connack_without_properties },
	{ "v5 CONNACK with properties", test_v5_connack_with_properties },
	{ "v5 AUTH instead of CONNACK", test_v5_auth_instead_of_connack },
#ifdef SUPP_SCRAM
	{ "v5 SCRAM CONNACK without properties",
	    test_v5_scram_connack_without_properties },
#endif
	{ NULL, NULL },
};
