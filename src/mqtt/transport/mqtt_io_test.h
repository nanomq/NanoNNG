//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#ifndef MQTT_IO_TEST_H
#define MQTT_IO_TEST_H

#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "supplemental/mqtt/mqtt_msg.h"
#include <nuts.h>

// Capture requests and drive their real transport callbacks synchronously.
// This puts close precisely between the last I/O and its callback.
typedef struct {
	nng_stream          stream;
	nni_aio            *read;
	nni_aio            *write;
	nni_aio_completions completions;
} mqtt_test_stream;

static void
mqtt_test_send(void *arg, nni_aio *aio)
{
	mqtt_test_stream *s = arg;
	NUTS_ASSERT(s->write == NULL);
	NUTS_ASSERT(nni_aio_begin(aio) == 0);
	s->write = aio;
}

static void
mqtt_test_recv(void *arg, nni_aio *aio)
{
	mqtt_test_stream *s = arg;
	NUTS_ASSERT(s->read == NULL);
	NUTS_ASSERT(nni_aio_begin(aio) == 0);
	s->read = aio;
}

static void
mqtt_test_stream_noop(void *arg)
{
	NNI_ARG_UNUSED(arg);
}

static const mqtt_test_stream mqtt_test_stream_init = {
	.stream = {
	    .s_free  = mqtt_test_stream_noop,
	    .s_close = mqtt_test_stream_noop,
	    .s_send  = mqtt_test_send,
	    .s_recv  = mqtt_test_recv,
	},
};

static void
mqtt_test_defer(mqtt_test_stream *s, const uint8_t *data, size_t n)
{
	nni_aio **pending = data == NULL ? &s->write : &s->read;
	nni_aio  *aio     = *pending;
	NUTS_ASSERT(aio != NULL && n <= nni_aio_iov_count(aio));
	if (data != NULL) {
		nni_iov *iov;
		unsigned niov;
		nni_aio_get_iov(aio, &niov, &iov);
		NUTS_ASSERT(niov == 1 && n <= iov->iov_len);
		memcpy(iov->iov_buf, data, n);
	}
	*pending = NULL;
	nni_aio_completions_add(&s->completions, aio, 0, n);
}

typedef void *(*mqtt_test_pipe_fn)(void *, nng_stream *, uint8_t);

typedef enum {
	MQTT_TRANSPORT_FIRST,
	MQTT_PROTOCOL_FIRST,
	MQTT_BETWEEN_CLOSES,
} mqtt_close_order;

static void
mqtt_test_close_order(const char *url, mqtt_test_pipe_fn make_pipe,
    mqtt_close_order order)
{
	static const uint8_t puback[]   = { 0x40, 2, 0, 1 };
	static const uint8_t pingresp[] = { 0xd0, 0 };
	static const uint8_t partial[]  = { 0x30, 0x80 };
	static const uint8_t publish[]  = { 0x30, 6, 0, 1, 't', 'a', 'b', 'c' };
	static const struct {
		const char    *name;
		const uint8_t *data; // NULL for writes
		size_t         prefix; // completed before the final I/O
		size_t         last;
		bool           complete;
	} cases[] = {
		{ "short write", NULL, 0, 4, false },
		{ "complete write", NULL, 0, sizeof(publish), true },
		{ "complete split write", NULL, 2, sizeof(publish) - 2, true },
		{ "partial fixed header", puback, 0, 1, false },
		{ "partial remaining length", partial, 0, 2, false },
		{ "header only", puback, 0, 2, false },
		{ "partial PUBACK body", puback, 2, 1, false },
		{ "complete PUBACK", puback, 2, 2, true },
		{ "complete PINGRESP", pingresp, 0, 2, true },
		{ "split PINGRESP", pingresp, 1, 1, true },
	};
	nng_socket  sock;
	nng_dialer  dialer;
	nni_dialer *d;

	NUTS_ASSERT(nng_mqtt_client_open(&sock) == 0);
	NUTS_ASSERT(nng_dialer_create(&dialer, sock, url) == 0);
	NUTS_ASSERT(nni_dialer_find(&d, nng_dialer_id(dialer)) == 0);
	const nni_sp_pipe_ops *ops = d->d_tran->tran_pipe;

	for (size_t i = 0; i < NNI_NUM_ELEMENTS(cases); i++) {
		mqtt_test_stream s = mqtt_test_stream_init;
		nni_pipe       np = { 0 };
		nni_aio       *aio, *queued;
		nni_msg       *msg;
		void          *p;
		const uint8_t *data     = cases[i].data;
		bool           send     = data == NULL;
		bool           complete = cases[i].complete;
		size_t         count = complete ? cases[i].prefix + cases[i].last - 2 : 0;
		void (*submit)(void *, nni_aio *) =
		    send ? ops->p_send : ops->p_recv;

		NUTS_CASE(cases[i].name);
		nni_aio_completions_init(&s.completions);
		nni_atomic_init_bool(&np.p_closed);
		p = make_pipe(d->d_data, &s.stream, MQTT_PROTOCOL_VERSION_v311);
		NUTS_ASSERT(p != NULL && ops->p_init(p, &np) == 0);
		NUTS_ASSERT(nni_aio_alloc(&aio, NULL, NULL) == 0);
		NUTS_ASSERT(nni_aio_alloc(&queued, NULL, NULL) == 0);
		if (send) {
			NUTS_ASSERT(nni_msg_alloc(&msg, 0) == 0);
			NUTS_ASSERT(nni_msg_header_append(msg, publish, 2) == 0);
			NUTS_ASSERT(nni_msg_append(
			    msg, publish + 2, sizeof(publish) - 2) == 0);
			nni_aio_set_msg(aio, msg);
			nni_msg_clone(msg);
			nni_aio_set_msg(queued, msg);
		}
		submit(p, aio);
		submit(p, queued);
		// Requeue the second request without disturbing the head.
		nni_aio_abort(queued, NNG_ECANCELED);
		NUTS_ASSERT(!nni_aio_busy(queued));
		NUTS_TRUE(nni_aio_result(queued) == NNG_ECANCELED);
		submit(p, queued);
		if (cases[i].prefix != 0) {
			mqtt_test_defer(&s, data, cases[i].prefix);
			nni_aio_completions_run(&s.completions);
		}

		// The stream has finished, but its callback has not run. Dialer
		// shutdown can close the transport before the protocol closes
		// its AIO. A direct pipe close does this in the opposite order.
		mqtt_test_defer(&s, send ? NULL : data + cases[i].prefix,
		    cases[i].last);
		if (order == MQTT_TRANSPORT_FIRST) {
			ops->p_close(p);
		}
		nni_atomic_set_bool(&np.p_closed, true);
		nni_aio_close(aio);
		if (order == MQTT_PROTOCOL_FIRST) {
			ops->p_close(p);
		}
		nni_aio_completions_run(&s.completions);
		NUTS_ASSERT(s.read == NULL && s.write == NULL);
		if (order == MQTT_BETWEEN_CLOSES) {
			ops->p_close(p);
		}
		NUTS_ASSERT(!nni_aio_busy(aio));
		NUTS_TRUE((nni_aio_result(aio) == 0) == complete);
		NUTS_TRUE(nni_aio_count(aio) == count);
		msg = nni_aio_get_msg(aio);
		NUTS_TRUE((msg != NULL) == (send ? !complete : complete));
		if (!send && complete) {
			NUTS_ASSERT(msg != NULL && nni_msg_len(msg) == count);
			NUTS_ASSERT(nni_msg_header_len(msg) == 2);
			NUTS_TRUE(memcmp(nni_msg_header(msg), data, 2) == 0);
			if (count != 0) {
				NUTS_TRUE(memcmp(nni_msg_body(msg), data + 2, count) == 0);
			}
		}
		NUTS_ASSERT(!nni_aio_busy(queued));
		NUTS_TRUE(nni_aio_result(queued) != 0);
		NUTS_TRUE((nni_aio_get_msg(queued) != NULL) == send);
		nni_msg_free(nni_aio_get_msg(queued));
		nni_aio_free(queued);
		nni_msg_free(msg);
		nni_aio_free(aio);
		ops->p_fini(p);
	}
#ifdef NNG_ENABLE_STATS
	nng_stat *stats, *st;
	NUTS_ASSERT(nng_stats_get(&stats) == 0);
	NUTS_ASSERT((st = nng_stat_find_socket(stats, sock)) != NULL);
	// Only the two complete writes, PUBACK and both PINGRESPs count.
	NUTS_TRUE(nng_stat_value(nng_stat_find(st, "tx_msgs")) == 2);
	NUTS_TRUE(nng_stat_value(nng_stat_find(st, "tx_bytes")) == 2 * (sizeof(publish) - 2));
	NUTS_TRUE(nng_stat_value(nng_stat_find(st, "rx_msgs")) == 3);
	NUTS_TRUE(nng_stat_value(nng_stat_find(st, "rx_bytes")) == sizeof(puback) - 2);
	nng_stats_free(stats);
#endif
	nni_dialer_rele(d);
	NUTS_PASS(nng_close(sock));
}

static void
mqtt_test_close_puback(const char *url, mqtt_test_pipe_fn make_pipe,
    uint8_t proto, bool match)
{
	mqtt_test_stream s = mqtt_test_stream_init;
	nng_socket       sock;
	nng_dialer       dialer;
	nni_dialer      *d;
	nng_aio         *aio;
	nng_msg         *msg;
	void            *p;
	uint16_t         id;
	// MQTT 5 includes a success reason code and Reason String "ok".
	uint8_t ack[] = { 0x40, 2, 0, 0, 0, 5, 0x1f, 0, 2, 'o', 'k' };

	if (proto == MQTT_PROTOCOL_VERSION_v5) {
		NUTS_ASSERT(nng_mqttv5_client_open(&sock) == 0);
		ack[1] = sizeof(ack) - 2;
	} else {
		NUTS_ASSERT(nng_mqtt_client_open(&sock) == 0);
	}
	NUTS_ASSERT(nng_dialer_create(&dialer, sock, url) == 0);
	NUTS_ASSERT(nni_dialer_find(&d, nng_dialer_id(dialer)) == 0);
	p = make_pipe(d->d_data, &s.stream, proto);
	NUTS_ASSERT(p != NULL);
	nni_dialer_add_pipe(d, p);
	NUTS_ASSERT(s.read != NULL);

	NUTS_ASSERT(nng_aio_alloc(&aio, NULL, NULL) == 0);
	NUTS_ASSERT(nng_mqtt_msg_alloc(&msg, 0) == 0);
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_PUBLISH);
	nng_mqtt_msg_set_publish_qos(msg, 1);
	NUTS_ASSERT(nng_mqtt_msg_set_publish_topic(msg, "t") == 0);
	nng_aio_set_msg(aio, msg);
	nng_send_aio(sock, aio);
	NUTS_ASSERT(s.write != NULL && nng_aio_busy(aio));
	id = nni_mqtt_msg_get_packet_id(msg);
	NNI_PUT16(ack + 2, match ? id : id + 1);

	// Both the PUBLISH and its PUBACK are on the wire. Close the real
	// protocol pipe before either completion reaches the client.
	mqtt_test_defer(&s, ack, 2);
	nni_aio_completions_run(&s.completions);
	mqtt_test_defer(&s, NULL, nni_aio_iov_count(s.write));
	mqtt_test_defer(&s, ack + 2, ack[1]);
	NUTS_PASS(nng_dialer_close(dialer));
	nni_aio_completions_run(&s.completions);
	NUTS_TRUE(s.read == NULL && s.write == NULL);
	NUTS_TRUE(nng_aio_busy(aio) == !match);
#ifdef NNG_ENABLE_STATS
	nng_stat *stats, *st;
	NUTS_ASSERT(nng_stats_get(&stats) == 0);
	NUTS_ASSERT((st = nng_stat_find_socket(stats, sock)) != NULL);
	NUTS_TRUE(nng_stat_value(nng_stat_find(st, "tx_msgs")) == 1);
	NUTS_TRUE(nng_stat_value(nng_stat_find(st, "rx_msgs")) == 1);
	NUTS_TRUE(nng_stat_value(nng_stat_find(st, "mqtt_msg_send_drop")) == 0);
	NUTS_TRUE(nng_stat_value(nng_stat_find(st, "mqtt_msg_recv_drop")) ==
	    (match ? 0 : 1));
	nng_stats_free(stats);
#endif
	if (nng_aio_busy(aio)) {
		nng_aio_cancel(aio);
	}
	nng_aio_wait(aio);
	NUTS_TRUE(nng_aio_result(aio) == (match ? 0 : NNG_ECANCELED));
	NUTS_TRUE(nng_aio_get_msg(aio) == NULL);
	NUTS_TRUE(nng_aio_get_prov_data(aio) == NULL);
	nng_aio_free(aio);
	nni_dialer_rele(d);
	NUTS_PASS(nng_close(sock));
	nni_reap_drain();
}

static void
mqtt_test_close_io(const char *url, mqtt_test_pipe_fn make_pipe)
{
	mqtt_test_close_order(url, make_pipe, MQTT_TRANSPORT_FIRST);
	mqtt_test_close_order(url, make_pipe, MQTT_PROTOCOL_FIRST);
	mqtt_test_close_order(url, make_pipe, MQTT_BETWEEN_CLOSES);
	NUTS_CASE("QoS 1 PUBACK after pipe close");
	mqtt_test_close_puback(url, make_pipe, MQTT_PROTOCOL_VERSION_v311, true);
	NUTS_CASE("MQTT 5 PUBACK after pipe close");
	mqtt_test_close_puback(url, make_pipe, MQTT_PROTOCOL_VERSION_v5, true);
	NUTS_CASE("unmatched PUBACK after pipe close");
	mqtt_test_close_puback(url, make_pipe, MQTT_PROTOCOL_VERSION_v311, false);
}

#endif
