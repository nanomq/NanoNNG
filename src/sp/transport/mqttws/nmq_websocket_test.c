//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include "core/nng_impl.h"
#include <nng/protocol/mqtt/mqtt_parser.h>
#include <nng/protocol/mqtt/nmq_mqtt.h>
#include <nuts.h>

static nng_stream *
dial_client(nng_stream_dialer *dialer, nng_aio *aio)
{
	nng_stream_dialer_dial(dialer, aio);
	nng_aio_wait(aio);
	NUTS_ASSERT(nng_aio_result(aio) == 0);
	return nng_aio_get_output(aio, 0);
}

static void
expect_rejection(nng_stream *ws, uint8_t *pkt, size_t len)
{
	uint8_t byte;

	// Have a read pending when the peer sends the WebSocket close frame.
	void *read = nuts_stream_recv_start(ws, &byte, 1);
	NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(ws, pkt, len)));
	NUTS_FAIL(nuts_stream_wait(read), NNG_ECLOSED);
	nng_stream_free(ws);
}

static void
accept_client(nng_socket sock, nng_stream *ws, nng_aio *aio, uint8_t *pkt)
{
	nng_msg *msg;
	uint8_t  reply[128];

	// A fragmented first CONNECT is valid during negotiation.
	NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(ws, pkt, 1)));
	NUTS_PASS(nuts_stream_wait(
	    nuts_stream_send_start(ws, pkt + 1, pkt[1] + 1)));
	NUTS_ASSERT(nng_recvmsg(sock, &msg, 0) == 0);
	NUTS_ASSERT(nng_msg_cmd_type(msg) == CMD_CONNACK);
	conn_param *cp   = nng_msg_get_conn_param(msg);
	nng_pipe    pipe = nng_msg_get_pipe(msg);

	// The broker application routes CONNACK and completes its send AIO.
	nng_aio_set_prov_data(aio, &pipe.id);
	nng_aio_set_msg(aio, msg);
	nng_send_aio(sock, aio);
	NUTS_ASSERT(nng_aio_get_msg(aio) == NULL);
	nng_aio_finish(aio, 0);
	nng_aio_wait(aio);
	conn_param_free(cp);

	NUTS_ASSERT(nuts_stream_wait(nuts_stream_recv_start(ws, reply, 2)) == 0);
	NUTS_ASSERT(reply[0] == CMD_CONNACK && reply[1] >= 2 &&
	    reply[1] <= sizeof(reply));
	NUTS_PASS(nuts_stream_wait(
	    nuts_stream_recv_start(ws, reply, reply[1])));
	NUTS_TRUE(reply[1] == 0);

	// Other packet types must still wait for the rest of the header.
	uint8_t ping[] = { CMD_PINGREQ, 0 };
	NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(ws, ping, 1)));
	NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(ws, ping + 1, 1)));
	NUTS_ASSERT(nuts_stream_wait(nuts_stream_recv_start(ws, reply, 2)) == 0);
	NUTS_TRUE(reply[0] == CMD_PINGRESP && reply[1] == 0);
}

static void
check_disconnect(nng_msg *event, const char *id, reason_code code)
{
	conn_param *cp = nng_msg_get_conn_param(event);
	uint32_t    len;
	uint8_t    *payload = nng_mqtt_msg_get_publish_payload(event, &len);
	char        json[256], reason[32];

	NUTS_MATCH(conn_param_get_clientid(cp), id);
	NUTS_ASSERT(payload != NULL && len < sizeof(json));
	memcpy(json, payload, len);
	json[len] = '\0';
	snprintf(reason, sizeof(reason), "\"reason_code\":\"%x\"", code);
	NUTS_TRUE(strstr(json, reason) != NULL);

	// Only the session and notification references survive pipe teardown.
	NUTS_ASSERT(conn_param_ref(cp) == 2);
	conn_param_free(cp);
	conn_param_free(cp);
	nng_msg_free(event);
}

static void
check_split_publishes(nng_socket sock, nng_stream *ws, size_t prefix)
{
	// Each intermediate frame finishes one packet and starts the next.
	uint8_t packet[72] = { CMD_PUBLISH, 70, 0, 1, 't', 0 };
	uint8_t frame[sizeof(packet)];
	size_t  tail = sizeof(packet) - prefix;

	for (size_t i = 6; i < sizeof(packet); i++) {
		packet[i] = (uint8_t) i;
	}
	NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(ws, packet, prefix)));
	for (uint8_t i = 1; i <= 16; i++) {
		packet[sizeof(packet) - 1] = i;
		memcpy(frame, packet + prefix, tail);
		memcpy(frame + tail, packet, prefix);
		NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(
		    ws, frame, i == 16 ? tail : sizeof(frame))));
		nng_msg *msg;
		NUTS_PASS(nng_recvmsg(sock, &msg, 0));
		NUTS_ASSERT(nng_msg_cmd_type(msg) == CMD_PUBLISH);
		NUTS_ASSERT(nng_msg_len(msg) == sizeof(packet) - 2);
		if (i == 16) {
			// The last delivery reuses the reassembly buffer. Capacity
			// excludes headroom. Prepending one byte beyond the total
			// budget must therefore move the payload.
			size_t    limit = 4 * sizeof(packet);
			size_t    cap   = nng_msg_capacity(msg);
			uintptr_t body  = (uintptr_t) nng_msg_body(msg);
			NUTS_ASSERT(cap <= limit);
			size_t probe = limit - cap + 1;
			NUTS_PASS(nng_msg_insert(msg, NULL, probe));
			NUTS_PASS(nng_msg_trim(msg, probe));
			NUTS_TRUE((uintptr_t) nng_msg_body(msg) != body);
		}
		NUTS_TRUE(memcmp(nng_msg_body(msg), packet + 2,
		              sizeof(packet) - 2) == 0);
		conn_param_free(nng_msg_get_conn_param(msg));
		nng_msg_free(msg);
	}
}

static void
test_single_connect(void)
{
	conf              *cfg = nng_zalloc(sizeof(*cfg));
	nng_socket         sock = { .data = cfg };
	nng_listener       listener;
	nng_stream_dialer *dialer;
	nng_stream        *ws;
	nng_aio           *aio;
	int                port;
	char               url[64];

	NUTS_ASSERT(cfg != NULL);
	conf_init(cfg);
	NUTS_PASS(nng_nmq_tcp0_open(&sock));
	NUTS_PASS(nng_socket_set_ms(sock, NNG_OPT_RECVTIMEO, 3000));
	NUTS_PASS(nng_listener_create(
	    &listener, sock, "nmq-ws://127.0.0.1:0/mqtt"));
	NUTS_PASS(nng_listener_set(listener, NANO_CONF, cfg, sizeof(*cfg)));
	NUTS_ASSERT(nng_listener_start(listener, 0) == 0);
	NUTS_PASS(nng_listener_get_int(listener, NNG_OPT_TCP_BOUND_PORT, &port));
	snprintf(url, sizeof(url), "ws://127.0.0.1:%d/mqtt", port);
	NUTS_PASS(nng_stream_dialer_alloc(&dialer, url));
	NUTS_PASS(nng_stream_dialer_set_string(
	    dialer, NNG_OPT_WS_PROTOCOL, "mqtt"));
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_set_timeout(aio, 3000);

	// Fail after parsing a v5 property, then reuse the listener.
	uint8_t malformed[] = { CMD_CONNECT, 18, 0, 4, 'M', 'Q', 'T', 'T',
	    5, 2, 0, 60, 3, RECEIVE_MAXIMUM, 0, 10, 0, 2, 0xc0, 0x80 };
	ws = dial_client(dialer, aio);
	NUTS_PASS(nuts_stream_wait(nuts_stream_send_start(ws, malformed, 1)));
	expect_rejection(ws, malformed + 1, sizeof(malformed) - 1);

	uint8_t v4[] = { CMD_CONNECT, 13, 0, 4, 'M', 'Q', 'T', 'T',
	    4, 2, 0, 60, 0, 1, 'a' };
	uint8_t v5[] = { CMD_CONNECT, 14, 0, 4, 'M', 'Q', 'T', 'T',
	    5, 2, 0, 60, 0, 0, 1, 'b' };
	uint8_t batch[2 + sizeof(v4)] = { CMD_PINGREQ, 0 };
	uint8_t connack[] = { CMD_PINGREQ, 0, CMD_CONNACK, 3, 0, 0, 0 };
	// A pending PUBACK must also be discarded if this batch is rejected.
	uint8_t publish[] = { CMD_PUBLISH | 2, 6, 0, 1, 't', 0, 1, 0,
	    CMD_CONNECT };
	memcpy(batch + 2, v4, sizeof(v4));
	struct {
		uint8_t    *first;
		uint8_t    *next;
		size_t      size;
		reason_code reason;
	} cases[] = {
		{ v4, v4, sizeof(v4), PROTOCOL_ERROR },
		{ v5, v5, sizeof(v5), PROTOCOL_ERROR },
		{ v5, batch, sizeof(batch), PROTOCOL_ERROR },
		{ v5, connack, sizeof(connack), MALFORMED_PACKET },
		// Reject the type without waiting for the remaining length.
		{ v4, v4, 1, PROTOCOL_ERROR },
		{ v4, connack + 2, 1, MALFORMED_PACKET },
		{ v5, batch, 3, PROTOCOL_ERROR },
		{ v5, connack, 3, MALFORMED_PACKET },
		{ v5, publish, sizeof(publish), PROTOCOL_ERROR },
	};
	nng_msg *events[NNI_NUM_ELEMENTS(cases)];
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(cases); i++) {
		TEST_CASE_("MQTT v%u, %zu bytes starting with 0x%02x",
		    cases[i].first[8], cases[i].size, cases[i].next[0]);
		ws = dial_client(dialer, aio);
		accept_client(sock, ws, aio, cases[i].first);
		expect_rejection(ws, cases[i].next, cases[i].size);
		NUTS_ASSERT(nng_recvmsg(sock, &events[i], 0) == 0);
		NUTS_ASSERT(nng_msg_cmd_type(events[i]) == CMD_DISCONNECT_EV);
	}

	// Both accepted messages must reach the application before the filter
	// error. The last PUBLISH in this frame must never be delivered.
	uint8_t filters[] = {
		CMD_PUBLISH, 5, 0, 1, 't', 0, '1',
		CMD_PUBLISH, 5, 0, 1, 't', 0, '2',
		CMD_SUBSCRIBE | 2, 8, 0, 1, 0, 0, 2, '#', 't', 0,
		CMD_PUBLISH, 5, 0, 1, 't', 0, '3',
	};
	nng_msg *event;
	ws = dial_client(dialer, aio);
	accept_client(sock, ws, aio, v5);
	// Carry a single header byte, then more than the default headroom.
	check_split_publishes(sock, ws, 1);
	check_split_publishes(sock, ws, 40);
	check_split_publishes(sock, ws, 71);
	NUTS_PASS(nuts_stream_wait(
	    nuts_stream_send_start(ws, filters, sizeof(filters))));
	for (uint8_t i = '1'; i <= '2'; ++i) {
		nng_msg *msg;
		NUTS_ASSERT(nng_recvmsg(sock, &msg, 0) == 0);
		NUTS_ASSERT(nng_msg_cmd_type(msg) == CMD_PUBLISH);
		NUTS_ASSERT(nng_msg_len(msg) == 5);
		NUTS_TRUE(((uint8_t *) nng_msg_body(msg))[4] == i);
		conn_param_free(nng_msg_get_conn_param(msg));
		nng_msg_free(msg);
	}
	NUTS_ASSERT(nng_recvmsg(sock, &event, 0) == 0);
	NUTS_ASSERT(nng_msg_cmd_type(event) == CMD_DISCONNECT_EV);
	nng_stream_free(ws);
	nng_aio_free(aio);
	nng_stream_dialer_free(dialer);
	NUTS_CLOSE(sock);
	nni_reap_drain();
	check_disconnect(event, "b", PROTOCOL_ERROR);
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(cases); i++) {
		check_disconnect(events[i], cases[i].first == v4 ? "a" : "b",
		    cases[i].reason);
	}
}

NUTS_TESTS = {
	{ "MQTT WebSocket single CONNECT", test_single_connect },
	{ NULL, NULL },
};
