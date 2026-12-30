//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#ifndef MQTT_CLOSE_TEST_H
#define MQTT_CLOSE_TEST_H

#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include <nuts.h>

typedef struct {
	nng_tls_config *server;
	nng_tls_config *client;
	bool (*has_pipe)(void *, bool);
} mqtt_close_config;

static nng_stream_listener *
peer_listen(const mqtt_close_config *cfg, char *url, size_t size)
{
	nng_stream_listener *listener;
	int                  port;
	const char *addr = cfg->server ? "tls+tcp://127.0.0.1" : "tcp://127.0.0.1";

	NUTS_ASSERT(nng_stream_listener_alloc(&listener, addr) == 0);
	if (cfg->server != NULL) {
		NUTS_ASSERT(nng_stream_listener_set_ptr(
		    listener, NNG_OPT_TLS_CONFIG, cfg->server) == 0);
	}
	NUTS_ASSERT(nng_stream_listener_listen(listener) == 0);
	NUTS_ASSERT(nng_stream_listener_get_int(
	    listener, NNG_OPT_TCP_BOUND_PORT, &port) == 0);
	snprintf(url, size, "%smqtt-tcp://127.0.0.1:%d",
	    cfg->server ? "tls+" : "", port);
	return (listener);
}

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
peer_start(const mqtt_close_config *cfg, char *url, size_t url_size)
{
	peer *p;

	NUTS_ASSERT((p = nng_alloc(sizeof(*p))) != NULL);
	memset(p, 0, sizeof(*p));
	for (size_t n = 0; n < sizeof(p->out); n += sizeof(peer_publish)) {
		memcpy(p->out + n, peer_publish, sizeof(peer_publish));
	}
	NUTS_ASSERT(nng_mtx_alloc(&p->mtx) == 0);
	NUTS_ASSERT(nng_aio_alloc(&p->accept_aio, peer_accept_cb, p) == 0);
	NUTS_ASSERT(nng_aio_alloc(&p->send_aio, peer_send_cb, p) == 0);
	p->listener = peer_listen(cfg, url, url_size);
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
client_connect(const mqtt_close_config *cfg, nng_socket *socket,
    const char *url, int flags)
{
	nng_dialer dialer;
	nng_msg   *connmsg = NULL;

	NUTS_ASSERT(nng_mqtt_client_open(socket) == 0);
	NUTS_ASSERT(nng_dialer_create(&dialer, *socket, url) == 0);
	if (cfg->client != NULL) {
		NUTS_ASSERT(nng_dialer_set_ptr(
		    dialer, NNG_OPT_TLS_CONFIG, cfg->client) == 0);
	}
	NUTS_ASSERT(nng_mqtt_msg_alloc(&connmsg, 0) == 0);
	nng_mqtt_msg_set_packet_type(connmsg, NNG_MQTT_CONNECT);
	nng_mqtt_msg_set_connect_proto_version(
	    connmsg, MQTT_PROTOCOL_VERSION_v311);
	nng_mqtt_msg_set_connect_clean_session(connmsg, true);
	NUTS_ASSERT(nng_dialer_set_ptr(dialer, NNG_OPT_MQTT_CONNMSG, connmsg) == 0);
	NUTS_ASSERT(nng_dialer_start(dialer, flags) == 0);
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

	NUTS_ASSERT(nng_mtx_alloc(&c.mtx) == 0);
	NUTS_ASSERT(nng_cv_alloc(&c.cv, c.mtx) == 0);
	NUTS_ASSERT(nng_thread_create(&thr, closer_thread, &c) == 0);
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

// A partial packet used to leave the protocol waiting for a callback
// on an already closed receive AIO, blocking nng_close indefinitely.
static void
close_while_receiving(const mqtt_close_config *cfg, int rounds)
{
	for (int i = 0; i < rounds; i++) {
		peer      *p;
		nng_socket socket;
		char       url[64];

		p = peer_start(cfg, url, sizeof(url));
		client_connect(cfg, &socket, url, 0);
		// The publishes are flowing ...
		NUTS_TRUE(peer_wait_sent(p, sizeof(p->out)));
		// ... and the close lands somewhere in them.
		nng_msleep(i % 4);
		close_or_abort(socket);
		peer_stop(p);
	}
}

static void
close_while_negotiating(const mqtt_close_config *cfg, bool cancel)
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

		NUTS_ASSERT(nng_aio_alloc(&accept_aio, NULL, NULL) == 0);
		NUTS_ASSERT(nng_aio_alloc(&aio, NULL, NULL) == 0);
		nng_aio_set_timeout(accept_aio, 5000);
		nng_aio_set_timeout(aio, 5000);
		listener = peer_listen(cfg, url, sizeof(url));
		nng_stream_listener_accept(listener, accept_aio);
		dialer = client_connect(cfg, &socket, url, NNG_FLAG_NONBLOCK);
		nng_aio_wait(accept_aio);
		NUTS_ASSERT(nng_aio_result(accept_aio) == 0);
		stream = nng_aio_get_output(accept_aio, 0);

		// Wait for CONNECT, then stop at each boundary of CONNACK.
		iov.iov_buf = header;
		iov.iov_len = sizeof(header);
		NUTS_ASSERT(nng_aio_set_iov(aio, 1, &iov) == 0);
		nng_stream_recv(stream, aio);
		nng_aio_wait(aio);
		NUTS_ASSERT(nng_aio_result(aio) == 0);
		NUTS_TRUE(nng_aio_count(aio) > 0);
		if (cancel || len < sizeof(peer_connack)) {
			NUTS_ASSERT(nni_dialer_find(
			    &d, nng_dialer_id(dialer)) == 0);
			NUTS_ASSERT(cfg->has_pipe(d->d_data, true));
		}
		if (cancel) {
			// Stop the consumer just before a complete CONNACK.
			nni_aio_stop(&d->d_con_aio);
		}
		for (size_t sent = 0; sent < len;) {
			iov.iov_buf = (void *) (peer_connack + sent);
			iov.iov_len = len - sent;
			NUTS_ASSERT(nng_aio_set_iov(aio, 1, &iov) == 0);
			nng_stream_send(stream, aio);
			nng_aio_wait(aio);
			NUTS_ASSERT(nng_aio_result(aio) == 0);
			NUTS_ASSERT(nng_aio_count(aio) > 0);
			sent += nng_aio_count(aio);
		}
		if (cancel) {
			// A complete but unmatched pipe moves to waitpipes.
			nng_time end = nng_clock() + 5000;
			while (!cfg->has_pipe(d->d_data, false) &&
			    nng_clock() < end) {
				nng_msleep(1);
			}
			NUTS_TRUE(cfg->has_pipe(d->d_data, false));
		}
		if (d != NULL) {
			nni_dialer_stop(d);
			nni_reap_drain();
			NUTS_TRUE(!cfg->has_pipe(d->d_data, true));
			NUTS_TRUE(!cfg->has_pipe(d->d_data, false));
			nni_dialer_rele(d);
		}
		close_or_abort(socket);
		nng_stream_free(stream);
		nng_stream_listener_free(listener);
		nng_aio_free(aio);
		nng_aio_free(accept_aio);
	}
}

#endif
