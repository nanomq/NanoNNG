#include "mqtt_msg.h"
#include <string.h>
#include "mqtt_qos_db.h"

int
nng_mqtt_msg_proto_data_alloc(nng_msg *msg)
{
	return nni_mqtt_msg_proto_data_alloc(msg);
}

void
nng_mqtt_msg_proto_data_free(nng_msg *msg)
{
	nni_mqtt_msg_proto_data_free(msg);
}

int
nng_mqtt_msg_alloc(nng_msg **msg, size_t sz)
{
	return nni_mqtt_msg_alloc(msg, sz);
}

int
nng_mqtt_msg_encode(nng_msg *msg)
{
	return nni_mqtt_msg_encode(msg);
}

int
nng_mqtt_msg_decode(nng_msg *msg)
{
	return nni_mqtt_msg_decode(msg);
}

int
nng_mqttv5_msg_encode(nng_msg *msg)
{
	return nni_mqttv5_msg_encode(msg);
}

int
nng_mqttv5_msg_decode(nng_msg *msg)
{
	return nni_mqttv5_msg_decode(msg);
}

int
nng_mqtt_msg_validate(nng_msg *msg, uint8_t proto_ver)
{
	return nni_mqtt_msg_validate(msg, proto_ver);
}

void
nng_mqtt_msg_set_packet_type(nng_msg *msg, nng_mqtt_packet_type packet_type)
{
	nni_mqtt_msg_set_packet_type(msg, (nni_mqtt_packet_type) packet_type);
}

nng_mqtt_packet_type
nng_mqtt_msg_get_packet_type(nng_msg *msg)
{
	return (nng_mqtt_packet_type) nni_mqtt_msg_get_packet_type(msg);
}

void
nng_mqtt_msg_set_sub_retain_bool(nng_msg *msg, bool retain)
{
	nni_mqtt_msg_set_sub_retain_bool(msg, retain);
}

bool
nng_mqtt_msg_get_sub_retain_bool(nng_msg *msg)
{
	return nni_mqtt_msg_get_sub_retain_bool(msg);
}

void
nng_mqtt_msg_set_connect_clean_session(nng_msg *msg, bool clean_session)
{
	nni_mqtt_msg_set_connect_clean_session(msg, clean_session);
}

void
nng_mqtt_msg_set_connect_will_retain(nng_msg *msg, bool will_retain)
{
	nni_mqtt_msg_set_connect_will_retain(msg, will_retain);
}

void
nng_mqtt_msg_set_connect_will_qos(nng_msg *msg, uint8_t will_qos)
{
	nni_mqtt_msg_set_connect_will_qos(msg, will_qos);
}

property *
nng_mqtt_msg_get_connect_will_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_will_property(msg);
}

bool
nng_mqtt_msg_get_connect_clean_session(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_clean_session(msg);
}

bool
nng_mqtt_msg_get_connect_will_retain(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_will_retain(msg);
}

uint8_t
nng_mqtt_msg_get_connect_will_qos(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_will_qos(msg);
}

void
nng_mqtt_msg_set_connect_proto_version(nng_msg *msg, uint8_t proto_version)
{
	nni_mqtt_msg_set_connect_proto_version(msg, proto_version);
}

void
nng_mqtt_msg_set_publish_proto_version(nng_msg *msg, uint8_t proto_version)
{
	nni_mqtt_msg_set_publish_proto_version(msg, proto_version);
}

void
nng_mqtt_msg_set_connect_keep_alive(nng_msg *msg, uint16_t keep_alive)
{
	nni_mqtt_msg_set_connect_keep_alive(msg, keep_alive);
}

void
nng_mqtt_msg_set_connect_client_id(nng_msg *msg, const char *client_id)
{
	nni_mqtt_msg_set_connect_client_id(msg, client_id);
}

void
nng_mqtt_msg_set_connect_will_topic(nng_msg *msg, const char *will_topic)
{
	nni_mqtt_msg_set_connect_will_topic(msg, will_topic);
}

void
nng_mqtt_msg_set_connect_will_msg(
    nng_msg *msg, uint8_t *will_msg, uint32_t len)
{
	nni_mqtt_msg_set_connect_will_msg(msg, will_msg, len);
}

void
nng_mqtt_msg_set_connect_user_name(nng_msg *msg, const char *user_name)
{
	nni_mqtt_msg_set_connect_user_name(msg, user_name);
}

void
nng_mqtt_msg_set_connect_password(nng_msg *msg, const char *password)
{
	nni_mqtt_msg_set_connect_password(msg, password);
}

void
nng_mqtt_msg_set_connect_property(nng_msg *msg, property *p)
{
	nni_mqtt_msg_set_connect_property(msg, p);
}

void
nng_mqtt_msg_set_connect_will_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_connect_will_property(msg, prop);
}

uint8_t
nng_mqtt_msg_get_connect_proto_version(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_proto_version(msg);
}

uint8_t
nng_mqtt_msg_get_publish_proto_version(nng_msg *msg)
{
	return nni_mqtt_msg_get_publish_proto_version(msg);
}

uint16_t
nng_mqtt_msg_get_connect_keep_alive(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_keep_alive(msg);
}

const char *
nng_mqtt_msg_get_connect_client_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_client_id(msg);
}

const char *
nng_mqtt_msg_get_connect_will_topic(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_will_topic(msg);
}

uint8_t *
nng_mqtt_msg_get_connect_will_msg(nng_msg *msg, uint32_t *len)
{
	return nni_mqtt_msg_get_connect_will_msg(msg, len);
}

const char *
nng_mqtt_msg_get_connect_user_name(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_user_name(msg);
}

const char *
nng_mqtt_msg_get_connect_password(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_password(msg);
}

property *
nng_mqtt_msg_get_connect_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_connect_property(msg);
}

void
nng_mqtt_msg_set_connack_return_code(nng_msg *msg, uint8_t return_code)
{
	nni_mqtt_msg_set_connack_return_code(msg, return_code);
}

void
nng_mqtt_msg_set_connack_flags(nng_msg *msg, uint8_t flags)
{
	nni_mqtt_msg_set_connack_flags(msg, flags);
}

void
nng_mqtt_msg_set_connack_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_connack_property(msg, prop);
}

uint8_t
nng_mqtt_msg_get_connack_return_code(nng_msg *msg)
{
	return nni_mqtt_msg_get_connack_return_code(msg);
}

uint8_t
nng_mqtt_msg_get_connack_flags(nng_msg *msg)
{
	return nni_mqtt_msg_get_connack_flags(msg);
}

property *
nng_mqtt_msg_get_connack_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_connack_property(msg);
}

void
nng_mqtt_msg_set_disconnect_reason_code(nng_msg *msg, uint8_t reason_code)
{
	nni_mqtt_msg_set_disconnect_reason_code(msg, reason_code);
}

property *
nng_mqtt_msg_get_disconnect_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_disconnect_property(msg);
}

void
nng_mqtt_msg_set_disconnect_property(nng_msg *msg, property *p)
{
	nni_mqtt_msg_set_disconnect_property(msg, p);
}

void
nng_mqtt_msg_set_publish_qos(nng_msg *msg, uint8_t qos)
{
	nni_mqtt_msg_set_publish_qos(msg, qos);
}

property *
nng_mqtt_msg_get_publish_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_publish_property(msg);
}

void
nng_mqtt_msg_set_publish_property(nng_msg *msg, property *p)
{
	nni_mqtt_msg_set_publish_property(msg, p);
}

uint8_t
nng_mqtt_msg_get_publish_qos(nng_msg *msg)
{
	return nni_mqtt_msg_get_publish_qos(msg);
}

void
nng_mqtt_msg_set_publish_retain(nng_msg *msg, bool retain)
{
	nni_mqtt_msg_set_publish_retain(msg, retain);
}

bool
nng_mqtt_msg_get_publish_retain(nng_msg *msg)
{
	return nni_mqtt_msg_get_publish_retain(msg);
}

void
nng_mqtt_msg_set_publish_dup(nng_msg *msg, bool dup)
{
	nni_mqtt_msg_set_publish_dup(msg, dup);
}

bool
nng_mqtt_msg_get_publish_dup(nng_msg *msg)
{
	return nni_mqtt_msg_get_publish_dup(msg);
}

/**
 * @brief set publishing topic for this msg
 * 		return 0 if scussed -1 invalid.
 * @param msg 
 * @param topic 
 * @return int 
 */
int
nng_mqtt_msg_set_publish_topic(nng_msg *msg, const char *topic)
{
	// Topic alias
	if (topic == NULL)
		return 0;
	// wild card
	if (strchr(topic, '#') != NULL || strchr(topic, '+') != NULL) {
		return -1;
	}
	return nni_mqtt_msg_set_publish_topic(msg, topic);
}
/**
 * @brief A customized API for free specific mqtt_buf only
 * 		  Only used in bridge_downward_msg_coding
 * @return None 
 */
void
nng_mqtt_msg_free_publish_buf(nng_msg *msg)
{
	nni_mqtt_proto_data *proto_data = nni_msg_get_proto_data(msg);
	mqtt_buf_free(&proto_data->var_header.publish.topic_name);
	mqtt_buf_free(&proto_data->payload.publish.payload);
}

int
nng_mqtt_msg_set_publish_topic_len(nng_msg *msg, uint32_t len)
{
	return nni_mqtt_msg_set_publish_topic_len(msg, len);
}

const char *
nng_mqtt_msg_get_publish_topic(nng_msg *msg, uint32_t *topic_len)
{
	return nni_mqtt_msg_get_publish_topic(msg, topic_len);
}

void
nng_mqtt_msg_set_publish_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_publish_packet_id(msg, packet_id);
}

uint16_t
nng_mqtt_msg_get_publish_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_publish_packet_id(msg);
}

// payload & topic must be set together!
int
nng_mqtt_msg_set_publish_payload(nng_msg *msg, uint8_t *payload, uint32_t len)
{
#ifndef NNG_PLATFORM_WINDOWS
	if (unlikely(len <= 0))
		return NNG_EINVAL;
#endif
	return nni_mqtt_msg_set_publish_payload(msg, payload, len);
}

// payload & topic must be set together!
uint8_t *
nng_mqtt_msg_get_publish_payload(nng_msg *msg, uint32_t *len)
{
	return nni_mqtt_msg_get_publish_payload(msg, len);
}

uint16_t
nng_mqtt_msg_get_puback_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_puback_packet_id(msg);
}

void
nng_mqtt_msg_set_puback_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_puback_packet_id(msg, packet_id);
}

property *
nng_mqtt_msg_get_puback_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_puback_property(msg);
}

void
nng_mqtt_msg_set_puback_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_puback_property(msg, prop);
}

property *
nng_mqtt_msg_get_pubrec_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_pubrec_property(msg);
}

void
nng_mqtt_msg_set_pubrec_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_pubrec_property(msg, prop);
}

property *
nng_mqtt_msg_get_pubrel_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_pubrel_property(msg);
}

void
nng_mqtt_msg_set_pubrel_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_pubrel_property(msg, prop);
}

property *
nng_mqtt_msg_get_pubcomp_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_pubcomp_property(msg);
}

void
nng_mqtt_msg_set_pubcomp_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_pubcomp_property(msg, prop);
}

uint16_t
nng_mqtt_msg_get_pubrec_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_pubrec_packet_id(msg);
}

void
nng_mqtt_msg_set_pubrec_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_pubrec_packet_id(msg, packet_id);
}

uint16_t
nng_mqtt_msg_get_pubrel_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_pubrel_packet_id(msg);
}

void
nng_mqtt_msg_set_pubrel_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_pubrel_packet_id(msg, packet_id);
}

uint16_t
nng_mqtt_msg_get_pubcomp_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_pubcomp_packet_id(msg);
}

void
nng_mqtt_msg_set_pubcomp_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_pubcomp_packet_id(msg, packet_id);
}

uint16_t
nng_mqtt_msg_get_subscribe_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_subscribe_packet_id(msg);
}

void
nng_mqtt_msg_set_subscribe_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_subscribe_packet_id(msg, packet_id);
}

void
nng_mqtt_msg_set_subscribe_topics(
    nng_msg *msg, nng_mqtt_topic_qos *topics, uint32_t topics_count)
{
	nni_mqtt_msg_set_subscribe_topics(
	    msg, (nni_mqtt_topic_qos *) topics, topics_count);
}

nng_mqtt_topic_qos *
nng_mqtt_msg_get_subscribe_topics(nng_msg *msg, uint32_t *topics_count)
{
	return nni_mqtt_msg_get_subscribe_topics(msg, topics_count);
}

property *
nng_mqtt_msg_get_subscribe_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_subscribe_property(msg);
}

void
nng_mqtt_msg_set_subscribe_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_subscribe_property(msg, prop);
}

uint16_t
nng_mqtt_msg_get_suback_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_suback_packet_id(msg);
}

void
nng_mqtt_msg_set_suback_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_suback_packet_id(msg, packet_id);
}
void
nng_mqtt_msg_set_suback_return_codes(
    nng_msg *msg, uint8_t *return_codes, uint32_t return_codes_count)
{
	nni_mqtt_msg_set_suback_return_codes(
	    msg, return_codes, return_codes_count);
}

uint8_t *
nng_mqtt_msg_get_suback_return_codes(
    nng_msg *msg, uint32_t *return_codes_counts)
{
	return nni_mqtt_msg_get_suback_return_codes(msg, return_codes_counts);
}

property *
nng_mqtt_msg_get_suback_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_suback_property(msg);
}

void
nng_mqtt_msg_set_suback_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_suback_property(msg, prop);
}

uint16_t
nng_mqtt_msg_get_unsubscribe_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_unsubscribe_packet_id(msg);
}

void
nng_mqtt_msg_set_unsubscribe_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_unsubscribe_packet_id(msg, packet_id);
}

void
nng_mqtt_msg_set_unsubscribe_topics(
    nng_msg *msg, nng_mqtt_topic *topics, uint32_t topics_count)
{
	nni_mqtt_msg_set_unsubscribe_topics(
	    msg, (nni_mqtt_topic *) topics, topics_count);
}

nng_mqtt_topic *
nng_mqtt_msg_get_unsubscribe_topics(nng_msg *msg, uint32_t *topics_count)
{
	return nni_mqtt_msg_get_unsubscribe_topics(msg, topics_count);
}

property *
nng_mqtt_msg_get_unsubscribe_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_unsubscribe_property(msg);
}

void
nng_mqtt_msg_set_unsubscribe_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_unsubscribe_property(msg, prop);
}

void
nng_mqtt_msg_set_unsuback_packet_id(nng_msg *msg, uint16_t packet_id)
{
	nni_mqtt_msg_set_unsuback_packet_id(msg, packet_id);
}

uint16_t
nng_mqtt_msg_get_unsuback_packet_id(nng_msg *msg)
{
	return nni_mqtt_msg_get_unsuback_packet_id(msg);
}

void
nng_mqtt_msg_set_unsuback_return_codes(
    nng_msg *msg, uint8_t *return_codes, uint32_t return_codes_count)
{
	nni_mqtt_msg_set_unsuback_return_codes(
	    msg, return_codes, return_codes_count);
}

uint8_t *
nng_mqtt_msg_get_unsuback_return_codes(
    nng_msg *msg, uint32_t *return_codes_counts)
{
	return nni_mqtt_msg_get_unsuback_return_codes(msg, return_codes_counts);
}


property *
nng_mqtt_msg_get_unsuback_property(nng_msg *msg)
{
	return nni_mqtt_msg_get_unsuback_property(msg);
}

void
nng_mqtt_msg_set_unsuback_property(nng_msg *msg, property *prop)
{
	nni_mqtt_msg_set_unsuback_property(msg, prop);
}

nng_mqtt_topic *
nng_mqtt_topic_array_create(size_t n)
{
	return nni_mqtt_topic_array_create(n);
}

void
nng_mqtt_topic_array_set(
    nng_mqtt_topic *topic, size_t n, const char *topic_name)
{
	nni_mqtt_topic_array_set(topic, n, topic_name, strlen(topic_name));
}

void
nng_mqtt_topic_array_free(nng_mqtt_topic *topic, size_t n)
{
	nni_mqtt_topic_array_free(topic, n);
}

nng_mqtt_topic_qos *
nng_mqtt_topic_qos_array_create(size_t n)
{
	return nni_mqtt_topic_qos_array_create(n);
}
/***
 * set each fields of nng_mqtt_topic_qos of a Sub packet
 * *topic_qos: array of topic/qos pair
 * index: target topic/qos pair
 * *topic_name: subscription topic, string with '\0'
 * qos : MQTT QoS
 * nocal: Subscription Options  no local
 * rap: Subscription Options    Retain as publish
 * rh: Subscription Options     Retain Handling
 * 
*/
void
nng_mqtt_topic_qos_array_set(nng_mqtt_topic_qos *topic_qos, size_t index,
    const char *topic_name, uint8_t qos, uint8_t nolocal, uint8_t rap,
    uint8_t rh)
{
	nni_mqtt_topic_qos_array_set(topic_qos, index, topic_name,
	    strlen(topic_name), qos, nolocal, rap, rh);
}

void
nng_mqtt_topic_qos_array_free(nng_mqtt_topic_qos *topic_qos, size_t n)
{
	nni_mqtt_topic_qos_array_free(topic_qos, n);
}

int
nng_mqtt_set_connect_cb(nng_socket sock, nng_pipe_cb cb, void *arg)
{
	return nng_pipe_notify(sock, NNG_PIPE_EV_ADD_POST, cb, arg);
}

int
nng_mqtt_set_disconnect_cb(nng_socket sock, nng_pipe_cb cb, void *arg)
{
	return nng_pipe_notify(sock, NNG_PIPE_EV_REM_POST, cb, arg);
}

void
nng_mqtt_msg_dump(
    nng_msg *msg, uint8_t *buffer, uint32_t len, bool print_bytes)
{
	nni_mqtt_msg_dump(msg, buffer, len, print_bytes);
}

uint32_t
get_mqtt_properties_len(property *prop)
{
	// 0 means no context of msg type
	return get_properties_len(prop, 0);
}

int
mqtt_property_free(property *prop)
{
	return property_free(prop);
}

void
mqtt_property_foreach(property *prop, void (*cb)(property *))
{
	property_foreach(prop, cb);
	return;
}

int
mqtt_property_dup(property **dup, const property *src)
{
	return property_dup(dup, src);
}

property *
mqtt_property_pub_by_will(property *will_prop)
{
	return property_pub_by_will(will_prop);
}

int
mqtt_property_value_copy(property *dst, const property *src)
{
	return property_value_copy(dst, src);
}

property *
mqtt_property_alloc(void)
{
	return property_alloc();
}

property *
mqtt_property_set_value_u8(uint8_t prop_id, uint8_t value)
{
	return property_set_value_u8(prop_id, value);
}

property *
mqtt_property_set_value_u16(uint8_t prop_id, uint16_t value)
{
	return property_set_value_u16(prop_id, value);
}

property *
mqtt_property_set_value_u32(uint8_t prop_id, uint32_t value)
{
	return property_set_value_u32(prop_id, value);
}

property *
mqtt_property_set_value_varint(uint8_t prop_id, uint32_t value)
{
	return property_set_value_varint(prop_id, value);
}

property *
mqtt_property_set_value_binary(uint8_t prop_id, uint8_t *value, uint32_t len, bool copy_value)
{
	return property_set_value_binary(prop_id, value, len, copy_value);
}

property *
mqtt_property_set_value_str( uint8_t prop_id, const char *value, uint32_t len, bool copy_value)
{
	return property_set_value_str(prop_id, value, len, copy_value);
}

property *
mqtt_property_set_value_strpair(uint8_t prop_id, const char *key, uint32_t key_len, const char *value, uint32_t value_len, bool copy_value)
{
	return property_set_value_strpair(prop_id, key, key_len, value, value_len, copy_value);
}

property_type_enum
mqtt_property_get_value_type(uint8_t prop_id)
{
	return property_get_value_type(prop_id);
}

property_data *
mqtt_property_get_value(property *prop, uint8_t prop_id)
{
	return property_get_value(prop, prop_id);
}

void
mqtt_property_append(property *prop_list, property *last)
{
	property_append(prop_list, last);
	return;
}

typedef struct {
	nni_lmq lmq;
	nni_mtx mtx;
	bool    in_flight;
} nng_mqtt_client_queue;

static size_t
nng_mqtt_client_take_queued(nng_mqtt_client_queue *queue, nng_msg **queued)
{
	size_t count = 0;

	while (count < NNG_MAX_SEND_LMQ &&
	    nni_lmq_get(&queue->lmq, &queued[count]) == 0) {
		count++;
	}
	return (count);
}

static void
nng_mqtt_client_fail_queued(
    nng_mqtt_client *client, nng_msg **queued, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		nng_msg_free(queued[i]);
		if (client->cb != NULL) {
			client->cb(client, NULL, client->obj);
		}
	}
}

static void
nng_mqtt_client_send_next_locked(
    nng_mqtt_client *client, nng_mqtt_client_queue *queue)
{
	nng_msg *msg;

	if (nni_lmq_get(&queue->lmq, &msg) == 0) {
		nng_aio_set_msg(client->send_aio, msg);
		nng_send_aio(client->sock, client->send_aio);
	} else {
		queue->in_flight = false;
	}
}

static void
nng_mqtt_client_send_cb(void* arg)
{
	nng_mqtt_client *client = (nng_mqtt_client *) arg;
	nng_aio *        aio    = client->send_aio;
	nng_mqtt_client_queue *queue  = (nng_mqtt_client_queue *) client->msgq;

	// in case of data conention while fini pipes
	int rv = nng_aio_result(aio);

	nng_msg *msg = nng_aio_get_msg(aio);
	nng_msg *queued[NNG_MAX_SEND_LMQ];
	size_t   queued_count = 0;
	nng_aio_set_msg(aio, NULL);
	if (rv != 0) {
		nni_mtx_lock(&queue->mtx);
		/* Snapshot queued requests before callbacks submit more. */
		queued_count = nng_mqtt_client_take_queued(queue, queued);
		nni_mtx_unlock(&queue->mtx);
		if (msg != NULL) {
			nng_msg_free(msg);
		}
		log_warn("bridge send failed rv%d %s", rv, nng_strerror(rv));
		if (client->cb != NULL) {
			client->cb(client, NULL, client->obj);
		}
		nng_mqtt_client_fail_queued(client, queued, queued_count);
		nni_mtx_lock(&queue->mtx);
		nng_mqtt_client_send_next_locked(client, queue);
		nni_mtx_unlock(&queue->mtx);
		return;
	}
	if (msg == NULL) {
		log_warn("bridge send completed without a message");
		if (client->cb != NULL) {
			client->cb(client, NULL, client->obj);
		}
		nni_mtx_lock(&queue->mtx);
		nng_mqtt_client_send_next_locked(client, queue);
		nni_mtx_unlock(&queue->mtx);
		return;
	}

	nni_mtx_lock(&queue->mtx);
	nng_mqtt_client_send_next_locked(client, queue);
	nni_mtx_unlock(&queue->mtx);
	if (client->cb != NULL) {
		client->cb(client, msg, client->obj);
	}
	return;
}

/**
 * ATTENTION: This API is still under development
 *            it might be changed in the future
 * Alloc an nng_mqtt_client object
 * set is_async as true if you wanna enable async APIs
 * Return NULL if failed
 * */
nng_mqtt_client *
nng_mqtt_client_alloc(nng_socket sock, nng_mqtt_send_cb cb, bool is_async)
{
	nng_mqtt_client *client;
	int              rv;

	if ((client = NNI_ALLOC_STRUCT(client)) == NULL) {
		return (NULL);
	}
	client->sock            = sock;
	client->async           = is_async;
	client->cb              = NULL;
	client->msgq            = NULL;
	client->obj             = NULL;

	if (cb != NULL) {
		client->cb = cb;
	}
	if (is_async) {
		nng_mqtt_client_queue *queue;

		// replace nng_mqtt_client_send_cb for lmq
		if ((rv = nng_aio_alloc(&client->send_aio,
		         nng_mqtt_client_send_cb, client)) != 0) {
			NNI_FREE_STRUCT(client);
			return (NULL);
		}
		if ((client->msgq = nng_alloc(
		         sizeof(nng_mqtt_client_queue))) == NULL) {
			nng_aio_free(client->send_aio);
			NNI_FREE_STRUCT(client);
			return (NULL);
		}
		queue = (nng_mqtt_client_queue *) client->msgq;
		nni_lmq_init(&queue->lmq, NNG_MAX_SEND_LMQ);
		nni_mtx_init(&queue->mtx);
		queue->in_flight = false;
	}
	return client;
}

/**
 * @brief an AIO cannot kill itself in its own callback!!
 *
 * @param client
 * @param is_async
 */
void nng_mqtt_client_free(nng_mqtt_client *client, bool is_async)
{
	if (client == NULL) {
		return;
	}
	if (is_async) {
		nng_mqtt_client_queue *queue =
		    (nng_mqtt_client_queue *) client->msgq;
		/*
		 * Wait for the active send callback before reclaiming any
		 * message left on the AIO; otherwise both paths can free it.
		 */
		nng_aio_stop(client->send_aio);
		nng_msg *msg = nng_aio_get_msg(client->send_aio);
		if (msg != NULL) {
			nng_aio_set_msg(client->send_aio, NULL);
			nng_msg_free(msg);
		}
		nng_aio_free(client->send_aio);
		nni_lmq_fini(&queue->lmq);
		nni_mtx_fini(&queue->mtx);
		nng_free(queue, sizeof(*queue));
	}
	NNI_FREE_STRUCT(client);
	return;
}

int
nng_mqtt_disconnect(nng_socket *sock, uint8_t reason_code, property *pl)
{
	// create a DISCONNECT message
	int      rv = 0;
	nng_msg *disconnmsg;
	nng_mqtt_msg_alloc(&disconnmsg, 0);
	nng_mqtt_msg_set_packet_type(disconnmsg, NNG_MQTT_DISCONNECT);
	if (0 != reason_code) {
		nng_mqtt_msg_set_disconnect_reason_code(
		    disconnmsg, reason_code);
	}

	if (NULL != pl) {
		nng_mqtt_msg_set_disconnect_property(disconnmsg, pl);
	}

	if ((rv = nng_sendmsg(*sock, disconnmsg, 0)) != 0) {
		nng_msg_free(disconnmsg);
	}

	nng_close(*sock);

	return (rv);
}
int
nng_mqtt_unsubscribe(nng_socket sock, nng_mqtt_topic *sbs, size_t count, property *pl)
{
	int rv = 0;
	nng_msg *unsubmsg;
	nng_aio *aio;

	if ((rv = nng_mqtt_msg_alloc(&unsubmsg, 0)) != 0) {
		return rv;
	}
	nng_mqtt_msg_set_packet_type(unsubmsg, NNG_MQTT_UNSUBSCRIBE);
	nng_mqtt_msg_set_unsubscribe_topics(unsubmsg, sbs, count);

	if (pl) {
		nng_mqtt_msg_set_unsubscribe_property(unsubmsg, pl);
	}

	if ((rv = nng_aio_alloc(&aio, NULL, NULL)) != 0) {
		nng_msg_free(unsubmsg);
		return rv;
	}

	nng_aio_set_timeout(aio, 5000);
	nng_aio_set_msg(aio, unsubmsg);

	nng_send_aio(sock, aio);
	nng_aio_wait(aio);

	rv = nng_aio_result(aio);
	nng_msg *msg = nng_aio_get_msg(aio);
	if (msg != NULL) {
		nng_aio_set_msg(aio, NULL);
		nng_msg_free(msg);
	}

	nng_aio_free(aio);
	return rv;
}

// send a blocking sub msg until suback returns
int
nng_mqtt_subscribe(nng_socket sock, nng_mqtt_topic_qos *sbs, uint32_t count, property *pl)
{
	int rv = 0;
	// create a SUBSCRIBE message
	nng_msg *submsg, *msg;
	nng_aio *aio;
	rv = nng_mqtt_msg_alloc(&submsg, 0);
	if (rv != 0) {
		return (NNG_EINVAL);
	}
	nng_mqtt_msg_set_packet_type(submsg, NNG_MQTT_SUBSCRIBE);
	nng_mqtt_msg_set_subscribe_topics(submsg, sbs, count);

	if (pl) {
		nng_mqtt_msg_set_subscribe_property(submsg, pl);
	}

	if ((rv = nng_aio_alloc(&aio, NULL, NULL)) != 0) {
		nng_msg_free(submsg);
		return rv;
	}
	nng_aio_set_timeout(aio, 5000);

	nng_aio_set_msg(aio, submsg);
	nng_send_aio(sock, aio);
	nng_aio_wait(aio);

	rv  = nng_aio_result(aio);
	msg = nng_aio_get_msg(aio);
	if (rv == 0 && msg != NULL) {
		uint8_t *code = nng_mqtt_msg_get_suback_return_codes(msg, &count);
		log_info("bridge: subscribe aio result %d", rv);
		for (uint32_t i=0; i<count; ++i) {
			log_info("bridge: suback code %d ", *(code + i));
		}
	}
	if (msg != NULL) {
		nng_aio_set_msg(aio, NULL);
		nng_msg_free(msg);
	}
	nng_aio_free(aio);
	if (rv != 0) {
		return (NNG_ECLOSED); // connection shall be closed this time
	}

	return rv;
}

static int
nng_mqtt_client_submit_async(
    nng_mqtt_client *client, nng_msg *msg, const char *full_msg)
{
	nng_mqtt_client_queue *queue;

	if (client == NULL || client->msgq == NULL) {
		nng_msg_free(msg);
		return (-1);
	}
	queue = (nng_mqtt_client_queue *) client->msgq;

	nni_mtx_lock(&queue->mtx);
	if (queue->in_flight) {
		if (nni_lmq_put(&queue->lmq, msg) != 0) {
			nni_mtx_unlock(&queue->mtx);
			nng_msg_free(msg);
			log_warn("%s", full_msg);
			return (-1);
		}
		nni_mtx_unlock(&queue->mtx);
		return (1);
	}
	queue->in_flight = true;
	nng_aio_set_msg(client->send_aio, msg);
	nng_send_aio(client->sock, client->send_aio);
	nni_mtx_unlock(&queue->mtx);
	return (0);
}

int
nng_mqtt_unsubscribe_async(nng_mqtt_client *client, nng_mqtt_topic *sbs, size_t count, property *pl)
{
	nng_msg *unsubmsg = NULL;

	if (nng_mqtt_msg_alloc(&unsubmsg, 0) != 0) {
		return (-1);
	}
	nng_mqtt_msg_set_packet_type(unsubmsg, NNG_MQTT_UNSUBSCRIBE);
	nng_mqtt_msg_set_unsubscribe_topics(unsubmsg, sbs, count);

	if (pl) {
		nng_mqtt_msg_set_unsubscribe_property(unsubmsg, pl);
	}
	return (nng_mqtt_client_submit_async(
	    client, unsubmsg, "unsubscribe failed!"));
}

int
nng_mqtt_subscribe_async(nng_mqtt_client *client, nng_mqtt_topic_qos *sbs, size_t count, property *pl)
{
	// create a SUBSCRIBE message
	nng_msg *submsg = NULL;

	if (nng_mqtt_msg_alloc(&submsg, 0) != 0) {
		return (-1);
	}
	nng_mqtt_msg_set_packet_type(submsg, NNG_MQTT_SUBSCRIBE);
	nng_mqtt_msg_set_subscribe_topics(submsg, sbs, count);

	if (pl) {
		nng_mqtt_msg_set_subscribe_property(submsg, pl);
	}
	return (nng_mqtt_client_submit_async(
	    client, submsg, "subscribe failed due to busy aio & full lmq!"));
}

#ifdef NNG_TEST_LIB
bool
nni_mqtt_client_test_queue_empty(nng_mqtt_client *client)
{
	nng_mqtt_client_queue *queue;
	bool                   empty = true;

	if (client != NULL && client->msgq != NULL) {
		queue = (nng_mqtt_client_queue *) client->msgq;
		nni_mtx_lock(&queue->mtx);
		empty = nni_lmq_empty(&queue->lmq);
		nni_mtx_unlock(&queue->mtx);
	}
	return (empty);
}
#endif

conn_param*
nng_get_conn_param_from_msg(nng_msg *msg)
{
	return nni_get_conn_param_from_msg(msg);
}

#if defined(NNG_SUPP_SQLITE)

void
nng_mqtt_sqlite_db_init(nng_mqtt_sqlite_option *opt, const char *db_name)
{
	nni_mqtt_sqlite_db_init(opt, db_name);
}

void
nng_mqtt_sqlite_db_fini(nng_mqtt_sqlite_option *opt)
{
	nni_mqtt_sqlite_db_fini(opt);
}

int
nng_mqtt_alloc_sqlite_opt(nng_mqtt_sqlite_option **opt)
{
	int                     rv     = 0;
	nng_mqtt_sqlite_option *option = NULL;
	if ((option = nni_zalloc(sizeof(nng_mqtt_sqlite_option))) == NULL) {
		return (NNG_ENOMEM);
	}

	*opt = option;
	return (rv);
}

int
nng_mqtt_free_sqlite_opt(nng_mqtt_sqlite_option *opt)
{
	if (opt) {
		nng_strfree(opt->bridge_name);
		nni_free(opt, sizeof(nng_mqtt_sqlite_option));
	}
	return 0;
}

void
nng_mqtt_set_sqlite_conf(nng_mqtt_sqlite_option *opt, void *config,
    const char *bridge_name, uint8_t pro_ver, void *conf_sqlite)
{
	opt->bridge          = config;
	opt->bridge_name     = bridge_name ? nng_strdup(bridge_name) : NULL;
	opt->proto_ver       = pro_ver;
	opt->sqlite_conf     = conf_sqlite;
}

int
nng_mqtt_qos_db_set_retain(
    void *db, const char *topic, nng_msg *msg, uint8_t proto_ver)
{
	return nni_mqtt_qos_db_set_retain(
	    (sqlite3 *) db, topic, msg, proto_ver);
}

nng_msg *
nng_mqtt_qos_db_get_retain(void *db, const char *topic)
{
	return nni_mqtt_qos_db_get_retain((sqlite3 *) db, topic);
}

int
nng_mqtt_qos_db_remove_retain(void *db, const char *topic)
{
	return nni_mqtt_qos_db_remove_retain((sqlite3 *) db, topic);
}

nng_msg **
nng_mqtt_qos_db_find_retain(void *db, const char *topic_pattern)
{
	return nni_mqtt_qos_db_find_retain((sqlite3 *) db, topic_pattern);
}

#endif
