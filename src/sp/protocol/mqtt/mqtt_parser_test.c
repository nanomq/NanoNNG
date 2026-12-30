#include "core/nng_impl.h"
#include "nng/protocol/mqtt/mqtt.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include <assert.h>
#include <nuts.h>
#include <stdio.h>

static void test_pub_extra(void)
{
	pub_extra *extra = NULL;
	NUTS_TRUE((extra = pub_extra_alloc(extra)) != NULL);
	pub_extra_set_qos(extra, 0);
	uint8_t qos = pub_extra_get_qos(extra);
	NUTS_TRUE(qos == 0);
	pub_extra_set_packet_id(extra, 12);
	uint16_t pkt_id = pub_extra_get_packet_id(extra);
	NUTS_TRUE(pkt_id == 12);
	char *msg = "message";
	pub_extra_set_msg(extra, msg);
	char *m = (char *) pub_extra_get_msg(extra);
	NUTS_TRUE(strcmp(msg, m) == 0);
	pub_extra_free(extra);
}

static void
test_utf8_check(void)
{
	uint8_t src[] = { 0x24, 0x4D, 0x51, 0x54, 0x54, '\0' };
	uint8_t src_0[] = { 0x00, 0x4D, 0x51, 0x54, 0x54, '\0' };
	uint8_t src_C0[] = { 0xC0, 0x4D, 0x51, 0x54, 0x54, '\0' };
	uint8_t src_F6[] = { 0xF6, 0x4D, 0x51, 0x54, 0x54, '\0' };
	uint8_t src_FF[] = { 0xFF, 0x4D, 0x51, 0x54, 0x54, '\0' };

	NUTS_PASS(utf8_check((char *) src, strlen((char *) src) - 1));
	// test oversize & NULL src.
	NUTS_FAIL(utf8_check((char *) src, 65537), ERR_INVAL);
	NUTS_FAIL(utf8_check(NULL, 0), ERR_INVAL);
	// test control characters.
	src[0] = 0x04;
	NUTS_FAIL(utf8_check((char *) src, strlen((char *) src) - 1),
	    ERR_MALFORMED_UTF8);
	// test malformed utf8
	NUTS_FAIL(utf8_check((char *) src_0, 4), ERR_MALFORMED_UTF8);
	NUTS_FAIL(utf8_check((char *) src_C0, strlen((char *) src_C0) - 1),
	    ERR_MALFORMED_UTF8);
	NUTS_FAIL(utf8_check((char *) src_F6, strlen((char *) src_F6) - 1),
	    ERR_MALFORMED_UTF8);
	NUTS_FAIL(utf8_check((char *) src_FF, strlen((char *) src_FF) - 1),
	    ERR_MALFORMED_UTF8);
}

static void
test_utf8_ascii_boundaries(void)
{
	// Check multibyte sequences and truncated input at each byte offset.
	char buf[68];
	for (size_t i = 0; i <= 64; i++) {
		memset(buf, 'a', sizeof(buf));
		NUTS_PASS(utf8_check(buf, i));
		buf[i] = 0;
		NUTS_FAIL(utf8_check(buf, sizeof(buf)), ERR_MALFORMED_UTF8);
		buf[i] = 0x7f;
		NUTS_FAIL(utf8_check(buf, sizeof(buf)), ERR_MALFORMED_UTF8);
		memcpy(buf + i, "\xc2\xa2", 2);
		NUTS_FAIL(utf8_check(buf, i + 1), ERR_MALFORMED_UTF8);
		NUTS_PASS(utf8_check(buf, i + 2));
		memcpy(buf + i, "\xed\xa0\x80", 3);
		NUTS_FAIL(utf8_check(buf, sizeof(buf)), ERR_MALFORMED_UTF8);
		memcpy(buf + i, "\xf0\x9f\x98\x80", 4);
		NUTS_PASS(utf8_check(buf, sizeof(buf)));
	}
}

static void
test_get_utf8_str(void)
{
	uint8_t  src[] = { 0x00, 0x05, 0x24, 0x4D, 0x51, 0x54, 0x54, '\0' };
	uint32_t pos   = 0;
	char    *dest;
	// test for correct src.
	NUTS_ASSERT(get_utf8_str(&dest, src, &pos, 8) == 5);
	NUTS_MATCH((char *) dest, "$MQTT");
	src[2] = 0x04;
	pos    = 0;
	// test for non-utf8 src.
	NUTS_FAIL(get_utf8_str(&dest, src, &pos, -1), -1);
}

static void
test_copyn_utf8_str(void)
{
	uint8_t  src[]   = { 0x00, 0x05, 0x24, 0x4D, 0x51, 0x54, 0x54, '\0' };
	uint32_t pos     = 0;
	int      str_len = 0;
	int      limit   = 20;
	uint8_t *ptr_rv  = NULL;
	// test src.
	ptr_rv = copyn_utf8_str(src, &pos, &str_len, limit);
	NUTS_MATCH((char *) ptr_rv, "$MQTT");
	nng_free(ptr_rv, sizeof(ptr_rv));
	// test for buffer overflow.
	limit   = 1;
	pos     = 0;
	str_len = 0;
	NUTS_ASSERT(copyn_utf8_str(src, &pos, &str_len, limit) == NULL);
	NUTS_TRUE(str_len == -1 && pos == 0);
	limit   = 2;
	pos     = 0;
	str_len = 0;
	NUTS_ASSERT(copyn_utf8_str(src, &pos, &str_len, limit) == NULL);
	NUTS_TRUE(str_len == -1);
	src[1] = 0;
	pos    = 0;
	ptr_rv = copyn_utf8_str(src, &pos, &str_len, 2);
	NUTS_NULL(ptr_rv);
	NUTS_TRUE(str_len == 0 && pos == 2);
}

static void
test_copyn_str(void)
{
	uint8_t  src[]   = { 0x00, 0x05, 0x24, 0x4D, 0x51, 0x54, 0x54, '\0' };
	uint32_t pos     = 0;
	int      str_len = 0;
	int      limit   = 20;
	uint8_t *ptr_rv  = NULL;

	ptr_rv = copyn_str(src, &pos, &str_len, limit);
	NUTS_MATCH((char *) ptr_rv, "$MQTT");
	nng_free(ptr_rv, sizeof(ptr_rv));

	ptr_rv = copyn_str(NULL, &pos, &str_len, limit);
	NUTS_NULL(ptr_rv);

	limit  = 1;
	ptr_rv = copyn_str(src, &pos, &str_len, limit);
	NUTS_NULL(ptr_rv);
	NUTS_TRUE(str_len == -1);
}

static void
test_connect_versions(void)
{
	// Keep the bridge bit, explicit empty username and v5 assigned ID.
	uint8_t bridge[] = { 0x10, 14, 0, 4, 'M', 'Q', 'T', 'T',
		0x84, 0x82, 0, 60, 0, 0, 0, 0 };
	uint8_t v5[] = { 0x10, 13, 0, 4, 'M', 'Q', 'T', 'T',
		5, 0, 0, 60, 0, 0, 0 };
	uint8_t v31[] = { 0x10, 15, 0, 6, 'M', 'Q', 'I', 's', 'd', 'p',
		3, 2, 0, 60, 0, 1, 'x' };
	conn_param *cp;
	NUTS_PASS(conn_param_alloc(&cp));
	NUTS_PASS(conn_handler(bridge, cp, sizeof(bridge)));
	NUTS_TRUE(conn_param_get_protover(cp) == MQTT_PROTOCOL_VERSION_v311);
	conn_param_free(cp);
	NUTS_PASS(conn_param_alloc(&cp));
	NUTS_PASS(conn_handler(v5, cp, sizeof(v5)));
	NUTS_TRUE(conn_param_get_clientid(cp) != NULL);
	conn_param_free(cp);
	NUTS_PASS(conn_param_alloc(&cp));
	NUTS_PASS(conn_handler(v31, cp, sizeof(v31)));
	conn_param_free(cp);
	v31[10] = 4;
	NUTS_PASS(conn_param_alloc(&cp));
	NUTS_FAIL(conn_handler(v31, cp, sizeof(v31)), UNSUPPORTED_PROTOCOL_VERSION);
	conn_param_free(cp);
}

static void
test_will_delay(void)
{
	uint8_t pkt[] = { 0x10, 26, 0, 4, 'M', 'Q', 'T', 'T', 5, 6, 0, 60,
		0, 0, 1, 'x', 5, WILL_DELAY_INTERVAL, 0xff, 0xff, 0xff, 0xff,
		0, 1, 't', 0, 1, 'x' };
	conn_param *cp;

	NUTS_PASS(conn_param_alloc(&cp));
	NUTS_PASS(conn_handler(pkt, cp, sizeof(pkt)));
	NUTS_TRUE(cp->will_delay_seconds == UINT32_MAX);
	NUTS_TRUE(conn_param_get_will_delay_timestamp(cp) == 0);
	conn_param_free(cp);
}

static void
check_connack_limits(uint8_t *pkt, size_t len, uint32_t client_max,
    uint32_t configured, uint32_t advertised)
{
	conn_param *cp;
	nng_msg    *msg;
	conf        cfg = { 0 };
	property   *prop;
	uint32_t    pos = 2, prop_len = 0;

	cfg.max_packet_size        = configured;
	cfg.client_max_packet_size = 2048;
	cfg.max_topic_alias        = 7;

	NUTS_PASS(conn_param_alloc(&cp));
	NUTS_PASS(conn_handler(pkt, cp, len));
	NUTS_PASS(nng_msg_alloc(&msg, 0));
	nmq_connack_encode(msg, &cfg, cp, 0);

	prop = decode_buf_properties(nng_msg_body(msg),
	    (uint32_t) nng_msg_len(msg), &pos, &prop_len, true);
	NUTS_ASSERT(prop != NULL);
	// The client's own limits must not come back as the broker's.
	NUTS_ASSERT(property_get_value(prop, RECEIVE_MAXIMUM) != NULL);
	NUTS_TRUE(property_get_value(prop, RECEIVE_MAXIMUM)->p_value.u16 ==
	    NANO_MAX_QOS_PACKET);
	NUTS_ASSERT(property_get_value(prop, MAXIMUM_PACKET_SIZE) != NULL);
	NUTS_TRUE(property_get_value(prop, MAXIMUM_PACKET_SIZE)->p_value.u32 ==
	    advertised);
	NUTS_ASSERT(property_get_value(prop, TOPIC_ALIAS_MAXIMUM) != NULL);
	NUTS_TRUE(
	    property_get_value(prop, TOPIC_ALIAS_MAXIMUM)->p_value.u16 == 7);
	NUTS_ASSERT(
	    property_get_value(prop, ASSIGNED_CLIENT_IDENTIFIER) != NULL);
	// What we may send to the client is still up to the client.
	NUTS_TRUE(cp->max_packet_size == client_max);

	property_free(prop);
	nng_msg_free(msg);
	conn_param_free(cp);
}

static void
test_connack_limits(void)
{
	// Receive Maximum 16 and Maximum Packet Size 100, empty client ID
	uint8_t limits[] = { 0x10, 21, 0, 4, 'M', 'Q', 'T', 'T', 5, 2, 0, 60,
		8, 0x21, 0, 16, 0x27, 0, 0, 0, 100, 0, 0 };
	uint8_t none[]   = { 0x10, 13, 0, 4, 'M', 'Q', 'T', 'T', 5, 2, 0, 60,
		0, 0, 0 };

	check_connack_limits(limits, sizeof(limits), 100, 4096, 4096);
	check_connack_limits(none, sizeof(none), 2048, 4096, 4096);
	check_connack_limits(limits, sizeof(limits), 100, 256u << 20, 268435455);
	check_connack_limits(none, sizeof(none), 2048, 256u << 20, 268435455);
}

static void
test_connect_credential_lengths(void)
{
	uint8_t v31[] = { 0x10, 15, 0, 6, 'M', 'Q', 'I', 's', 'd', 'p',
		3, 0x82, 0, 60, 0, 1, 'x', 0, 1, 'u' };
	uint8_t v311[] = { 0x10, 13, 0, 4, 'M', 'Q', 'T', 'T',
		4, 0x82, 0, 60, 0, 1, 'x', 0, 1, 'u' };
	conn_param *cp;
	// Only MQTT 3.1 allows a missing trailing credential. Neither
	// version accepts a one-byte fragment of its two-byte length.
	for (int i = 0; i < 2; i++) {
		uint8_t *pkt = i == 0 ? v31 : v311;
		size_t flags = i == 0 ? 11 : 9;
		NUTS_PASS(conn_param_alloc(&cp));
		NUTS_TRUE(conn_handler(pkt, cp, pkt[1] + 2) ==
		    (i == 0 ? 0 : PAYLOAD_FORMAT_INVALID));
		conn_param_free(cp);
		pkt[1]++;
		if (i == 0) {
			// The declared packet has not ended. MQTT 3.1's omitted
			// credential exception cannot accept an incomplete packet.
			NUTS_PASS(conn_param_alloc(&cp));
			NUTS_FAIL(conn_handler(pkt, cp, pkt[1] + 1), PROTOCOL_ERROR);
			conn_param_free(cp);
		}
		NUTS_PASS(conn_param_alloc(&cp));
		NUTS_FAIL(conn_handler(pkt, cp, pkt[1] + 2), PAYLOAD_FORMAT_INVALID);
		conn_param_free(cp);
		pkt[1] += 2;
		pkt[flags] |= 0x40;
		NUTS_PASS(conn_param_alloc(&cp));
		NUTS_TRUE(conn_handler(pkt, cp, pkt[1] + 2) ==
		    (i == 0 ? 0 : PAYLOAD_FORMAT_INVALID));
		conn_param_free(cp);
	}
}

static void
test_get_variable_binary(void)
{
	char   *dest;
	uint8_t src[] = { 0x00, 0x05, 0x24, 0x4D, 0x51, 0x54, 0x54, '\0' };

	NUTS_ASSERT(get_variable_binary((uint8_t **) &dest, src) == 5);
	NUTS_MATCH(dest, "$MQTT");
}

static void
test_ws_msg_adaptor(void)
{
	uint8_t  packet[] = { 0x00, 0x05, 0x12, 0x22, 0x23, 0x24, '\0' };
	nng_msg *dst;
	nng_msg_alloc(&dst, 10);

	NUTS_PASS(ws_msg_adaptor(packet, dst));

	nng_msg_free(dst);
}

static void
test_hash(void)
{
	char *str  = "test";
	char *str2 = "testTEST";
	NUTS_ASSERT(DJBHash(str) == 2090756197);
	NUTS_ASSERT(DJBHashn(str, strlen(str)) == 2090756197);
	NUTS_ASSERT(fnv1a_hashn(str, strlen(str)) == (uint32_t)-1345293851); 
	NUTS_ASSERT(crc_hashn(str, strlen(str)) == 191);
	NUTS_ASSERT(DJBHash64(str) == 6385723493);
	NUTS_ASSERT(DJBHash64n((uint8_t *)str, strlen(str)) == 6385723493);

	NUTS_ASSERT(crc32_hashn(str2, strlen(str2)) == (uint32_t)-620996987);
	NUTS_ASSERT(crc32c_hashn(str2, strlen(str2)) == 788723578);
}

static void
test_topic_filter(void)
{
	NUTS_ASSERT(topic_filter("test/topic", "test/topic"));
	NUTS_ASSERT(topic_filter("test/#", "test/topic"));
	NUTS_ASSERT(topic_filter("test/#", "test"));
	NUTS_ASSERT(topic_filter("test/+", "test/"));
	NUTS_ASSERT(topic_filter("+/+/x", "//x"));
	NUTS_ASSERT(!topic_filter("test/+", "test"));
	NUTS_ASSERT(!topic_filter("test/+", "test/x/"));
	NUTS_ASSERT(!topic_filter("test/x#", "test/xy"));
	NUTS_ASSERT(!topic_filter(NULL, "test"));
	NUTS_ASSERT(!topic_filter("test", NULL));
}

static void
test_topic_filtern(void)
{
	const char input[] = { 'a', '/', 'b', '/', 'c' };

	NUTS_ASSERT(topic_filtern("a/b", input, 3));
	NUTS_ASSERT(!topic_filtern("a/b", input, 4));
	NUTS_ASSERT(topic_filtern("a/+", input, 3));
	NUTS_ASSERT(!topic_filtern("a/+", input, sizeof(input)));
	NUTS_ASSERT(topic_filtern("a/+/c", input, sizeof(input)));
	NUTS_ASSERT(topic_filtern("a/#", input, 1));
	NUTS_ASSERT(topic_filtern("+", input, 0));
	NUTS_ASSERT(topic_filtern("a/+", "a/b\0/c", 5));
}

static void
test_shared_filter_skip(void)
{
	const char *filter;

	// shared subscription: strip "$share/<group>/" prefix
	filter = shared_filter_skip("$share/g1/t/x");
	NUTS_MATCH(filter, "t/x");
	NUTS_ASSERT(topic_filtern(filter, "t/x", strlen("t/x")) == true);

	// wildcard remainders still match after stripping
	filter = shared_filter_skip("$share/g1/#");
	NUTS_MATCH(filter, "#");
	NUTS_ASSERT(topic_filtern(filter, "t/x", strlen("t/x")) == true);

	filter = shared_filter_skip("$share/g1/t/+");
	NUTS_MATCH(filter, "t/+");
	NUTS_ASSERT(topic_filtern(filter, "t/x", strlen("t/x")) == true);

	// non-shared filters pass through unchanged (same pointer)
	const char *plain = "t/x";
	NUTS_ASSERT(shared_filter_skip(plain) == plain);
	const char *sys = "$sys/broker/uptime";
	NUTS_ASSERT(shared_filter_skip(sys) == sys);

	// malformed: no topic filter after the group
	const char *broken = "$share/g1";
	filter = shared_filter_skip(broken);
	NUTS_ASSERT(filter == broken);
	NUTS_ASSERT(topic_filtern(filter, "t/x", strlen("t/x")) == false);

	// malformed: empty remainder after the group separator
	const char *trailing = "$share/g1/";
	NUTS_ASSERT(shared_filter_skip(trailing) == trailing);

	// "$share/" alone and "$shareX/..." are not shared filters
	const char *empty = "$share/";
	NUTS_ASSERT(shared_filter_skip(empty) == empty);
	const char *fake = "$shareX/g1/t";
	NUTS_ASSERT(shared_filter_skip(fake) == fake);

	// "$share" without any separator and the empty string
	const char *bare = "$share";
	NUTS_ASSERT(shared_filter_skip(bare) == bare);
	const char *blank = "";
	NUTS_ASSERT(shared_filter_skip(blank) == blank);

	// NULL is passed through without crashing
	NUTS_ASSERT(shared_filter_skip(NULL) == NULL);
}

static void
test_username_replacement(void)
{
	conn_param *cp;
	NUTS_PASS(conn_param_alloc(&cp));
	NUTS_NULL(conn_param_get_username(cp));
	conn_param_set_username(cp, "client");
	NUTS_ASSERT(conn_param_get_username(cp) != NULL);
	NUTS_MATCH((const char *) conn_param_get_username(cp), "client");
	conn_param_set_username(cp, (const char *) conn_param_get_username(cp));
	NUTS_MATCH((const char *) conn_param_get_username(cp), "client");
	conn_param_set_username(cp, NULL);
	NUTS_NULL(conn_param_get_username(cp));
	NUTS_TRUE((conn_param_get_con_flag(cp) & 0x80) == 0);
	conn_param_free(cp);
}

NUTS_TESTS = {
	{ "mqtt_parser ASCII and UTF-8 boundaries", test_utf8_ascii_boundaries },
	{ "mqtt_parser CONNECT credential lengths", test_connect_credential_lengths },
	{ "mqtt_parser CONNECT versions", test_connect_versions },
	{ "mqtt_parser Will has no deadline before disconnect", test_will_delay },
	{ "mqtt_parser CONNACK limits", test_connack_limits },
	{ "mqtt_parser username replacement", test_username_replacement },
	{ "mqtt_parser pub_extras", test_pub_extra },
	{ "mqtt_parser utf8_check", test_utf8_check },
	{ "mqtt_parser get_utf8_str", test_get_utf8_str },
	{ "mqtt_parser copyn_utf8_str", test_copyn_utf8_str },
	{ "mqtt_parser copyn_str", test_copyn_str },
	{ "mqtt_parser get_variable_binary", test_get_variable_binary },
	{ "mqtt_parser ws_msg_adaptor", test_ws_msg_adaptor },
	// TODO more tests needed.
	{ "mqtt_parser hash", test_hash },
	// TODO more tests needed.
	{ "mqtt_parser topic_filter", test_topic_filter },
	{ "mqtt_parser topic_filtern", test_topic_filtern },
	{ "mqtt_parser shared_filter_skip", test_shared_filter_skip },

	{ NULL, NULL },
};
