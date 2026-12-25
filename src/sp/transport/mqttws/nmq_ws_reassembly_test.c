// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt). A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.

#include "core/nng_impl.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include <nuts.h>

extern int nni_mqttws_test_append(nni_msg **, const void *, size_t);

static void
test_split_publishes(void)
{
	uint8_t  packet[72] = { CMD_PUBLISH, 70, 0, 1, 't', 0 };
	uint8_t  frame[sizeof(packet)];
	nni_msg *buf;

	// Every frame completes one PUBLISH and starts the next one.
	NUTS_PASS(nni_msg_alloc(&buf, 0));
	NUTS_PASS(nni_msg_append(buf, packet, 1));
	for (uint8_t i = 1; i <= 16; i++) {
		packet[sizeof(packet) - 1] = i;
		memcpy(frame, packet + 1, sizeof(packet) - 1);
		frame[sizeof(frame) - 1] = CMD_PUBLISH;

		// Keep the previous message alive to verify that growth replaces
		// it instead of extending the headroom left by earlier trims.
		nni_msg *old  = buf;
		bool     grow = nni_msg_capacity(buf) < 1 + sizeof(frame);
		nni_msg_clone(old);
		NUTS_PASS(nni_mqttws_test_append(&buf, frame, sizeof(frame)));
		NUTS_TRUE(grow ? buf != old : buf == old);
		nni_msg_free(old);
		NUTS_ASSERT(nni_msg_len(buf) == sizeof(packet) + 1);
		NUTS_TRUE(nni_msg_capacity(buf) <= 2 * sizeof(frame));
		NUTS_TRUE(memcmp(nni_msg_body(buf), packet, sizeof(packet)) == 0);
		NUTS_PASS(nni_msg_trim(buf, sizeof(packet)));
	}
	nni_msg_free(buf);
}

static void
test_fragmented_connect(void)
{
	uint8_t  header[]  = { CMD_CONNECT, 120 };
	uint8_t  body[120] = { 0, 4, 'M', 'Q', 'T', 'T', 4, 2, 0, 60, 0, 108 };
	nni_msg *buf;
	size_t   growths = 0;

	memset(body + 12, 'a', sizeof(body) - 12);
	NUTS_PASS(nni_msg_alloc(&buf, 0));
	NUTS_PASS(nni_msg_append(buf, header, sizeof(header)));
	// The receive callback parses the fixed header only once.
	nni_msg_set_cmd_type(buf, CMD_CONNECT);
	for (size_t i = 0; i < sizeof(body); i++) {
		if (nni_msg_len(buf) == nni_msg_capacity(buf)) {
			growths++;
		}
		NUTS_PASS(nni_mqttws_test_append(&buf, body + i, 1));
	}
	NUTS_TRUE(growths <= 3);
	NUTS_TRUE(nni_msg_cmd_type(buf) == CMD_CONNECT);
	NUTS_ASSERT(nni_msg_len(buf) == sizeof(header) + sizeof(body));
	NUTS_TRUE(memcmp(nni_msg_body(buf), header, sizeof(header)) == 0);
	NUTS_TRUE(memcmp((uint8_t *) nni_msg_body(buf) + sizeof(header),
	              body, sizeof(body)) == 0);
	nni_msg_free(buf);
}

NUTS_TESTS = {
	{ "WebSocket split publishes", test_split_publishes },
	{ "WebSocket fragmented CONNECT", test_fragmented_connect },
	{ NULL, NULL },
};
