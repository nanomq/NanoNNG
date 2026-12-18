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

#include <nuts.h>

#include "core/nng_impl.h"
#include "core/sockimpl.h"

extern bool nni_mqtt_tcptran_test_has_waiting_pipe(void *);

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
	iov.iov_len    = server->connack_len;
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
		.connack     = { 0x20, 0x02, 0x00, MQTT_V311_NOT_AUTHORIZED },
		.connack_len = 4,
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
qos1_publish(uint8_t payload)
{
	nng_msg *msg;
	NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_PUBLISH);
	nng_mqtt_msg_set_publish_qos(msg, 1);
	NUTS_PASS(nng_mqtt_msg_set_publish_topic(msg, "out/test"));
	NUTS_PASS(nng_mqtt_msg_set_publish_payload(msg, &payload, 1));
	return msg;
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
	nng_aio_set_msg(unacked, qos1_publish('A'));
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
	nng_aio_set_msg(queued, qos1_publish('B'));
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

// The test below closes a client while it receives. Closing the pipe while
// a packet is half received used to strand the protocol's receive: the
// transport asked for the rest of the packet on an aio that the close had
// already shut, which never calls back, and nng_close() waited forever.

#define CLOSE_ROUNDS 200

static const uint8_t peer_connack[] = { 0x20, 0x02, 0x00, 0x00 };
// PUBLISH, QoS 0, topic "t", payload "abc"
static const uint8_t peer_publish[] = { 0x30, 0x06, 0x00, 0x01, 't', 'a',
	'b', 'c' };

// A stand-in for a broker. It answers the CONNECT with a CONNACK and then
// sends QoS 0 PUBLISH packets without pause, so that the client always has
// a receive in progress.
typedef struct {
	nng_stream_listener *listener;
	nng_aio             *accept_aio;
	nng_aio             *send_aio;
	nng_stream          *stream;
	nng_mtx             *mtx;
	const uint8_t       *cur;
	size_t               left;
	bool                 publishing; // the CONNACK is out
	size_t               sent; // bytes sent after the CONNACK
	uint8_t              out[4096];
} peer;

static void
peer_send(peer *p)
{
	nng_iov iov;

	iov.iov_buf = (void *) p->cur;
	iov.iov_len = p->left;
	if (nng_aio_set_iov(p->send_aio, 1, &iov) != 0) {
		return;
	}
	nng_stream_send(p->stream, p->send_aio);
}

static void
peer_send_cb(void *arg)
{
	peer  *p = arg;
	size_t n;

	// An error ends the traffic; the test notices through the counters.
	if (nng_aio_result(p->send_aio) != 0) {
		return;
	}
	// A short write must not break the packet framing.
	n = nng_aio_count(p->send_aio);
	p->cur += n;
	p->left -= n;
	if (p->publishing) {
		nng_mtx_lock(p->mtx);
		p->sent += n;
		nng_mtx_unlock(p->mtx);
	}
	if (p->left == 0) {
		// The CONNACK or a whole buffer of publishes is out.
		p->publishing = true;
		p->cur        = p->out;
		p->left       = sizeof(p->out);
	}
	peer_send(p);
}

static void
peer_accept_cb(void *arg)
{
	peer *p = arg;

	if (nng_aio_result(p->accept_aio) != 0) {
		return;
	}
	p->stream = nng_aio_get_output(p->accept_aio, 0);
	p->cur    = peer_connack;
	p->left   = sizeof(peer_connack);
	peer_send(p);
}

static peer *
peer_start(char *url, size_t url_size)
{
	peer *p;
	int   port;

	NUTS_TRUE((p = nng_alloc(sizeof(*p))) != NULL);
	memset(p, 0, sizeof(*p));
	for (size_t n = 0; n < sizeof(p->out); n += sizeof(peer_publish)) {
		memcpy(p->out + n, peer_publish, sizeof(peer_publish));
	}
	NUTS_PASS(nng_mtx_alloc(&p->mtx));
	NUTS_PASS(nng_aio_alloc(&p->accept_aio, peer_accept_cb, p));
	NUTS_PASS(nng_aio_alloc(&p->send_aio, peer_send_cb, p));
	NUTS_PASS(nng_stream_listener_alloc(&p->listener, "tcp://127.0.0.1"));
	NUTS_PASS(nng_stream_listener_listen(p->listener));
	NUTS_PASS(nng_stream_listener_get_int(
	    p->listener, NNG_OPT_TCP_BOUND_PORT, &port));
	snprintf(url, url_size, "mqtt-tcp://127.0.0.1:%d", port);
	nng_stream_listener_accept(p->listener, p->accept_aio);
	return (p);
}

// Wait until the peer has sent at least want bytes of publishes.
static bool
peer_wait_sent(peer *p, size_t want)
{
	for (int i = 0; i < 5000; i++) {
		size_t have;
		nng_mtx_lock(p->mtx);
		have = p->sent;
		nng_mtx_unlock(p->mtx);
		if (have >= want) {
			return (true);
		}
		nng_msleep(1);
	}
	return (false);
}

static void
peer_stop(peer *p)
{
	nng_stream_listener_close(p->listener);
	nng_aio_stop(p->accept_aio);
	if (p->stream != NULL) {
		nng_stream_close(p->stream);
	}
	nng_aio_stop(p->send_aio);
	if (p->stream != NULL) {
		nng_stream_free(p->stream);
	}
	nng_stream_listener_free(p->listener);
	nng_aio_free(p->send_aio);
	nng_aio_free(p->accept_aio);
	nng_mtx_free(p->mtx);
	nng_free(p, sizeof(*p));
}

static nng_dialer
client_connect(nng_socket *socket, const char *url, int flags)
{
	nng_dialer dialer;
	nng_msg   *connmsg = NULL;

	NUTS_PASS(nng_mqtt_client_open(socket));
	NUTS_PASS(nng_dialer_create(&dialer, *socket, url));
	NUTS_PASS(nng_mqtt_msg_alloc(&connmsg, 0));
	nng_mqtt_msg_set_packet_type(connmsg, NNG_MQTT_CONNECT);
	nng_mqtt_msg_set_connect_proto_version(
	    connmsg, MQTT_PROTOCOL_VERSION_v311);
	nng_mqtt_msg_set_connect_clean_session(connmsg, true);
	NUTS_PASS(nng_dialer_set_ptr(dialer, NNG_OPT_MQTT_CONNMSG, connmsg));
	NUTS_PASS(nng_dialer_start(dialer, flags));
	return (dialer);
}

typedef struct {
	nng_socket socket;
	nng_mtx   *mtx;
	nng_cv    *cv;
	bool       done;
	int        rv;
} closer;

static void
closer_thread(void *arg)
{
	closer *c = arg;
	int     rv;

	rv = nng_close(c->socket);
	nng_mtx_lock(c->mtx);
	c->rv   = rv;
	c->done = true;
	nng_cv_wake(c->cv);
	nng_mtx_unlock(c->mtx);
}

// Close the socket on another thread and give up when it does not return.
static void
close_or_abort(nng_socket socket)
{
	closer      c = { .socket = socket };
	nng_thread *thr;
	nng_time    deadline;

	NUTS_PASS(nng_mtx_alloc(&c.mtx));
	NUTS_PASS(nng_cv_alloc(&c.cv, c.mtx));
	NUTS_PASS(nng_thread_create(&thr, closer_thread, &c));
	deadline = nng_clock() + 10000;
	nng_mtx_lock(c.mtx);
	while (!c.done) {
		if (nng_cv_until(c.cv, deadline) == NNG_ETIMEDOUT) {
			break;
		}
	}
	if (!c.done) {
		// The closing thread cannot be joined, so there is no way
		// to carry on.
		fprintf(stderr,
		    "nng_close() did not return within 10 seconds\n");
		abort();
	}
	nng_mtx_unlock(c.mtx);
	nng_thread_destroy(thr);
	NUTS_PASS(c.rv);
	nng_cv_free(c.cv);
	nng_mtx_free(c.mtx);
}

void
test_close_while_receiving(void)
{
	for (int i = 0; i < CLOSE_ROUNDS; i++) {
		peer      *p;
		nng_socket socket;
		char       url[64];

		p = peer_start(url, sizeof(url));
		client_connect(&socket, url, 0);
		// The publishes are flowing ...
		NUTS_TRUE(peer_wait_sent(p, sizeof(p->out)));
		// ... and the close lands somewhere in them.
		nng_msleep(i % 4);
		close_or_abort(socket);
		peer_stop(p);
	}
}

static void
close_while_negotiating(bool cancel)
{
	for (size_t len = cancel ? sizeof(peer_connack) : 0;
	     len <= sizeof(peer_connack); len++) {
		nng_stream_listener *listener;
		nng_stream          *stream;
		nng_socket           socket;
		nng_dialer           dialer;
		nni_dialer          *d = NULL;
		nng_aio             *accept_aio;
		nng_aio             *aio;
		nng_iov              iov;
		uint8_t              header[2];
		char                 url[64];
		int                  port;

		NUTS_PASS(nng_aio_alloc(&accept_aio, NULL, NULL));
		NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
		nng_aio_set_timeout(accept_aio, 5000);
		nng_aio_set_timeout(aio, 5000);
		NUTS_PASS(nng_stream_listener_alloc(
		    &listener, "tcp://127.0.0.1"));
		NUTS_PASS(nng_stream_listener_listen(listener));
		NUTS_PASS(nng_stream_listener_get_int(
		    listener, NNG_OPT_TCP_BOUND_PORT, &port));
		snprintf(url, sizeof(url), "mqtt-tcp://127.0.0.1:%d", port);
		nng_stream_listener_accept(listener, accept_aio);
		dialer = client_connect(&socket, url, NNG_FLAG_NONBLOCK);
		nng_aio_wait(accept_aio);
		NUTS_PASS(nng_aio_result(accept_aio));
		stream = nng_aio_get_output(accept_aio, 0);

		// Wait for CONNECT, then stop at each boundary of CONNACK.
		iov.iov_buf = header;
		iov.iov_len = sizeof(header);
		NUTS_PASS(nng_aio_set_iov(aio, 1, &iov));
		nng_stream_recv(stream, aio);
		nng_aio_wait(aio);
		NUTS_PASS(nng_aio_result(aio));
		NUTS_TRUE(nng_aio_count(aio) > 0);
		if (cancel) {
			// Stop the consumer before CONNACK, as dialer_stop does
			// just before closing the transport endpoint.
			NUTS_PASS(nni_dialer_find(&d, nng_dialer_id(dialer)));
			nni_aio_stop(&d->d_con_aio);
		}
		for (size_t sent = 0; sent < len;) {
			iov.iov_buf = (void *) (peer_connack + sent);
			iov.iov_len = len - sent;
			NUTS_PASS(nng_aio_set_iov(aio, 1, &iov));
			nng_stream_send(stream, aio);
			nng_aio_wait(aio);
			NUTS_PASS(nng_aio_result(aio));
			TEST_ASSERT(nng_aio_count(aio) > 0);
			sent += nng_aio_count(aio);
		}
		if (cancel) {
			bool waiting = false;
			for (int i = 0; i < 5000; i++) {
				waiting = nni_mqtt_tcptran_test_has_waiting_pipe(
				    d->d_data);
				if (waiting) {
					break;
				}
				nng_msleep(1);
			}
			NUTS_TRUE(waiting);
			nni_dialer_stop(d);
			nni_reap_drain();
			NUTS_TRUE(!nni_mqtt_tcptran_test_has_waiting_pipe(
			    d->d_data));
			nni_dialer_rele(d);
		}
		close_or_abort(socket);
		nng_stream_free(stream);
		nng_stream_listener_free(listener);
		nng_aio_free(aio);
		nng_aio_free(accept_aio);
	}
}

void
test_close_while_negotiating(void)
{
	close_while_negotiating(false);
}

void
test_close_unmatched_pipe(void)
{
	close_while_negotiating(true);
}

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
	{ "QoS 1 timeout preserves an offline queued send",
	    test_qos1_timeout_preserves_queued_send },
	{ "close while receiving", test_close_while_receiving },
	{ "close while negotiating", test_close_while_negotiating },
	{ "close unmatched pipe", test_close_unmatched_pipe },
	{ NULL, NULL },
};
