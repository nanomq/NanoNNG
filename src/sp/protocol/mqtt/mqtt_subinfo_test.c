// Subscription metadata decoding without a listener or transport.
#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "nng/protocol/mqtt/nmq_mqtt.h"
#include "nng/supplemental/nanolib/hash_table.h"
#include "supplemental/mqtt/mqtt_msg.h"
#include <nuts.h>

static const uint8_t versions[] = {
	MQTT_PROTOCOL_VERSION_v31, MQTT_PROTOCOL_VERSION_v311,
	MQTT_PROTOCOL_VERSION_v5
};

static nng_msg *
payload_message(uint8_t ver, const uint8_t *props, size_t prop_len,
    const uint8_t *payload, size_t len)
{
	nng_msg *msg;
	NUTS_ASSERT(nng_msg_alloc(&msg, 0) == 0);
	NUTS_ASSERT(nng_msg_append_u16(msg, 1) == 0);
	if (ver == MQTT_PROTOCOL_VERSION_v5) {
		uint8_t size[4];
		NUTS_ASSERT(prop_len <= 268435455);
		size_t size_len = put_var_integer(size, (uint32_t) prop_len);
		NUTS_ASSERT(nng_msg_append(msg, size, size_len) == 0);
		if (prop_len != 0) {
			NUTS_ASSERT(nng_msg_append(msg, props, prop_len) == 0);
		}
	}
	NUTS_ASSERT(nng_msg_append(msg, payload, len) == 0);
	return msg;
}

static struct subinfo *
find_topic(nni_list *list, const char *topic)
{
	struct subinfo *info;
	NNI_LIST_FOREACH(list, info) {
		if (strcmp(info->topic, topic) == 0) {
			return info;
		}
	}
	return NULL;
}

static void
test_valid_subscriptions_and_updates(void)
{
	const uint8_t props[] = {
		SUBSCRIPTION_IDENTIFIER, 0xc1, 0x02,
		USER_PROPERTY, 0, 1, 'k', 0, 1, 'v'
	};
	uint8_t topics[] = { 0, 4, 'k', 'e', 'e', 'p', 0x2d,
		0, 3, 'n', 'e', 'w', 2 };
	const uint8_t update[] = { 0, 4, 'k', 'e', 'e', 'p', 2 };
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(versions); i++) {
		uint8_t ver = versions[i];
		bool    v5  = ver == MQTT_PROTOCOL_VERSION_v5;
		topics[6] = v5 ? 0x2d : 1;
		nni_list list;
		NNI_LIST_INIT(&list, struct subinfo, node);
		nng_msg *msg = payload_message(
		    ver, props, sizeof(props), topics, sizeof(topics));
		NUTS_TRUE(nmq_subinfo_decode(msg, &list, ver) == 2);
		struct subinfo *info = find_topic(&list, "keep");
		NUTS_ASSERT(info != NULL);
		NUTS_TRUE(info->subid == (v5 ? 321 : 0));
		NUTS_TRUE(info->qos == 1 && info->no_local == v5);
		NUTS_TRUE(info->rap == v5);
		NUTS_TRUE(info->retain_handling == (v5 ? 2 : 0));
		NUTS_ASSERT(find_topic(&list, "new") != NULL);
		topic_queue *queue = NULL;
		NUTS_TRUE(nmq_subtopic_decode(msg, ver, &queue) == 2);
		NUTS_ASSERT(queue != NULL && queue->next != NULL);
		NUTS_MATCH(queue->topic, "keep");
		NUTS_MATCH(queue->next->topic, "new");
		NUTS_TRUE(queue->next->next == NULL);
		topic_queue_release(queue);
		nng_msg_free(msg);

		nni_list empty;
		NNI_LIST_INIT(&empty, struct subinfo, node);
		nni_list *old = &list, *resumed = &empty;
		nni_mqtt_subinfo_move(&resumed, &old);
		NUTS_TRUE(old == &empty && nni_list_empty(old));
		nni_mqtt_subinfo_clear(old);
		NUTS_ASSERT(resumed == &list && nni_list_first(resumed) == info);
		NUTS_TRUE(info->topic_len == 4);
		NUTS_MATCH(info->topic, "keep");
		NUTS_ASSERT(find_topic(resumed, "new") != NULL);

		msg = payload_message(ver, NULL, 0, update, sizeof(update));
		NUTS_TRUE(nmq_subinfo_decode(msg, &list, ver) == 1);
		info = find_topic(&list, "keep");
		NUTS_ASSERT(info != NULL);
		NUTS_TRUE(info->subid == 0);
		NUTS_TRUE(info->qos == 2 && info->no_local == 0);
		NUTS_TRUE(info->rap == 0 && info->retain_handling == 0);
		size_t count = 0;
		NNI_LIST_FOREACH(&list, info) {
			count++;
		}
		NUTS_TRUE(count == 2);
		NUTS_TRUE(find_topic(&list, "new") != NULL);
		nng_msg_free(msg);
		if (v5) {
			const uint8_t max_subid[] = {
				SUBSCRIPTION_IDENTIFIER, 0xff, 0xff, 0xff, 0x7f
			};
			msg = payload_message(ver, max_subid, sizeof(max_subid),
			    update, sizeof(update));
			NUTS_TRUE(nmq_subinfo_decode(msg, &list, ver) == 1);
			info = find_topic(&list, "keep");
			NUTS_ASSERT(info != NULL);
			NUTS_TRUE(info->subid == 268435455);
			nng_msg_free(msg);
		}
		nni_mqtt_subinfo_clear(&list);
	}
}

static void
test_subscription_flags(void)
{
	const uint8_t topic[] = { 0, 1, 'x', 1 };
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(versions); i++) {
		uint8_t ver = versions[i];
		for (uint8_t flags = 0; flags < 16; flags++) {
			// Only MQTT 3.1 permits a retry with DUP set.
			bool valid = flags == 0x02 ||
			    (ver == MQTT_PROTOCOL_VERSION_v31 && flags == 0x0a);
			int expected = valid ? 1 : -1;
			nni_list list;
			NNI_LIST_INIT(&list, struct subinfo, node);
			nng_msg *msg = payload_message(
			    ver, NULL, 0, topic, sizeof(topic));
			uint8_t header[] = { CMD_SUBSCRIBE | flags,
				(uint8_t) nng_msg_len(msg) };
			NUTS_PASS(nng_msg_header_append(
			    msg, header, sizeof(header)));
			NUTS_TRUE(nmq_subinfo_decode(msg, &list, ver) == expected);
			NUTS_TRUE(nni_list_empty(&list) == !valid);
			if (!valid) {
				// Seed the list for the matching UNSUBSCRIBE check.
				nng_msg_header_clear(msg);
				NUTS_ASSERT(nmq_subinfo_decode(msg, &list, ver) == 1);
			}
			nng_msg_free(msg);

			msg = payload_message(ver, NULL, 0, topic, sizeof(topic) - 1);
			header[0] = CMD_UNSUBSCRIBE | flags;
			header[1] = (uint8_t) nng_msg_len(msg);
			NUTS_PASS(nng_msg_header_append(
			    msg, header, sizeof(header)));
			NUTS_TRUE(nmq_unsubinfo_decode(msg, &list, ver) == expected);
			NUTS_TRUE(nni_list_empty(&list) == valid);
			nng_msg_free(msg);
			nni_mqtt_subinfo_clear(&list);
		}
	}
}

static void
test_invalid_later_filter_preserves_subscriptions(void)
{
	const uint8_t props[] = { SUBSCRIPTION_IDENTIFIER, 11 };
	const uint8_t seed[]  = { 0, 4, 'k', 'e', 'e', 'p', 1 };
	const uint8_t update[] = { 0, 4, 'k', 'e', 'e', 'p', 2 };
	static const struct {
		bool    unsubscribe;
		int     error;
		size_t  len;
		uint8_t payload[16];
	} cases[] = {
		{ false, -1, 0, { 0 } },
		{ true, -1, 0, { 0 } },
		{ false, -1, 4, { 0, 1, 'x', 0x30 } }, // Retain Handling 3
		{ false, -1, 4, { 0, 1, 'x', 0x40 } }, // Reserved bit
		// Empty filter after an update or removal of "keep".
		{ false, -1, 10, { 0, 4, 'k', 'e', 'e', 'p', 2, 0, 0, 0 } },
		{ true, -1, 8, { 0, 4, 'k', 'e', 'e', 'p', 0, 0 } },
		// Invalid QoS or embedded NUL after a valid update.
		{ false, -1, 10, { 0, 1, 'x', 1, 0, 3, 'a', 'b', 'c', 3 } },
		{ false, -1, 9, { 0, 1, 'x', 1, 0, 2, 'a', 0, 1 } },
		{ true, -1, 7, { 0, 5, 'k', 'e', 'e', 'p', 0 } },
		// A later invalid UTF-8 sequence or wildcard must roll back "keep".
		{ false, -1, 11, { 0, 4, 'k', 'e', 'e', 'p', 2, 0, 1, 0xc2, 1 } },
		{ true, -1, 9, { 0, 4, 'k', 'e', 'e', 'p', 0, 1, 0xc2 } },
		{ false, -1, 12, { 0, 4, 'k', 'e', 'e', 'p', 2, 0, 2, '+', 'x', 1 } },
		{ true, -1, 10, { 0, 4, 'k', 'e', 'e', 'p', 0, 2, 'x', '#' } },
		{ false, -1, 13, { 0, 10, '$', 's', 'h', 'a', 'r', 'e', '/', '+', '/', 'x', 0 } },
		{ false, -1, 13, { 0, 10, '$', 's', 'h', 'a', 'r', 'e', '/', 'g', '/', '#', 4 } },
		// Missing subscription option or truncated topic.
		{ false, -3, 10, { 0, 4, 'k', 'e', 'e', 'p', 2, 0, 1, 'x' } },
		{ false, -3, 9, { 0, 3, 'n', 'e', 'w', 1, 0, 1, 'x' } },
		{ true, -3, 9, { 0, 4, 'k', 'e', 'e', 'p', 0, 2, 'x' } },
	};
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(versions); i++) {
		uint8_t ver = versions[i];
		for (size_t j = 0; j < NNI_NUM_ELEMENTS(cases); j++) {
			nni_list list;
			NNI_LIST_INIT(&list, struct subinfo, node);
			nng_msg *msg = payload_message(
			    ver, props, sizeof(props), seed, sizeof(seed));
			NUTS_ASSERT(nmq_subinfo_decode(msg, &list, ver) == 1);
			nng_msg_free(msg);
			struct subinfo *original = nni_list_first(&list);

			msg = payload_message(ver, NULL, 0, cases[j].payload,
			    cases[j].len);
			int rv = cases[j].unsubscribe
			    ? nmq_unsubinfo_decode(msg, &list, ver)
			    : nmq_subinfo_decode(msg, &list, ver);
			if (!cases[j].unsubscribe) {
				topic_queue sentinel = { 0 };
				topic_queue *output = &sentinel;
				NUTS_TRUE(nmq_subtopic_decode(msg, ver, &output) == cases[j].error);
				NUTS_TRUE(output == &sentinel);
			}
			nng_msg_free(msg);
			NUTS_TRUE(rv == cases[j].error);
			struct subinfo *info = nni_list_first(&list);
			NUTS_ASSERT(info != NULL);
			NUTS_TRUE(info == original);
			NUTS_MATCH(info->topic, "keep");
			NUTS_TRUE(info->qos == 1);
			NUTS_TRUE(info->subid ==
			    (ver == MQTT_PROTOCOL_VERSION_v5 ? 11 : 0));
			NUTS_TRUE(nni_list_next(&list, info) == NULL);

			msg = payload_message(ver, NULL, 0, update, sizeof(update));
			NUTS_ASSERT(nmq_subinfo_decode(msg, &list, ver) == 1);
			nng_msg_free(msg);
			info = find_topic(&list, "keep");
			NUTS_ASSERT(info != NULL);
			NUTS_TRUE(info->qos == 2 && info->subid == 0);
			NUTS_TRUE(nni_list_first(&list) == nni_list_last(&list));
			nni_mqtt_subinfo_clear(&list);
		}
	}
}

static void
test_duplicate_and_prefix_filters(void)
{
	const uint8_t sub[] = { 0, 2, 'a', 'b', 0, 0, 1, 'a', 1,
		0, 1, 'a', 2 };
	const uint8_t unsub[] = { 0, 1, 'x', 0, 1, 'a' };
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(versions); i++) {
		uint8_t  ver = versions[i];
		nni_list list;
		NNI_LIST_INIT(&list, struct subinfo, node);
		nng_msg *msg = payload_message(ver, NULL, 0, sub, sizeof(sub));
		NUTS_TRUE(nmq_subinfo_decode(msg, &list, ver) == 3);
		nng_msg_free(msg);
		struct subinfo *info = find_topic(&list, "a");
		NUTS_ASSERT(info != NULL);
		NUTS_TRUE(info->qos == 2);

		// Count the missing filter and remove only the exact match.
		msg = payload_message(ver, NULL, 0, unsub, sizeof(unsub));
		NUTS_TRUE(nmq_unsubinfo_decode(msg, &list, ver) == 2);
		nng_msg_free(msg);
		info = nni_list_first(&list);
		NUTS_ASSERT(info != NULL);
		NUTS_MATCH(info->topic, "ab");
		NUTS_TRUE(nni_list_next(&list, info) == NULL);
		nni_mqtt_subinfo_clear(&list);
	}
}

static void
test_mixed_subscription_updates(void)
{
	const uint8_t seed[] = { 0, 1, 'a', 0, 0, 1, 'b', 1, 0, 1, 'c', 0 };
	const uint8_t changes[] = { 0, 1, 'd', 0, 0, 1, 'b', 2,
		0, 1, 'e', 1, 0, 1, 'a', 1, 0, 1, 'd', 2 };
	const char *order[] = { "c", "b", "e", "a", "d" };
	const uint8_t qos[] = { 0, 2, 1, 1, 2 };

	for (size_t i = 0; i < NNI_NUM_ELEMENTS(versions); i++) {
		uint8_t  ver = versions[i];
		nni_list list;
		NNI_LIST_INIT(&list, struct subinfo, node);
		nng_msg *msg = payload_message(ver, NULL, 0, seed, sizeof(seed));
		NUTS_ASSERT(nmq_subinfo_decode(msg, &list, ver) == 3);
		nng_msg_free(msg);
		struct subinfo *b = find_topic(&list, "b");
		msg = payload_message(ver, NULL, 0, changes, sizeof(changes));
		NUTS_ASSERT(nmq_subinfo_decode(msg, &list, ver) == 5);
		nng_msg_free(msg);
		NUTS_TRUE(find_topic(&list, "b") == b);
		struct subinfo *sn = nni_list_first(&list);
		for (size_t j = 0; j < NNI_NUM_ELEMENTS(order); j++) {
			NUTS_ASSERT(sn != NULL);
			NUTS_MATCH(sn->topic, order[j]);
			NUTS_TRUE(sn->qos == qos[j]);
			sn = nni_list_next(&list, sn);
		}
		NUTS_TRUE(sn == NULL);
		nni_mqtt_subinfo_clear(&list);
	}
}

static void
test_reordered_batch(void)
{
	// Exercise a reordered batch with a common suffix.
	uint8_t payload[40][8];
	nni_list list;
	NNI_LIST_INIT(&list, struct subinfo, node);
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < 40; i++) {
			uint8_t id = (uint8_t) ('A' + (pass ? 39 - i : i));
			uint8_t item[] = { 0, 5, id, '/', 's', 'u', 'b', pass };
			memcpy(payload[i], item, sizeof(item));
		}
		nng_msg *msg = payload_message(MQTT_PROTOCOL_VERSION_v5,
		    NULL, 0, &payload[0][0], sizeof(payload));
		NUTS_ASSERT(nmq_subinfo_decode(
		    msg, &list, MQTT_PROTOCOL_VERSION_v5) == 40);
		nng_msg_free(msg);
	}
	struct subinfo *sn = nni_list_first(&list);
	for (int i = 0; i < 40; i++) {
		NUTS_ASSERT(sn != NULL);
		NUTS_TRUE(sn->topic[0] == 'A' + 39 - i);
		NUTS_TRUE(sn->qos == 1);
		sn = nni_list_next(&list, sn);
	}
	NUTS_TRUE(sn == NULL);
	nni_mqtt_subinfo_clear(&list);
}

static void
test_large_subscription_batch(void)
{
	const uint8_t ver = MQTT_PROTOCOL_VERSION_v5;
	const uint8_t seed[] = { 0, 1, 'a', 0, 0, 1, 'b', 1 };
	const uint8_t updates[] = { 0, 1, 'a', 1, 0, 1, 'c', 2 };
	const uint8_t end[] = { 0, 1, 'a', 2 };
	nni_list list;
	NNI_LIST_INIT(&list, struct subinfo, node);
	nng_msg *msg = payload_message(ver, NULL, 0, seed, sizeof(seed));
	NUTS_ASSERT(nmq_subinfo_decode(msg, &list, ver) == 2);
	nng_msg_free(msg);
	struct subinfo *a = nni_list_first(&list);
	struct subinfo *b = nni_list_last(&list);

	msg = payload_message(ver, NULL, 0, updates, sizeof(updates));
	for (int i = 1; i < 1024; i++) {
		NUTS_PASS(nng_msg_append(msg, updates, sizeof(updates)));
	}
	NUTS_PASS(nng_msg_append(msg, end, sizeof(end)));
	uint8_t *tail = (uint8_t *) nng_msg_body(msg) + nng_msg_len(msg) - 2;
	*tail = 0xc2; // Invalid final filter rolls back the staged topic.
	NUTS_TRUE(nmq_subinfo_decode(msg, &list, ver) == -1);
	NUTS_TRUE(nni_list_first(&list) == a && nni_list_last(&list) == b);
	NUTS_TRUE(nni_list_next(&list, a) == b && a->qos == 0);
	*tail = 'a';
	NUTS_TRUE(nmq_subinfo_decode(msg, &list, ver) == 2049);
	NUTS_TRUE(nni_list_first(&list) == b && nni_list_last(&list) == a);
	struct subinfo *c = nni_list_next(&list, b);
	NUTS_ASSERT(c != NULL);
	NUTS_MATCH(c->topic, "c");
	NUTS_TRUE(nni_list_next(&list, c) == a && c->qos == 2 && a->qos == 2);
	nng_msg_free(msg);
	nni_mqtt_subinfo_clear(&list);
}

static void
test_unsubscribe_long_topic(void)
{
	// A maximum-length filter ending in a multibyte character exercises
	// the cached length and the unsigned comparison of the final byte.
	static uint8_t topic[2 + UINT16_MAX + 1] = { 0xff, 0xff };
	memset(topic + 2, 'x', UINT16_MAX - 2);
	topic[UINT16_MAX]     = 0xc2;
	topic[UINT16_MAX + 1] = 0xa2;
	topic[UINT16_MAX + 2] = 1;
	const uint8_t props[] = { USER_PROPERTY, 0, 1, 'k', 0, 1, 'v' };
	for (size_t i = 0; i < NNI_NUM_ELEMENTS(versions); i++) {
		uint8_t ver = versions[i];
		nni_list list;
		NNI_LIST_INIT(&list, struct subinfo, node);
		nng_msg *msg = payload_message(
		    ver, props, sizeof(props), topic, sizeof(topic));
		NUTS_TRUE(nmq_subinfo_decode(msg, &list, ver) == 1);
		struct subinfo *info = nni_list_first(&list);
		NUTS_ASSERT(info != NULL);
		NUTS_TRUE(info->topic_len == UINT16_MAX);
		NUTS_TRUE(strlen(info->topic) == UINT16_MAX);
		nng_msg_free(msg);
		msg = payload_message(
		    ver, props, sizeof(props), topic, sizeof(topic) - 1);
		NUTS_TRUE(nmq_unsubinfo_decode(msg, &list, ver) == 1);
		NUTS_TRUE(nni_list_empty(&list));
		nng_msg_free(msg);
		nni_mqtt_subinfo_clear(&list);
	}
}

static void
test_session_identity(void)
{
	conn_param *old, *fresh;
	NUTS_PASS(conn_param_alloc(&old));
	NUTS_PASS(conn_param_alloc(&fresh));
	NUTS_TRUE(nmq_session_compare(old, fresh));
	conn_param_set_username(old, "driver");
	NUTS_TRUE(!nmq_session_compare(old, fresh));
	conn_param_set_username(fresh, "driver");
	NUTS_TRUE(nmq_session_compare(old, fresh));
	old->tls_peer_cn = nng_strdup("vehicle");
	NUTS_TRUE(!nmq_session_compare(old, fresh));
	fresh->tls_peer_cn = nng_strdup("vehicle");
	NUTS_TRUE(nmq_session_compare(old, fresh));
	old->tls_subject = nng_strdup("CN=vehicle,O=plant1");
	fresh->tls_subject = nng_strdup("CN=vehicle,O=plant2");
	NUTS_TRUE(!nmq_session_compare(old, fresh));
	conn_param_free(fresh);
	conn_param_free(old);
}

NUTS_TESTS = {
	{ "subinfo resumed session identity", test_session_identity },
	{ "subinfo SUBSCRIBE and UNSUBSCRIBE flags", test_subscription_flags },
	{ "subinfo valid subscriptions and updates",
	    test_valid_subscriptions_and_updates },
	{ "subinfo invalid later filter preserves subscriptions",
	    test_invalid_later_filter_preserves_subscriptions },
	{ "subinfo duplicate and prefix filters",
	    test_duplicate_and_prefix_filters },
	{ "subinfo mixed subscription updates", test_mixed_subscription_updates },
	{ "subinfo reordered batch", test_reordered_batch },
	{ "subinfo large subscription batch", test_large_subscription_batch },
	{ "subinfo unsubscribe long topic", test_unsubscribe_long_topic },
	{ NULL, NULL },
};
