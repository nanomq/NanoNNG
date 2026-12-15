// Copyright 2024 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.

#include "nng/exchange/stream/stream.h"
#include "nng/exchange/stream/raw_stream.h"
#include "nng/mqtt/mqtt_client.h"
#include "nng/nng.h"
/* Both public headers can be used together in memory-only Stream builds. */
#include "nng/supplemental/nanolib/parquet.h"
#include <nuts.h>
#include <string.h>

#define UNUSED(x) ((void) x)

#define RAW_STREAM_ID 0x0
#define INVALID_STREAM_ID 0xf
#define TEST_STREAM_ID 0x10

static nng_msg *
test_make_payload_msg(const void *data, size_t len)
{
	nng_msg *m = NULL;

	if (nng_msg_alloc(&m, len) != 0) {
		return NULL;
	}
	if (len > 0 && data != NULL) {
		memcpy(nng_msg_body(m), data, len);
	}
	nng_msg_set_payload_ptr(m, nng_msg_body(m));
	return m;
}

static void
test_free_input_msgs(struct stream_data_in *input)
{
	if (input == NULL) {
		return;
	}
	if (input->msgs != NULL) {
		for (uint32_t i = 0; i < input->len; i++) {
			if (input->msgs[i] != NULL) {
				nng_msg_free(input->msgs[i]);
			}
		}
		nng_free(input->msgs, sizeof(void *) * input->len);
	}
	if (input->keys != NULL) {
		nng_free(input->keys, sizeof(uint64_t) * input->len);
	}
}

// ============================================================================
// Basic System Tests
// ============================================================================

void test_stream_sys_basic(void)
{
	int ret = 0;
	ret = stream_sys_init();
	NUTS_TRUE(ret == 0);

	stream_sys_fini();
}

void test_stream_sys_double_init(void)
{
	int ret = 0;
	
	ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	stream_sys_fini();
}

void test_stream_sys_double_fini(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	stream_sys_fini();
	stream_sys_fini();
	NUTS_PASS(0);
}

// ============================================================================
// Registration Tests
// ============================================================================

void test_stream_sys_register(void)
{
	int ret = 0;
	ret = stream_sys_init();
	NUTS_TRUE(ret == 0);

	ret = stream_register("raw", RAW_STREAM_ID, NULL, NULL, NULL);
	NUTS_TRUE(ret != 0);

	stream_sys_fini();
}

void test_stream_register_null_callbacks(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	ret = stream_register("test", TEST_STREAM_ID, NULL, NULL, NULL);
	NUTS_TRUE(ret == NNG_EINVAL);
	
	stream_sys_fini();
}

void test_stream_register_duplicate_id(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	void *dummy_fn = (void*)0x1;
	ret = stream_register("duplicate", RAW_STREAM_ID, dummy_fn, dummy_fn, dummy_fn);
	NUTS_TRUE(ret == NNG_EEXIST);
	
	stream_sys_fini();
}

// ============================================================================
// Unregister Tests
// ============================================================================

void test_stream_sys_unregister(void)
{
	int ret = 0;
	ret = stream_sys_init();
	NUTS_TRUE(ret == 0);

	ret = stream_unregister(RAW_STREAM_ID);
	NUTS_TRUE(ret == 0);

	ret = stream_unregister(RAW_STREAM_ID);
	NUTS_TRUE(ret != 0);

	stream_sys_fini();
}

void test_stream_unregister_invalid_id(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	ret = stream_unregister(INVALID_STREAM_ID);
	NUTS_TRUE(ret == NNG_ENOENT);
	
	stream_sys_fini();
}

// ============================================================================
// Encode Tests
// ============================================================================

void test_stream_sys_encode(void)
{
	int ret = 0;
	ret = stream_sys_init();
	NUTS_TRUE(ret == 0);

	void *outdata = NULL;

	outdata = stream_encode(RAW_STREAM_ID, NULL);
	NUTS_TRUE(outdata == NULL);

	outdata = stream_encode(INVALID_STREAM_ID, NULL);
	NUTS_TRUE(outdata == NULL);

	stream_sys_fini();
}

void test_stream_encode_with_valid_data(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	struct stream_data_in input;
	input.len = 2;
	input.keys = nng_alloc(sizeof(uint64_t) * 2);
	input.msgs = nng_alloc(sizeof(void*) * 2);
	
	NUTS_ASSERT(input.keys != NULL);
	NUTS_ASSERT(input.msgs != NULL);
	
	input.keys[0] = 1000;
	input.keys[1] = 2000;
	input.msgs[0] = test_make_payload_msg("test", 4);
	input.msgs[1] = test_make_payload_msg("testdata", 8);
	NUTS_ASSERT(input.msgs[0] != NULL);
	NUTS_ASSERT(input.msgs[1] != NULL);
	
	void *output = stream_encode(RAW_STREAM_ID, &input);
	
	if (output != NULL) {
		parquet_data_free((parquet_data*)output);
	}
	
	test_free_input_msgs(&input);
	
	stream_sys_fini();
}

void test_stream_encode_empty_data(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	struct stream_data_in input;
	input.len = 0;
	input.keys = NULL;
	input.msgs = NULL;
	
	void *output = stream_encode(RAW_STREAM_ID, &input);
	NUTS_TRUE(output == NULL);
	
	stream_sys_fini();
}

void test_stream_encode_single_element(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	struct stream_data_in input;
	input.len = 1;
	input.keys = nng_alloc(sizeof(uint64_t));
	input.msgs = nng_alloc(sizeof(void*));
	
	input.keys[0] = 12345;
	input.msgs[0] = test_make_payload_msg("hello", 5);
	NUTS_ASSERT(input.msgs[0] != NULL);
	
	void *output = stream_encode(RAW_STREAM_ID, &input);
	
	if (output != NULL) {
		parquet_data_free((parquet_data*)output);
	}
	
	test_free_input_msgs(&input);
	
	stream_sys_fini();
}

void test_stream_encode_large_payload(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	struct stream_data_in input;
	size_t large_size = 1024; // 1KB
	uint8_t *buf;
	
	input.len = 1;
	input.keys = nng_alloc(sizeof(uint64_t));
	input.msgs = nng_alloc(sizeof(void*));
	
	input.keys[0] = 99999;
	buf = nng_alloc(large_size);
	NUTS_ASSERT(buf != NULL);
	memset(buf, 0xAA, large_size);
	input.msgs[0] = test_make_payload_msg(buf, large_size);
	nng_free(buf, large_size);
	NUTS_ASSERT(input.msgs[0] != NULL);
	
	void *output = stream_encode(RAW_STREAM_ID, &input);
	
	if (output != NULL) {
		parquet_data_free((parquet_data*)output);
	}
	
	test_free_input_msgs(&input);
	
	stream_sys_fini();
}

void test_stream_encode_zero_length_payload(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	struct stream_data_in input;
	input.len = 1;
	input.keys = nng_alloc(sizeof(uint64_t));
	input.msgs = nng_alloc(sizeof(void*));
	
	input.keys[0] = 100;
	input.msgs[0] = test_make_payload_msg(NULL, 0);
	NUTS_ASSERT(input.msgs[0] != NULL);
	
	void *output = stream_encode(RAW_STREAM_ID, &input);
	
	if (output != NULL) {
		parquet_data_free((parquet_data*)output);
	}
	
	test_free_input_msgs(&input);
	
	stream_sys_fini();
}

// ============================================================================
// Decode Tests
// ============================================================================

void test_stream_sys_decode(void)
{
	int ret = 0;
	ret = stream_sys_init();
	NUTS_TRUE(ret == 0);

	void *outdata = NULL;

	outdata = stream_decode(RAW_STREAM_ID, NULL);
	NUTS_TRUE(outdata == NULL);

	outdata = stream_decode(INVALID_STREAM_ID, NULL);
	NUTS_TRUE(outdata == NULL);

	stream_sys_fini();
}

// ============================================================================
// Command Parser Tests
// ============================================================================

void test_stream_cmd_parser_null(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	void *result = stream_cmd_parser(RAW_STREAM_ID, NULL);
	NUTS_TRUE(result == NULL);
	
	stream_sys_fini();
}

void test_stream_cmd_parser_invalid_id(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	void *result = stream_cmd_parser(INVALID_STREAM_ID, NULL);
	NUTS_TRUE(result == NULL);
	
	stream_sys_fini();
}

void test_stream_cmd_parser_sync_format(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	const char *cmd = "sync-1000-2000";
	struct cmd_data *result = (struct cmd_data*)stream_cmd_parser(RAW_STREAM_ID, (void*)cmd);
	
	if (result != NULL) {
		NUTS_TRUE(result->is_sync == true);
		NUTS_TRUE(result->start_key == 1000);
		NUTS_TRUE(result->end_key == 2000);
		
		if (result->schema != NULL) {
			for (uint32_t i = 0; i < result->schema_len; i++) {
				if (result->schema[i] != NULL) {
					nng_free(result->schema[i], strlen(result->schema[i]) + 1);
				}
			}
			nng_free(result->schema, sizeof(char*) * result->schema_len);
		}
		nng_free(result, sizeof(struct cmd_data));
	}
	
	stream_sys_fini();
}

void test_stream_cmd_parser_async_format(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	const char *cmd = "async-5000-10000";
	struct cmd_data *result = (struct cmd_data*)stream_cmd_parser(RAW_STREAM_ID, (void*)cmd);
	
	if (result != NULL) {
		NUTS_TRUE(result->is_sync == false);
		NUTS_TRUE(result->start_key == 5000);
		NUTS_TRUE(result->end_key == 10000);
		
		if (result->schema != NULL) {
			for (uint32_t i = 0; i < result->schema_len; i++) {
				if (result->schema[i] != NULL) {
					nng_free(result->schema[i], strlen(result->schema[i]) + 1);
				}
			}
			nng_free(result->schema, sizeof(char*) * result->schema_len);
		}
		nng_free(result, sizeof(struct cmd_data));
	}
	
	stream_sys_fini();
}

void test_stream_cmd_parser_invalid_format(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	const char *invalid_cmds[] = {
		"invalid",
		"sync-abc-def",
		"async",
		"sync-1000",
		"1000-2000",
	};
	
	for (size_t i = 0; i < sizeof(invalid_cmds)/sizeof(invalid_cmds[0]); i++) {
		void *result = stream_cmd_parser(RAW_STREAM_ID, (void*)invalid_cmds[i]);
		NUTS_TRUE(result == NULL);
	}
	
	stream_sys_fini();
}

// ============================================================================
// Memory Management Tests
// ============================================================================

void test_stream_decoded_data_free_null(void)
{
	stream_decoded_data_free(NULL);
	NUTS_PASS(0);
}

void test_stream_data_out_free_null(void)
{
	stream_data_out_free(NULL);
	NUTS_PASS(0);
}

void test_stream_data_in_free_null(void)
{
	stream_data_in_free(NULL);
	NUTS_PASS(0);
}

void test_parquet_data_free_null(void)
{
	parquet_data_free(NULL);
	NUTS_PASS(0);
}

// ============================================================================
// Integration Tests
// ============================================================================

void test_raw_stream_register_unregister(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	ret = stream_unregister(RAW_STREAM_ID);
	NUTS_TRUE(ret == 0);
	
	ret = raw_stream_register();
	NUTS_TRUE(ret == 0);
	
	ret = raw_stream_register();
	NUTS_TRUE(ret == NNG_EEXIST);
	
	stream_sys_fini();
}

static void
test_raw_typed_publish(void)
{
	nng_msg *msg;
	uint8_t payload[] = { 'a', 0, 'b' };
	NUTS_PASS(nng_mqtt_msg_alloc(&msg, 0));
	nng_mqtt_msg_set_packet_type(msg, NNG_MQTT_PUBLISH);
	NUTS_PASS(nng_mqtt_msg_set_publish_topic(msg, "raw/binary"));
	NUTS_PASS(nng_mqtt_msg_set_publish_payload(msg, payload, sizeof(payload)));
	NUTS_PASS(nng_mqtt_msg_encode(msg));

	void *msgs[] = { msg };
	uint64_t key = 42;
	struct stream_data_in input = { .msgs = msgs, .keys = &key, .len = 1 };
	parquet_data *data = raw_encode(&input);
	parquet_data_ret view;
	NUTS_PASS(parquet_data_view(data, &view));
	NUTS_ASSERT(view.row_len == 1 && view.col_len == 1);
	NUTS_ASSERT(view.payload_arr[0][0]->size == sizeof(payload));
	NUTS_TRUE(memcmp(view.payload_arr[0][0]->data, payload, sizeof(payload)) == 0);
	parquet_data_free(data);
	nng_msg_free(msg);
}

static nng_msg *
test_make_wire_publish(const char *topic, const char *payload, uint8_t cmd)
{
	nng_msg *m    = NULL;
	nng_msg *wire = NULL;

	NUTS_PASS(nng_mqtt_msg_alloc(&m, 0));
	nng_mqtt_msg_set_packet_type(m, NNG_MQTT_PUBLISH);
	nng_mqtt_msg_set_publish_topic(m, topic);
	nng_mqtt_msg_set_publish_qos(m, 0);
	nng_mqtt_msg_set_publish_payload(
	    m, (uint8_t *) payload, strlen(payload));
	if (cmd == CMD_PUBLISH_V5) {
		NUTS_PASS(nng_mqttv5_msg_encode(m));
	} else {
		NUTS_PASS(nng_mqtt_msg_encode(m));
	}
	nng_msg_set_cmd_type(m, cmd);

	NUTS_PASS(nng_msg_alloc(&wire, 0));
	NUTS_PASS(nng_msg_header_append(
	    wire, nng_msg_header(m), nng_msg_header_len(m)));
	NUTS_PASS(nng_msg_append(wire, nng_msg_body(m), nng_msg_len(m)));
	nng_msg_set_cmd_type(wire, cmd);
	nng_msg_free(m);
	return wire;
}

void
test_stream_msg_payload_v3_and_skip(void)
{
	uint32_t plen = 0;
	uint8_t *p;
	nng_msg *m = test_make_wire_publish("t/v3", "hello-v3", CMD_PUBLISH);

	/* A ring key in an untyped message is not an MQTT protocol object. */
	nng_msg_set_proto_data(m, NULL, (void *) (uintptr_t) 42);
	NUTS_TRUE(nng_mqtt_msg_get_publish_proto_version(m) == 0);
	p = stream_msg_payload(m, &plen);
	NUTS_ASSERT(p != NULL);
	NUTS_TRUE(plen == 8);
	NUTS_TRUE(memcmp(p, "hello-v3", 8) == 0);

	/* Second call must skip re-decode and return the same payload. */
	p = stream_msg_payload(m, &plen);
	NUTS_ASSERT(p != NULL);
	NUTS_TRUE(plen == 8);
	NUTS_TRUE(memcmp(p, "hello-v3", 8) == 0);

	nng_msg_free(m);
}

void
test_stream_msg_payload_v5(void)
{
	uint32_t plen = 0;
	uint8_t *p;
	nng_msg *m = test_make_wire_publish("t/v5", "hello-v5", CMD_PUBLISH_V5);

	p = stream_msg_payload(m, &plen);
	NUTS_ASSERT(p != NULL);
	NUTS_TRUE(plen == 8);
	NUTS_TRUE(memcmp(p, "hello-v5", 8) == 0);

	nng_msg_free(m);
}

void
test_stream_msg_payload_body_fallback(void)
{
	uint32_t plen = 0;
	uint8_t *p;
	nng_msg *m = test_make_payload_msg("RAWDATA!", 8);

	p = stream_msg_payload(m, &plen);
	NUTS_ASSERT(p != NULL);
	NUTS_TRUE(plen == 8);
	NUTS_TRUE(memcmp(p, "RAWDATA!", 8) == 0);

	nng_msg_free(m);
}

void test_stream_multiple_elements(void)
{
	int ret = stream_sys_init();
	NUTS_TRUE(ret == 0);
	
	uint32_t count = 10;
	struct stream_data_in input;
	
	input.len = count;
	input.keys = nng_alloc(sizeof(uint64_t) * count);
	input.msgs = nng_alloc(sizeof(void*) * count);
	
	for (uint32_t i = 0; i < count; i++) {
		uint8_t buf[16];
		uint32_t plen = (i % 10) + 1;
		input.keys[i] = i * 1000;
		memset(buf, i & 0xFF, plen);
		input.msgs[i] = test_make_payload_msg(buf, plen);
		NUTS_ASSERT(input.msgs[i] != NULL);
	}
	
	void *output = stream_encode(RAW_STREAM_ID, &input);
	
	if (output != NULL) {
		parquet_data_free((parquet_data*)output);
	}
	
	test_free_input_msgs(&input);
	
	stream_sys_fini();
}

static void
test_payload_invalid_bounds_and_decode(void)
{
	nng_msg *msg = test_make_payload_msg("abc", 3);
	uint32_t len = 123;
	uintptr_t body = (uintptr_t) nng_msg_body(msg);
	nng_msg_set_payload_ptr(msg, (uint8_t *) (body - 1));
	NUTS_NULL(stream_msg_payload(msg, &len));
	NUTS_TRUE(len == 0);
	nng_msg_set_payload_ptr(msg, (uint8_t *) (body + 4));
	NUTS_NULL(stream_msg_payload(msg, &len));
	NUTS_TRUE(len == 0);
	nng_msg_set_payload_ptr(msg, (uint8_t *) (body + 3));
	NUTS_ASSERT(stream_msg_payload(msg, &len) != NULL);
	NUTS_TRUE(len == 0);
	nng_msg_free(msg);
	msg = test_make_wire_publish("t", "x", CMD_PUBLISH);
	/* A truncated MQTT body must not produce a cached payload. */
	NUTS_PASS(nng_msg_chop(msg, nng_msg_len(msg) - 1));
	NUTS_NULL(stream_msg_payload(msg, &len));
	NUTS_TRUE(len == 0);
	NUTS_NULL(nng_msg_payload_ptr(msg));
	nng_msg_free(msg);
}

#if defined(NNG_STREAM_DYNAMIC)
static nng_mtx *call_lock;
static nng_cv *call_cv;
static bool call_entered, call_release, call_returning, drained;
static int init_result, unregister_result;

static void *
blocking_encode(void *arg)
{
	nng_mtx_lock(call_lock);
	call_entered = true;
	nng_cv_wake(call_cv);
	while (!call_release) nng_cv_wait(call_cv);
	nng_mtx_unlock(call_lock);

	init_result = stream_sys_init();
	nng_mtx_lock(call_lock);
	call_returning = true;
	nng_cv_wake(call_cv);
	nng_mtx_unlock(call_lock);
	return arg;
}

static void
codec_call_thread(void *arg)
{
	bool *encoded = arg;
	*encoded = stream_encode(TEST_STREAM_ID, arg) == arg;
}

static void
codec_remove_thread(void *arg)
{
	if (*(bool *) arg) {
		stream_sys_fini();
	} else {
		unregister_result = stream_unregister(TEST_STREAM_ID);
	}
	nng_mtx_lock(call_lock);
	drained = call_returning;
	nng_mtx_unlock(call_lock);
}

static void
check_codec_drain(bool finalize)
{
	nng_thread *caller, *remover;
	bool encoded = false;
	NUTS_PASS(stream_sys_init());
	NUTS_PASS(nng_mtx_alloc(&call_lock));
	NUTS_PASS(nng_cv_alloc(&call_cv, call_lock));
	call_entered = call_release = call_returning = drained = false;
	NUTS_PASS(stream_register(nng_strdup("blocking"), TEST_STREAM_ID,
	    blocking_encode, blocking_encode, blocking_encode));
	NUTS_PASS(nng_thread_create(&caller, codec_call_thread, &encoded));
	nng_mtx_lock(call_lock);
	nng_time deadline = nng_clock() + 5000;
	while (!call_entered) {
		NUTS_ASSERT(nng_cv_until(call_cv, deadline) == 0);
	}
	nng_mtx_unlock(call_lock);
	NUTS_PASS(nng_thread_create(&remover, codec_remove_thread, &finalize));
	deadline = nng_clock() + 5000;
	while (stream_is_registered(TEST_STREAM_ID) && nng_clock() < deadline) {
		nng_msleep(1);
	}
	NUTS_ASSERT(!stream_is_registered(TEST_STREAM_ID));

	/* Taking the registry lock verifies that removal reached the drain.
	 * The ID must still be reserved while the callback is blocked. */
	char *name = nng_strdup("replacement");
	int rv = stream_register(name, TEST_STREAM_ID,
	    blocking_encode, blocking_encode, blocking_encode);
	NUTS_FAIL(rv, finalize ? NNG_ECLOSED : NNG_EEXIST);
	if (rv != 0) nng_strfree(name);

	nng_mtx_lock(call_lock);
	call_release = true;
	nng_cv_wake(call_cv);
	deadline = nng_clock() + 5000;
	while (!call_returning) {
		NUTS_ASSERT(nng_cv_until(call_cv, deadline) == 0);
	}
	nng_mtx_unlock(call_lock);
	nng_thread_destroy(caller);
	nng_thread_destroy(remover);
	NUTS_TRUE(encoded);
	NUTS_TRUE(drained);
	NUTS_ASSERT(!stream_is_registered(TEST_STREAM_ID));
	if (finalize) {
		NUTS_FAIL(init_result, NNG_ECLOSED);
		NUTS_PASS(stream_sys_init());
	} else {
		NUTS_PASS(unregister_result);
		NUTS_PASS(init_result);
	}
	NUTS_NULL(stream_encode(TEST_STREAM_ID, &encoded));
	nng_cv_free(call_cv);
	nng_mtx_free(call_lock);
	stream_sys_fini();
}

static void
test_unregister_waits_for_callback(void)
{
	check_codec_drain(false);
}

static void
test_init_during_fini(void)
{
	check_codec_drain(true);
}

// ============================================================================
// Test List
// ============================================================================
#endif

NUTS_TESTS = {
	{ "raw typed MQTT publish", test_raw_typed_publish },
	{ "payload invalid bounds and decode", test_payload_invalid_bounds_and_decode },
#if defined(NNG_STREAM_DYNAMIC)
	{ "unregister waits for callback", test_unregister_waits_for_callback },
	{ "codec init during finalization", test_init_during_fini },
#endif
	{ "stream sys basic test", test_stream_sys_basic },
	{ "stream sys double init", test_stream_sys_double_init },
	{ "stream sys double fini", test_stream_sys_double_fini },
	{ "stream sys register test", test_stream_sys_register },
	{ "stream register null callbacks", test_stream_register_null_callbacks },
	{ "stream register duplicate id", test_stream_register_duplicate_id },
	{ "stream sys unregister test", test_stream_sys_unregister },
	{ "stream unregister invalid id", test_stream_unregister_invalid_id },
	{ "stream sys encode test", test_stream_sys_encode },
	{ "stream encode with valid data", test_stream_encode_with_valid_data },
	{ "stream encode empty data", test_stream_encode_empty_data },
	{ "stream encode single element", test_stream_encode_single_element },
	{ "stream encode large payload", test_stream_encode_large_payload },
	{ "stream encode zero length payload", test_stream_encode_zero_length_payload },
	{ "stream sys decode test", test_stream_sys_decode },
	{ "stream cmd parser null", test_stream_cmd_parser_null },
	{ "stream cmd parser invalid id", test_stream_cmd_parser_invalid_id },
	{ "stream cmd parser sync format", test_stream_cmd_parser_sync_format },
	{ "stream cmd parser async format", test_stream_cmd_parser_async_format },
	{ "stream cmd parser invalid format", test_stream_cmd_parser_invalid_format },
	{ "stream decoded data free null", test_stream_decoded_data_free_null },
	{ "stream data out free null", test_stream_data_out_free_null },
	{ "stream data in free null", test_stream_data_in_free_null },
	{ "parquet data free null", test_parquet_data_free_null },
	{ "raw stream register unregister", test_raw_stream_register_unregister },
	{ "stream multiple elements", test_stream_multiple_elements },
	{ "stream_msg_payload v3 and skip", test_stream_msg_payload_v3_and_skip },
	{ "stream_msg_payload v5", test_stream_msg_payload_v5 },
	{ "stream_msg_payload body fallback", test_stream_msg_payload_body_fallback },
	{ NULL, NULL },
};
