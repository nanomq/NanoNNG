// Subscription metadata decoding without a listener or transport.
#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "nng/supplemental/nanolib/hash_table.h"
#include <nuts.h>

static const uint8_t versions[] = {
	MQTT_PROTOCOL_VERSION_v311, MQTT_PROTOCOL_VERSION_v5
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

static void
free_list(nni_list *list)
{
	struct subinfo *info;
	while ((info = nni_list_first(list)) != NULL) {
		nni_list_remove(list, info);
		nng_strfree(info->topic);
		nng_free(info, sizeof(*info));
	}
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
		free_list(&list);
	}
}

static void
test_unsubscribe_long_topic(void)
{
	uint8_t topic[303] = { 1, 44 }; // 300-byte topic plus subscription option
	memset(topic + 2, 'x', 300);
	topic[302] = 1;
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
		NUTS_TRUE(strlen(info->topic) == 300);
		nng_msg_free(msg);
		msg = payload_message(
		    ver, props, sizeof(props), topic, sizeof(topic) - 1);
		NUTS_TRUE(nmq_unsubinfo_decode(msg, &list, ver) == 1);
		NUTS_TRUE(nni_list_empty(&list));
		nng_msg_free(msg);
		free_list(&list);
	}
}

NUTS_TESTS = {
	{ "subinfo valid subscriptions and updates",
	    test_valid_subscriptions_and_updates },
	{ "subinfo unsubscribe long topic", test_unsubscribe_long_topic },
	{ NULL, NULL },
};
