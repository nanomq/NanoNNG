//
// Copyright 2022 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "nng/protocol/mqtt/mqtt.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "supplemental/mqtt/mqtt_msg.h"

#include "nng/mqtt/packet.h"
// #include <iconv.h>
#include <stdio.h>
#include <string.h>

#if defined(__APPLE__)

#include <libkern/OSByteOrder.h>
#define le64toh(x) OSSwapLittleToHostInt64(x)

#elif defined(__WINDOWS__)

#define le64toh(x) (x)

#elif defined(NNG_PLATFORM_QNX)

#include <gulliver.h>
#define le64toh(x) ENDIAN_LE64(x)

#else

#include <endian.h>

#endif // __APPLE__

struct pub_extra {
	uint8_t  qos;
	uint16_t packet_id;
	void *   msg;
};

static uint8_t  get_value_size(uint64_t value);
static uint64_t power(uint64_t x, uint32_t n);

pub_extra *
pub_extra_alloc(pub_extra *extra)
{
	return NNI_ALLOC_STRUCT(extra);
}

void
pub_extra_free(pub_extra *pub_extra)
{
	if (pub_extra) {
		NNI_FREE_STRUCT(pub_extra);
	}
}

uint8_t
pub_extra_get_qos(pub_extra *pub_extra)
{
	return pub_extra->qos;
}

void
pub_extra_set_qos(pub_extra *pub_extra, uint8_t qos)
{
	pub_extra->qos = qos;
}

uint16_t
pub_extra_get_packet_id(pub_extra *pub_extra)
{
	return pub_extra->packet_id;
}

void
pub_extra_set_packet_id(pub_extra *pub_extra, uint16_t packet_id)
{
	pub_extra->packet_id = packet_id;
}

void *
pub_extra_get_msg(pub_extra *pub_extra)
{
	return pub_extra->msg;
}

void
pub_extra_set_msg(pub_extra *pub_extra, void *msg)
{
	pub_extra->msg = msg;
}

static uint64_t
power(uint64_t x, uint32_t n)
{
	uint64_t val = 1;

	for (uint32_t i = 0; i <= n; ++i) {
		val = x * val;
	}

	return val / x;
}

/**
 * get size from value
 *
 * @param value
 * @return
 */
static uint8_t
get_value_size(uint64_t value)
{
	uint8_t  i = 0;
	uint8_t  len = 1;
	uint64_t pow;
	for ( i = 1; i < 4; ++i) {
		pow = power(0x080, i);
		if (value >= pow) {
			++len;
		} else {
			break;
		}
	}
	if (i == 5 && value > pow) {
		log_error("i %d value %ld pow %ld", i, value, pow);
		log_error("Malformaed variable value detected!");
	}
	return len;
}

/**
 * put a value to variable byte array
 * @param dest
 * @param value
 * @return data length
 */
uint8_t
put_var_integer(uint8_t *dest, uint32_t value)
{
	uint8_t  len        = 0;
	uint32_t init_val   = 0x7F;
	uint8_t  value_size = get_value_size(value);

	for (uint32_t i = 0; i < value_size; ++i) {

		if (i > 0) {
			init_val = (init_val * 0x80) | 0xFF;
		}
		dest[i] = value / (uint32_t) power(0x80, i);
		if (value > init_val) {
			dest[i] |= 0x80;
		}
		len++;
	}
	return len;
}

/**
 * Get variable integer value
 *
 * @param buf Byte array
 * @param pos how many bits rlen occupied (accumulated value)
 * @return Integer value
 */
uint32_t
get_var_integer(const uint8_t *buf, uint8_t *pos)
{
	uint8_t  temp;
	uint32_t result = 0;

	uint32_t p = *pos;
	int      i = 0;

	do {
		temp   = *(buf + p);
		result = result + (uint32_t)(temp & 0x7f) * (power(0x80, i));
		p++;
	} while ((temp & 0x80) > 0 && i++ < 4);
	*pos = p;
	return result;
}

/**
 * Get utf-8 string
 *
 * @param dest output string
 * @param src input bytes
 * @param pos offset value
 * @param max length limit, pass -1 if you dont know
 * @return string length -1: not utf-8, 0: empty string, >0 : normal utf-8
 * string
 */
int32_t
get_utf8_str(char **dest, const uint8_t *src, uint32_t *pos, size_t max)
{
	uint16_t str_len;

	if (max < 2 || *pos > max - 2) {
		return -1;
	}

	NNI_GET16(src + *pos, str_len);

	if (str_len > max - *pos - 2) {
		return -1;
	}

	if (str_len > 0) {
		if (utf8_check((const char *) (src + *pos + 2), str_len) !=
		    ERR_SUCCESS) {
			return -1;
		}
	}

	if (dest != NULL) {
		*dest = (char *) (src + *pos + 2);
	}

	*pos += 2 + str_len;

	return (int32_t) str_len;
}

size_t
str_append(char **dest, const char *str)
{
	char *old_str = *dest == NULL ? "" : (*dest);
	char *new_str =
	    calloc(strlen(old_str) + (str ? strlen(str) : 0) + 1, sizeof(char));
	if (new_str == NULL) {
		return *dest ? strlen(*dest) : 0;
	}
	strcat(new_str, old_str);
	if (str) {
		strcat(new_str, str);
	}

	if (*dest) {
		free(*dest);
	}
	*dest = new_str;
	return strlen(new_str);
}

// Both binary and UTF-8 fields start with a two-byte length. Only an
// explicit zero length denotes an empty field. Errors return length -1.
static inline uint8_t *
copy_mqtt_string(const uint8_t *src, uint32_t *pos, int *str_len, int limit,
    bool validate_utf8)
{
	uint16_t len;
	uint8_t *dest;

	*str_len = -1;
	if (src == NULL || pos == NULL || limit < 2 ||
	    *pos > UINT32_MAX - (uint32_t) limit) {
		return NULL;
	}
	NNI_GET16(src + *pos, len);
	*pos += 2;
	if (len == 0) {
		*str_len = 0;
		return NULL;
	}
	if (len > limit - 2 ||
	    (validate_utf8 && utf8_check((const char *) src + *pos, len) !=
	            ERR_SUCCESS)) {
		return NULL;
	}
	if ((dest = nng_alloc(len + 1)) == NULL) {
		return NULL;
	}
	memcpy(dest, src + *pos, len);
	dest[len] = '\0';
	*pos += len;
	*str_len = len;
	return dest;
}

uint8_t *
copyn_utf8_str(const uint8_t *src, uint32_t *pos, int *str_len, int limit)
{
	return copy_mqtt_string(src, pos, str_len, limit, true);
}

uint8_t *
copyn_str(const uint8_t *src, uint32_t *pos, int *str_len, int limit)
{
	return copy_mqtt_string(src, pos, str_len, limit, false);
}

int
utf8_check(const char *str, size_t len)
{
	int i;
	int j;
	int codelen;
	int codepoint;

	const unsigned char *ustr = (const unsigned char *) str;

	if (!str)
		return ERR_INVAL;
	if (len > 65535)
		return ERR_INVAL;

	for (i = 0; i < (int) len; i++) {
		if (ustr[i] == 0) {
			return ERR_MALFORMED_UTF8;
		} else if (ustr[i] <= 0x7f) {
			codelen   = 1;
			codepoint = ustr[i];
		} else if ((ustr[i] & 0xE0) == 0xC0) {
			/* 110xxxxx - 2 byte sequence */
			if (ustr[i] == 0xC0 || ustr[i] == 0xC1) {
				/* Invalid bytes */
				return ERR_MALFORMED_UTF8;
			}
			codelen   = 2;
			codepoint = (ustr[i] & 0x1F);
		} else if ((ustr[i] & 0xF0) == 0xE0) {
			/* 1110xxxx - 3 byte sequence */
			codelen   = 3;
			codepoint = (ustr[i] & 0x0F);
		} else if ((ustr[i] & 0xF8) == 0xF0) {
			/* 11110xxx - 4 byte sequence */
			if (ustr[i] > 0xF4) {
				/* Invalid, this would produce values >
				 * 0x10FFFF. */
				return ERR_MALFORMED_UTF8;
			}
			codelen   = 4;
			codepoint = (ustr[i] & 0x07);
		} else {
			/* Unexpected continuation byte. */
			return ERR_MALFORMED_UTF8;
		}

		/* Reconstruct full code point */
		if (i >= (int) len - codelen + 1) {
			/* Not enough data */
			return ERR_MALFORMED_UTF8;
		}
		// check total len of packet in case overflow when there is
		// only one byte
		for (j = 0; j < codelen - 1 && len > 1; j++) {
			if ((ustr[++i] & 0xC0) != 0x80) {
				/* Not a continuation byte */
				return ERR_MALFORMED_UTF8;
			}
			codepoint = (codepoint << 6) | (ustr[i] & 0x3F);
		}

		/* Check for UTF-16 high/low surrogates */
		if (codepoint >= 0xD800 && codepoint <= 0xDFFF) {
			return ERR_MALFORMED_UTF8;
		}

		/* Check for overlong or out of range encodings */
		/* Checking codelen == 2 isn't necessary here, because it is
		 *already covered above in the C0 and C1 checks. if(codelen ==
		 *2 && codepoint < 0x0080){ return ERR_MALFORMED_UTF8; }else
		 */
		if (codelen == 3 && codepoint < 0x0800) {
			return ERR_MALFORMED_UTF8;
		} else if (codelen == 4 &&
		    (codepoint < 0x10000 || codepoint > 0x10FFFF)) {
			return ERR_MALFORMED_UTF8;
		}

		/* Check for non-characters */
		if (codepoint >= 0xFDD0 && codepoint <= 0xFDEF) {
			return ERR_MALFORMED_UTF8;
		}
		if ((codepoint & 0xFFFF) == 0xFFFE ||
		    (codepoint & 0xFFFF) == 0xFFFF) {
			return ERR_MALFORMED_UTF8;
		}
		/* Check for control characters */
		if (codepoint <= 0x001F ||
		    (codepoint >= 0x007F && codepoint <= 0x009F)) {
			return ERR_MALFORMED_UTF8;
		}
	}
	return ERR_SUCCESS;
}

uint16_t
get_variable_binary(uint8_t **dest, const uint8_t *src)
{
	uint16_t len = 0;
	NNI_GET16(src, len);
	*dest = (uint8_t *) (src + 2);
	return len;
}

/**
 * @brief copy packet (original msg suppose have full MQTT bytes in payload) to
 * dst msg (new empty one)
 *
 * @param packet
 * @param dst assume it as an empty message
 * @return int
 */
int
ws_msg_adaptor(uint8_t *packet, nng_msg *dst)
{
	nni_msg *m;
	int      rv;
	uint32_t len;
	size_t   pos = 1;

	m   = (nni_msg *) dst;
	len = get_var_integer(packet, (uint8_t *)&pos);
	nni_msg_set_cmd_type(m, *packet & 0xf0);
	rv = nni_msg_header_append(m, packet, pos);

	if (len > 0) {
		nni_msg_append(m, packet + pos, len);
	}

	return rv;
}

void
conn_param_set_property(conn_param *cparam, property *prop)
{
	property_data *prop_data =
	    property_get_value(prop, SESSION_EXPIRY_INTERVAL);
	if (prop_data) {
		cparam->session_expiry_interval = prop_data->p_value.u32;
	}
	prop_data = property_get_value(prop, RECEIVE_MAXIMUM);
	if (prop_data) {
		cparam->rx_max = prop_data->p_value.u16;
	}
	prop_data = property_get_value(prop, MAXIMUM_PACKET_SIZE);
	if (prop_data) {
		cparam->max_packet_size = prop_data->p_value.u32;
	}
	prop_data = property_get_value(prop, TOPIC_ALIAS_MAXIMUM);
	if (prop_data) {
		cparam->topic_alias_max = prop_data->p_value.u16;
	}
	prop_data = property_get_value(prop, REQUEST_RESPONSE_INFORMATION);
	if (prop_data) {
		cparam->req_resp_info = prop_data->p_value.u8;
	}
	prop_data = property_get_value(prop, REQUEST_PROBLEM_INFORMATION);
	if (prop_data) {
		cparam->req_problem_info = prop_data->p_value.u8;
	}

	prop_data = property_get_value(prop, AUTHENTICATION_METHOD);
	if (prop_data) {
		cparam->auth_method = &prop_data->p_value.str;
	}

	prop_data = property_get_value(prop, AUTHENTICATION_DATA);
	if (prop_data) {
		cparam->auth_data = &prop_data->p_value.binary;
	}

	prop_data = property_get_value(prop, USER_PROPERTY);
	if (prop_data) {
		cparam->user_property = &prop_data->p_value.strpair;
	}
}

void
conn_param_set_will_property(conn_param *cparam, property *prop)
{
	property_data *prop_data;
	prop_data = property_get_value(prop, WILL_DELAY_INTERVAL);
	if (prop_data) {
		// The Will deadline is only known once the connection closes.
		cparam->will_delay_seconds = prop_data->p_value.u32;
	}
	prop_data = property_get_value(prop, PAYLOAD_FORMAT_INDICATOR);
	if (prop_data) {
		cparam->payload_format_indicator = prop_data->p_value.u8;
	}
	prop_data = property_get_value(prop, MESSAGE_EXPIRY_INTERVAL);
	if (prop_data) {
		cparam->msg_expiry_interval = prop_data->p_value.u32;
	}
	prop_data = property_get_value(prop, CONTENT_TYPE);
	if (prop_data) {
		cparam->content_type = &prop_data->p_value.str;
	}
	prop_data = property_get_value(prop, RESPONSE_TOPIC);
	if (prop_data) {
		cparam->resp_topic = &prop_data->p_value.str;
	}
	prop_data = property_get_value(prop, CORRELATION_DATA);
	if (prop_data) {
		cparam->corr_data = &prop_data->p_value.binary;
	}
	prop_data = property_get_value(prop, USER_PROPERTY);
	if (prop_data) {
		cparam->payload_user_property = &prop_data->p_value.strpair;
	}
}

/**
 * @brief handle and decode CONNECT packet
 * only use in nego_cb !!!
 *
 */
int32_t
conn_handler(uint8_t *packet, conn_param *cparam, size_t max)
{
	uint32_t len, tmp, pos;
	int      len_of_str;
	int32_t  rv = 0;

	if (max < 2 || packet[0] != CMD_CONNECT) {
		return PROTOCOL_ERROR;
	}
	cparam->mount_point = NULL;
	struct pos_buf header = {
		.curpos = packet + 1,
		.endpos = packet + (max < 5 ? max : 5),
	};
	if (read_variable_integer(&header, &len) != MQTT_SUCCESS) {
		return PROTOCOL_ERROR;
	}
	pos = (uint32_t) (header.curpos - packet);
	if (len > max - pos) {
		return PROTOCOL_ERROR;
	}
	// A trailing credential must fit in this CONNECT, even if more
	// data follows in the caller's buffer.
	max = pos + len;
	// protocol name
	cparam->pro_name.body =
	    (char *) copyn_utf8_str(packet, &pos, &len_of_str, max - pos);
	if (cparam->pro_name.body == NULL || max - pos < 4) {
		return PROTOCOL_ERROR;
	}
	cparam->pro_name.len = len_of_str;
	log_trace("pro_name: %s", cparam->pro_name.body);
	// Only the high bit is reserved for bridge connections (e.g. 0x84).
	uint8_t ver = packet[pos++] & 0x7f;
	if (len_of_str == 4 &&
	    memcmp(cparam->pro_name.body, MQTT_PROTOCOL_NAME, 4) == 0) {
		if (ver != MQTT_PROTOCOL_VERSION_v311 &&
		    ver != MQTT_PROTOCOL_VERSION_v5) {
			return UNSUPPORTED_PROTOCOL_VERSION;
		}
	} else if (len_of_str == 6 &&
	    memcmp(cparam->pro_name.body, MQTT_PROTOCOL_NAME_v31, 6) == 0) {
		if (ver != MQTT_PROTOCOL_VERSION_v31) {
			return UNSUPPORTED_PROTOCOL_VERSION;
		}
	} else {
		return PROTOCOL_ERROR;
	}
	cparam->pro_ver = ver;
	log_trace("pro_ver: %d", cparam->pro_ver);
	// connect flag
	cparam->con_flag    = packet[pos];
	cparam->clean_start = (cparam->con_flag & 0x02) >> 1;
	cparam->will_flag   = (cparam->con_flag & 0x04) >> 2;
	cparam->will_qos    = (cparam->con_flag & 0x18) >> 3;
	cparam->will_retain = (cparam->con_flag & 0x20) >> 5;
	if (((cparam->con_flag & 0x01) != 0) ||
	    (cparam->will_flag == 0 && cparam->will_retain != 0)) {
		log_info("Malformed CONNECT: conn flag conflicts with will msg");
		return PROTOCOL_ERROR;
	}

	log_trace("conn flag:%x", cparam->con_flag);
	if (cparam->will_flag && cparam->will_qos > 2) {
		log_info("Malformed CONNECT: Invalid cparam %d %d %s ver %d",
				 cparam->will_flag, cparam->will_qos, cparam->pro_name.body, cparam->pro_ver);
		return PROTOCOL_ERROR;
	}
	pos++;
	// keepalive
	NNI_GET16(packet + pos, tmp);
	cparam->keepalive_mqtt = tmp;
	pos += 2;

	// properties
	if (cparam->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
		// The property decoder checks the variable length and its span.
		if (max - pos < 3) { // Property length and Client ID length
			return PROTOCOL_ERROR;
		}
		cparam->properties = decode_buf_properties(
		    packet, max, &pos, &cparam->prop_len, true);
		if (cparam->prop_len == (uint32_t)-1) {
			log_warn("Malformed CONNECT: invalid properties payload");
			return PROTOCOL_ERROR;
		}
		if (cparam->properties) {
			conn_param_set_property(cparam, cparam->properties);
			if ((rv = check_properties(cparam->properties, NULL)) != NNG_MQTT_SUCCESS) {
				log_warn("Malformed CONNECT: property check failed");
				return rv;
			}
		}
	}
	log_trace("pos after property: [%d]", pos);

	// here starts payload: client_id
	cparam->clientid.body =
	    (char *) copyn_utf8_str(packet, &pos, &len_of_str, max - pos);
	cparam->clientid.len = len_of_str;
	log_trace("id is %s", cparam->clientid.body);

	if (len_of_str == 0) {
		if (cparam->pro_ver != MQTT_PROTOCOL_VERSION_v5 &&
		    !cparam->clean_start) {
			return CLIENT_IDENTIFIER_NOT_VALID;
		}
		char clientid_r[20] = {0};
		snprintf(clientid_r, 20, "nanomq-%08x", nni_random());
		clientid_r[19]        = '\0';
		if ((cparam->clientid.body = nng_strdup(clientid_r)) == NULL) {
			return SERVER_UNAVAILABLE;
		}
		cparam->clientid.len  = strlen(clientid_r);
		cparam->assignedid    = true;
	} else if (len_of_str < 0) {
		log_info("Malformed CONNECT: incomplete utf8 in clientid");
		return (PROTOCOL_ERROR);
	} else if (cparam->pro_ver == MQTT_PROTOCOL_VERSION_v31 &&
	    len_of_str > 23) {
		log_info("CLIENT_IDENTIFIER_NOT_VALID: clientid invalid!");
		return (CLIENT_IDENTIFIER_NOT_VALID);
	}
	log_trace("clientid: [%s] [%d]", cparam->clientid.body, len_of_str);
	log_trace("pos after clientid: [%d]", pos);

	if (cparam->pro_ver == MQTT_PROTOCOL_VERSION_v5 && cparam->assignedid) {
		property *assigned_cid =
		    property_set_value_str(ASSIGNED_CLIENT_IDENTIFIER,
		        cparam->clientid.body, cparam->clientid.len, false);
		if (cparam->properties == NULL) {
			cparam->properties = property_alloc();
		}
		property_append(cparam->properties, assigned_cid);
	}
	// will topic
	if (rv == 0 && cparam->will_flag != 0) {
		if (cparam->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
			cparam->will_properties = decode_buf_properties(
			    packet, max, &pos, &cparam->will_prop_len, true);
			if (cparam->will_prop_len == (uint32_t)-1) {
				log_warn("Malformed CONNECT: invalid will properties payload");
				return PROTOCOL_ERROR;
			}
			if (cparam->will_properties) {
				conn_param_set_will_property(
				    cparam, cparam->will_properties);
				if ((rv = check_will_properties(
						cparam->will_properties)) != NNG_MQTT_SUCCESS) {
					log_info("Malformed CONNECT: check will property failed");
					return rv;
				}
				// will_delay_interval is valid on reception
				// but not when publishing the will message
				property_remove(cparam->will_properties,
				    WILL_DELAY_INTERVAL);
			} else {
				log_warn("property decode failed!");
			}
			log_trace("pos after will property: [%d]", pos);
		}
		cparam->will_topic.body =
		    (char *) copyn_utf8_str(packet, &pos, &len_of_str, max-pos);
		cparam->will_topic.len = len_of_str;
		rv                     = len_of_str <= 0 ? 1 : 0;

		if (cparam->will_topic.body == NULL || rv != 0) {
			log_warn("NULL will topic detected!");
			return PROTOCOL_ERROR;
		}
		log_trace("will_topic: %s %d", cparam->will_topic.body, rv);
		log_trace("pos after will topic body: [%d]", pos);
		// will msg
		if (rv == 0 && cparam->payload_format_indicator == 0) {
			cparam->will_msg.body = (char *) copyn_str(
			    packet, &pos, &len_of_str, max - pos);
		} else if (rv == 0 &&
		    cparam->payload_format_indicator == 0x01) {
			cparam->will_msg.body = (char *) copyn_utf8_str(
			    packet, &pos, &len_of_str, max - pos);
		}
		rv = len_of_str <= 0 ? PAYLOAD_FORMAT_INVALID : 0;
		if (cparam->will_msg.body == NULL || rv != 0) {
			return PROTOCOL_ERROR;
		}
		cparam->will_msg.len = len_of_str;
		log_trace("will_msg: %s %d", cparam->will_msg.body, rv);
		log_trace("pos after will msg: [%d]", pos);
	} else if (cparam->will_flag == 0 && cparam->will_qos != 0) {
		log_warn("will qos must be set to 0 if will flag is 0!");
		return PROTOCOL_ERROR;
	}

	// MQTT 3.1 lets Remaining Length override a credential flag at
	// the end of CONNECT. A partial length prefix is still invalid.
	bool legacy = cparam->pro_ver == MQTT_PROTOCOL_VERSION_v31;
	if ((cparam->con_flag & 0x80) && !(legacy && pos == max)) {
		cparam->username.body =
		    (char *) copyn_utf8_str(packet, &pos, &len_of_str, max - pos);
		if (len_of_str < 0) {
			return PAYLOAD_FORMAT_INVALID;
		}
		cparam->username.len = len_of_str;
	}
	if ((cparam->con_flag & 0x40) && !(legacy && pos == max)) {
		if (cparam->username.body == NULL &&
		    cparam->pro_ver != MQTT_PROTOCOL_VERSION_v5) {
			return PROTOCOL_ERROR;
		}
		cparam->password.body =
		    copyn_utf8_str(packet, &pos, &len_of_str, max - pos);
		if (len_of_str < 0) {
			return PAYLOAD_FORMAT_INVALID;
		}
		cparam->password.len = len_of_str;
	}
	log_trace("pos: [%d] len: [%d]", pos, len);
	if (pos != max) {
		log_error("Protocol error in connect handler");
		rv = PROTOCOL_ERROR;
	}
	return rv;
}

/**
 * @brief handle and encode CONNACK packet
 */
void
nmq_connack_encode(nng_msg *msg, conf *conf, conn_param *cparam, uint8_t reason)
{
	uint8_t ack_flag = 0x00;
	nni_msg_append(msg, &ack_flag, 1);
	nni_msg_append(msg, &reason, 1);

	if (cparam->pro_ver == MQTT_PROTOCOL_VERSION_v5 && cparam->properties != NULL) {
		property *prop = mqtt_property_get(cparam->properties,
						TOPIC_ALIAS_MAXIMUM);
		if (prop != NULL) {
			// reuse client property to advertise max topic alias
			prop->data.p_value.u16 = conf->max_topic_alias;
		} else {
			property *prop_alias = property_set_value_u16(TOPIC_ALIAS_MAXIMUM,
				conf->max_topic_alias);
			property_append(cparam->properties, prop_alias);
		}
		if (cparam->max_packet_size == 0) {
			// set default max packet size for client
			cparam->max_packet_size = conf->client_max_packet_size;
		}
		// Receive Maximum and Maximum Packet Size from CONNECT limit
		// what we send to the client. In CONNACK they limit what the
		// client sends to us, so never echo the client's values.
		prop = mqtt_property_get(cparam->properties, RECEIVE_MAXIMUM);
		if (prop != NULL) {
			prop->data.p_value.u16 = NANO_MAX_QOS_PACKET;
		} else {
			property_append(cparam->properties,
			    property_set_value_u16(
			        RECEIVE_MAXIMUM, NANO_MAX_QOS_PACKET));
		}

		if (conf->max_packet_size == 0) {
			property_remove(
			    cparam->properties, MAXIMUM_PACKET_SIZE);
		} else {
			// 256 MiB is one byte above the limit accepted by Paho.
			uint32_t max_size =
			    conf->max_packet_size > NANO_MAX_PACKET_SIZE
			    ? NANO_MAX_PACKET_SIZE : (uint32_t) conf->max_packet_size;
			prop = mqtt_property_get(
			    cparam->properties, MAXIMUM_PACKET_SIZE);
			if (prop != NULL) {
				prop->data.p_value.u32 = max_size;
			} else {
				property_append(cparam->properties,
				    property_set_value_u32(
				        MAXIMUM_PACKET_SIZE, max_size));
			}
		}
		encode_properties(msg, cparam->properties, CMD_CONNACK);
	}

	size_t         msg_len    = nng_msg_len(msg);
	uint8_t        var_len[4] = { 0 };
	struct pos_buf buf = { .curpos = &var_len[0], .endpos = &var_len[3] };

	int     bytes = write_variable_length_value(msg_len, &buf);
	uint8_t cmd   = CMD_CONNACK;
	nng_msg_header_append(msg, &cmd, 1);
	nng_msg_header_append(msg, var_len, bytes);
}

/**
 * @brief set session present byte alone
 * session true - session restored set to 1
 * session false - new start set to 0
 */
void
nmq_connack_session(nng_msg *msg, bool session)
{
	uint8_t *body = nni_msg_body(msg);
	if (session) {
		*body = 0x01;
	} else {
		*body = 0x00;
	}
}

int
conn_param_alloc(conn_param **cparamp)
{
	return nni_mqtt_conn_param_alloc(cparamp);
}

// Only the ordered PUBLISH receive path uses this map. A resumed session
// gets a new conn_param, so it never observes the previous wire's aliases.
int
conn_param_set_topic_alias(conn_param *cp, uint16_t alias, const char *topic)
{
	if (cp == NULL || alias == 0 || topic == NULL || topic[0] == 0) {
		return NNG_EINVAL;
	}
	if (cp->topic_aliases == NULL) {
		if ((cp->topic_aliases = NNI_ALLOC_STRUCT(cp->topic_aliases)) == NULL) {
			return NNG_ENOMEM;
		}
		nni_id_map_init(cp->topic_aliases, 1, UINT16_MAX, false);
	}
	char *old = nni_id_get(cp->topic_aliases, alias);
	char *copy = nni_strdup(topic);
	if (copy == NULL || nni_id_set(cp->topic_aliases, alias, copy) != 0) {
		nni_strfree(copy);
		return NNG_ENOMEM;
	}
	nni_strfree(old);
	return 0;
}

char *
conn_param_get_topic_alias(conn_param *cp, uint16_t alias)
{
	if (cp == NULL || cp->topic_aliases == NULL) {
		return NULL;
	}
	const char *topic = nni_id_get(cp->topic_aliases, alias);
	return topic == NULL ? NULL : nni_strdup(topic);
}

void
conn_param_free(conn_param *cparam)
{
	if (cparam == NULL) {
		return;
	}
	if (nni_atomic_dec_nv(&cparam->refcnt) != 0) {
		return;
	}
	log_trace("destroy conn param %p", cparam);
	if (cparam->topic_aliases != NULL) {
		uint32_t cursor = 0;
		void    *topic;
		while (nni_id_visit(cparam->topic_aliases, NULL, &topic, &cursor)) {
			nni_strfree(topic);
		}
		nni_id_map_fini(cparam->topic_aliases);
		NNI_FREE_STRUCT(cparam->topic_aliases);
	}
	nng_free(cparam->pro_name.body, cparam->pro_name.len);
	nng_free(cparam->clientid.body, cparam->clientid.len);
	nng_free(cparam->will_topic.body, cparam->will_topic.len);
	nng_free(cparam->will_msg.body, cparam->will_msg.len);
	nng_free(cparam->username.body, cparam->username.len);
	nng_free(cparam->password.body, cparam->password.len);

	if (cparam->tls_peer_cn) {
		nng_strfree(cparam->tls_peer_cn);
		cparam->tls_peer_cn = NULL;
	}
	if (cparam->tls_subject) {
		nng_strfree(cparam->tls_subject);
		cparam->tls_subject = NULL;
	}
	if (cparam->mount_point) {
		nng_strfree(cparam->mount_point);
		cparam->mount_point = NULL;
	}

	property_free(cparam->properties);
	property_free(cparam->will_properties);


	nng_free(cparam, sizeof(struct conn_param));
	cparam = NULL;
}

int
conn_param_ref(conn_param *cparam)
{
	if (cparam == NULL) {
		return -1;
	}
	return nni_atomic_get(&cparam->refcnt);
}

void
conn_param_clone(conn_param *cparam)
{
	if (cparam == NULL) {
		return;
	}
	nni_atomic_inc(&cparam->refcnt);
	log_trace("%p is cloned!! %d", cparam, nni_atomic_get(&cparam->refcnt));
}

void
conn_param_apply_mount_point(conn_param *cparam, const char *mount_point)
{
	size_t mp_len, new_len;
	char  *body;

	if (cparam == NULL || mount_point == NULL || mount_point[0] == '\0') {
		return;
	}
	cparam->mount_point = nng_strdup(mount_point);

	if (!cparam->will_flag || cparam->will_topic.body == NULL ||
	    cparam->will_topic.body[0] == '$') {
		return;
	}
	mp_len  = strlen(mount_point);
	new_len = mp_len + 1 + cparam->will_topic.len;
	if ((body = nng_alloc(new_len + 1)) == NULL) {
		return;
	}
	memcpy(body, mount_point, mp_len);
	body[mp_len] = '/';
	memcpy(body + mp_len + 1, cparam->will_topic.body,
	    cparam->will_topic.len);
	body[new_len] = '\0';
	nng_free(cparam->will_topic.body, cparam->will_topic.len);
	cparam->will_topic.body = body;
	cparam->will_topic.len  = (uint32_t) new_len;
}

/* Fowler/Noll/Vo (FNV) hash function, variant 1a */
uint32_t
fnv1a_hashn(char *str, size_t n)
{
    uint32_t hash = 0x811c9dc5;
    while (n--) {
        hash ^= (uint8_t) *str++;
        hash *= 0x01000193;
    }
    return hash;
}

uint8_t
crc_hashn(char *str, size_t n)
{
	uint8_t crc = 0xff;
	size_t  i, j;
	for (i = 0; i < n; i++) {
		crc ^= str[i];
		for (j = 0; j < 8; j++) {
			if ((crc & 0x80) != 0)
				crc = (uint8_t)((crc << 1) ^ 0x31);
			else
				crc <<= 1;
		}
	}
	return crc;
}

/* Refer. https://homes.cs.washington.edu/~suciu/XMLTK/xmill/www/XMILL/html/crc32_8c-source.html */
/* This crc table is created with polynomial (0xedb88320L) */
const uint32_t crc32_table[256] = {
  0x00000000L, 0x77073096L, 0xee0e612cL, 0x990951baL, 0x076dc419L,
  0x706af48fL, 0xe963a535L, 0x9e6495a3L, 0x0edb8832L, 0x79dcb8a4L,
  0xe0d5e91eL, 0x97d2d988L, 0x09b64c2bL, 0x7eb17cbdL, 0xe7b82d07L,
  0x90bf1d91L, 0x1db71064L, 0x6ab020f2L, 0xf3b97148L, 0x84be41deL,
  0x1adad47dL, 0x6ddde4ebL, 0xf4d4b551L, 0x83d385c7L, 0x136c9856L,
  0x646ba8c0L, 0xfd62f97aL, 0x8a65c9ecL, 0x14015c4fL, 0x63066cd9L,
  0xfa0f3d63L, 0x8d080df5L, 0x3b6e20c8L, 0x4c69105eL, 0xd56041e4L,
  0xa2677172L, 0x3c03e4d1L, 0x4b04d447L, 0xd20d85fdL, 0xa50ab56bL,
  0x35b5a8faL, 0x42b2986cL, 0xdbbbc9d6L, 0xacbcf940L, 0x32d86ce3L,
  0x45df5c75L, 0xdcd60dcfL, 0xabd13d59L, 0x26d930acL, 0x51de003aL,
  0xc8d75180L, 0xbfd06116L, 0x21b4f4b5L, 0x56b3c423L, 0xcfba9599L,
  0xb8bda50fL, 0x2802b89eL, 0x5f058808L, 0xc60cd9b2L, 0xb10be924L,
  0x2f6f7c87L, 0x58684c11L, 0xc1611dabL, 0xb6662d3dL, 0x76dc4190L,
  0x01db7106L, 0x98d220bcL, 0xefd5102aL, 0x71b18589L, 0x06b6b51fL,
  0x9fbfe4a5L, 0xe8b8d433L, 0x7807c9a2L, 0x0f00f934L, 0x9609a88eL,
  0xe10e9818L, 0x7f6a0dbbL, 0x086d3d2dL, 0x91646c97L, 0xe6635c01L,
  0x6b6b51f4L, 0x1c6c6162L, 0x856530d8L, 0xf262004eL, 0x6c0695edL,
  0x1b01a57bL, 0x8208f4c1L, 0xf50fc457L, 0x65b0d9c6L, 0x12b7e950L,
  0x8bbeb8eaL, 0xfcb9887cL, 0x62dd1ddfL, 0x15da2d49L, 0x8cd37cf3L,
  0xfbd44c65L, 0x4db26158L, 0x3ab551ceL, 0xa3bc0074L, 0xd4bb30e2L,
  0x4adfa541L, 0x3dd895d7L, 0xa4d1c46dL, 0xd3d6f4fbL, 0x4369e96aL,
  0x346ed9fcL, 0xad678846L, 0xda60b8d0L, 0x44042d73L, 0x33031de5L,
  0xaa0a4c5fL, 0xdd0d7cc9L, 0x5005713cL, 0x270241aaL, 0xbe0b1010L,
  0xc90c2086L, 0x5768b525L, 0x206f85b3L, 0xb966d409L, 0xce61e49fL,
  0x5edef90eL, 0x29d9c998L, 0xb0d09822L, 0xc7d7a8b4L, 0x59b33d17L,
  0x2eb40d81L, 0xb7bd5c3bL, 0xc0ba6cadL, 0xedb88320L, 0x9abfb3b6L,
  0x03b6e20cL, 0x74b1d29aL, 0xead54739L, 0x9dd277afL, 0x04db2615L,
  0x73dc1683L, 0xe3630b12L, 0x94643b84L, 0x0d6d6a3eL, 0x7a6a5aa8L,
  0xe40ecf0bL, 0x9309ff9dL, 0x0a00ae27L, 0x7d079eb1L, 0xf00f9344L,
  0x8708a3d2L, 0x1e01f268L, 0x6906c2feL, 0xf762575dL, 0x806567cbL,
  0x196c3671L, 0x6e6b06e7L, 0xfed41b76L, 0x89d32be0L, 0x10da7a5aL,
  0x67dd4accL, 0xf9b9df6fL, 0x8ebeeff9L, 0x17b7be43L, 0x60b08ed5L,
  0xd6d6a3e8L, 0xa1d1937eL, 0x38d8c2c4L, 0x4fdff252L, 0xd1bb67f1L,
  0xa6bc5767L, 0x3fb506ddL, 0x48b2364bL, 0xd80d2bdaL, 0xaf0a1b4cL,
  0x36034af6L, 0x41047a60L, 0xdf60efc3L, 0xa867df55L, 0x316e8eefL,
  0x4669be79L, 0xcb61b38cL, 0xbc66831aL, 0x256fd2a0L, 0x5268e236L,
  0xcc0c7795L, 0xbb0b4703L, 0x220216b9L, 0x5505262fL, 0xc5ba3bbeL,
  0xb2bd0b28L, 0x2bb45a92L, 0x5cb36a04L, 0xc2d7ffa7L, 0xb5d0cf31L,
  0x2cd99e8bL, 0x5bdeae1dL, 0x9b64c2b0L, 0xec63f226L, 0x756aa39cL,
  0x026d930aL, 0x9c0906a9L, 0xeb0e363fL, 0x72076785L, 0x05005713L,
  0x95bf4a82L, 0xe2b87a14L, 0x7bb12baeL, 0x0cb61b38L, 0x92d28e9bL,
  0xe5d5be0dL, 0x7cdcefb7L, 0x0bdbdf21L, 0x86d3d2d4L, 0xf1d4e242L,
  0x68ddb3f8L, 0x1fda836eL, 0x81be16cdL, 0xf6b9265bL, 0x6fb077e1L,
  0x18b74777L, 0x88085ae6L, 0xff0f6a70L, 0x66063bcaL, 0x11010b5cL,
  0x8f659effL, 0xf862ae69L, 0x616bffd3L, 0x166ccf45L, 0xa00ae278L,
  0xd70dd2eeL, 0x4e048354L, 0x3903b3c2L, 0xa7672661L, 0xd06016f7L,
  0x4969474dL, 0x3e6e77dbL, 0xaed16a4aL, 0xd9d65adcL, 0x40df0b66L,
  0x37d83bf0L, 0xa9bcae53L, 0xdebb9ec5L, 0x47b2cf7fL, 0x30b5ffe9L,
  0xbdbdf21cL, 0xcabac28aL, 0x53b39330L, 0x24b4a3a6L, 0xbad03605L,
  0xcdd70693L, 0x54de5729L, 0x23d967bfL, 0xb3667a2eL, 0xc4614ab8L,
  0x5d681b02L, 0x2a6f2b94L, 0xb40bbe37L, 0xc30c8ea1L, 0x5a05df1bL,
  0x2d02ef8dL
};

uint32_t
crc32_hashn(char *str, size_t n)
{
	uint32_t crc = 0xffffffff;
	while (n >= 8) {
		crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		n -= 8;
	}
	if (n)
		do {
			crc = crc32_table[((int)crc ^ (*str++)) & 0xff] ^ (crc >> 8);
		} while (--n);
	return crc ^ 0xffffffff;
}

/* CRC32C from https://github.com/confluentinc/librdkafka/blob/master/src/crc32c.c */
#define POLYCRC32C 0x82f63b78
static uint32_t crc32c_table[8][256];
static int      crc32c_init = 0;

/* Construct table for software CRC-32C calculation. */
static void crc32c_init_sw(void)
{
    uint32_t n, crc, k;

    for (n = 0; n < 256; n++) {
        crc = n;
        crc = crc & 1 ? (crc >> 1) ^ POLYCRC32C : crc >> 1;
        crc = crc & 1 ? (crc >> 1) ^ POLYCRC32C : crc >> 1;
        crc = crc & 1 ? (crc >> 1) ^ POLYCRC32C : crc >> 1;
        crc = crc & 1 ? (crc >> 1) ^ POLYCRC32C : crc >> 1;
        crc = crc & 1 ? (crc >> 1) ^ POLYCRC32C : crc >> 1;
        crc = crc & 1 ? (crc >> 1) ^ POLYCRC32C : crc >> 1;
        crc = crc & 1 ? (crc >> 1) ^ POLYCRC32C : crc >> 1;
        crc = crc & 1 ? (crc >> 1) ^ POLYCRC32C : crc >> 1;
        crc32c_table[0][n] = crc;
    }
    for (n = 0; n < 256; n++) {
        crc = crc32c_table[0][n];
        for (k = 1; k < 8; k++) {
            crc = crc32c_table[0][crc & 0xff] ^ (crc >> 8);
            crc32c_table[k][n] = crc;
        }
    }
}

/* Table-driven software version as a fall-back.  This is about 15 times slower
   than using the hardware instructions.  This assumes little-endian integers,
   as is the case on Intel processors that the assembler code here is for. */
static uint32_t crc32c_sw(uint32_t crci, const void *buf, size_t len)
{
    const unsigned char *next = buf;
    uint64_t crc;

    crc = crci ^ 0xffffffff;
    while (len && ((uintptr_t)next & 7) != 0) {
        crc = crc32c_table[0][(crc ^ *next++) & 0xff] ^ (crc >> 8);
        len--;
    }
    while (len >= 8) {
        /* Alignment-safe */
        uint64_t ncopy;
        memcpy(&ncopy, next, sizeof(ncopy));
        crc ^= le64toh(ncopy);
        crc = crc32c_table[7][crc & 0xff] ^
              crc32c_table[6][(crc >> 8) & 0xff] ^
              crc32c_table[5][(crc >> 16) & 0xff] ^
              crc32c_table[4][(crc >> 24) & 0xff] ^
              crc32c_table[3][(crc >> 32) & 0xff] ^
              crc32c_table[2][(crc >> 40) & 0xff] ^
              crc32c_table[1][(crc >> 48) & 0xff] ^
              crc32c_table[0][crc >> 56];
        next += 8;
        len -= 8;
    }
    while (len) {
        crc = crc32c_table[0][(crc ^ *next++) & 0xff] ^ (crc >> 8);
        len--;
    }
    return (uint32_t)crc ^ 0xffffffff;
}

uint32_t
crc32c_hashn(char *str, size_t n)
{
	if (crc32c_init == 0) {
		crc32c_init_sw();
		crc32c_init = 1;
	}

	return crc32c_sw(0, (void *)str, n);
}

inline void
nano_msg_set_dup(nng_msg *msg)
{
	uint8_t *header;

	header  = nni_msg_header(msg);
	*header = *header | 0x08;
}
/**
 * @brief compose a MQTT V5 DISCONNECT msg from server side
 *        ref & rstr is not effective yet
 * 
 * @param code reason code
 * @param rstr reason string
 * @param ref  server reference
 * @param prop user property
 * @return the DISCONNECT message, or NULL on allocation failure
 */
nng_msg *
nano_dismsg_composer(reason_code code, char *rstr, uint8_t *ref, property *prop)
{
	const uint8_t header[] = { CMD_DISCONNECT, 2 };
	nni_msg      *msg;
	uint8_t      *body;

	NNI_ARG_UNUSED(rstr);
	NNI_ARG_UNUSED(ref);
	NNI_ARG_UNUSED(prop);

	if (nni_msg_alloc(&msg, 2) != 0) {
		return NULL;
	}

	body = nni_msg_body(msg);
	switch (code) {
	case PROTOCOL_ERROR:
	case MALFORMED_PACKET:
	case NOT_AUTHORIZED:
		body[0] = (uint8_t) code;
		break;
	case BANNED:
		body[0] = NOT_AUTHORIZED;
		break;
	default:
		body[0] = UNSPECIFIED_ERROR;
		break;
	}
	body[1] = 0; // Property Length
	nni_msg_header_append(msg, header, sizeof(header));
	nni_msg_set_cmd_type(msg, CMD_DISCONNECT);
	return msg;
}

nng_msg *
nano_encode_publish_msg(uint8_t proto_ver, uint8_t qos, bool retain, bool dup,
    const uint8_t *payload, uint32_t payload_len, property *prop,
    const char *topic, const char *topic_suffix)
{
	nng_msg *msg = NULL;

	int rv = 0;

	if ((rv = nni_mqtt_msg_alloc(&msg, 0)) != 0) {
		log_error("nni_mqtt_msg_alloc failed, rv = %d", rv);
		return NULL;
	}

	nni_mqtt_msg_set_packet_type(msg, NNG_MQTT_PUBLISH);
	nni_mqtt_msg_set_publish_dup(msg, dup);
	nni_mqtt_msg_set_publish_retain(msg, retain);
	nni_mqtt_msg_set_publish_proto_version(msg, proto_ver);
	nni_mqtt_msg_set_publish_qos(msg, qos);

	if (qos > 0) {
		uint16_t packet_id = nni_random() % 0xFFFF;
		nni_mqtt_msg_set_publish_packet_id(
		    msg, packet_id == 0 ? 1 : packet_id);
	}

	if (topic_suffix != NULL) {
		uint32_t new_topic_len =
		    strlen(topic) + strlen(topic_suffix) + 2;
		char *topic_str = nni_zalloc(new_topic_len);
		if (topic_str == NULL) {
			log_error(
			    "nni_zalloc failed when building topic string");
			nng_msg_free(msg);
			return NULL;
		}
		snprintf(
		    topic_str, new_topic_len, "%s/%s", topic, topic_suffix);
		nni_mqtt_msg_set_publish_topic(msg, topic_str);

		nng_strfree(topic_str);
	} else {
		nni_mqtt_msg_set_publish_topic(msg, topic);
	}

	rv = nni_mqtt_msg_set_publish_payload(
	    msg, (uint8_t *) payload, payload_len);
	if (rv != 0) {
		log_error(
		    "nni_mqtt_msg_set_publish_payload failed, rv = %d", rv);
		// Topic buf was already allocated by mqtt_buf_create but
		// is_copied is not set until encode, so free it explicitly
		// to avoid leaking it in nni_msg_free.
		nng_mqtt_msg_free_publish_buf(msg);
		nni_msg_free(msg);
		return NULL;
	}

	if (proto_ver == MQTT_PROTOCOL_VERSION_v5) {
		if (prop != NULL) {
			property *prop_dup = NULL;
			rv                 = property_dup(&prop_dup, prop);
			if (rv != 0 || prop_dup == NULL) {
				log_error("property_dup failed, rv = %d, "
				          "prop_dup = %p",
				    rv, prop_dup);
				// See note above: free allocated publish bufs
				// before is_copied is set by encode.
				nng_mqtt_msg_free_publish_buf(msg);
				nni_msg_free(msg);
				return NULL;
			}
			nng_mqtt_msg_set_publish_property(msg, prop_dup);
		}
		rv = nni_mqttv5_msg_encode(msg);
		nni_msg_set_cmd_type(msg, CMD_PUBLISH_V5);
	} else {
		rv = nni_mqtt_msg_encode(msg);
		nni_msg_set_cmd_type(msg, CMD_PUBLISH);
	}

	if (rv != 0) {
		log_error("nni_mqtt_msg_encode failed, rv = %d", rv);
		nni_msg_free(msg);
		return NULL;
	}

	return msg;
}

uint8_t
verify_connect(conn_param *cparam, conf *conf)
{
	int   i, n;
	char *username = (char *) cparam->username.body;
	char *password = (char *) cparam->password.body;

	if (conf->allow_anonymous == true) {
		log_debug("allow anonymous connect");
		return 0;
	}

	if (cparam->username.len == 0 || cparam->password.len == 0) {
		log_warn("Client Username/Password is NULL!");
		if (cparam->pro_ver == 5) {
			return BAD_USER_NAME_OR_PASSWORD;
		} else {
			return 0x04;
		}
	}

	if ((!conf->auths.enable) || conf->auths.count == 0) {
		log_debug("authentication is not enabled");
		return 0;
	}
	nng_mtx_lock(conf->auths.mtx);
	n = conf->auths.count;
	for (i = 0; i < n; i++) {
		if (strcmp(username, conf->auths.usernames[i]) == 0 &&
		    strcmp(password, conf->auths.passwords[i]) == 0) {
			log_debug("Found matched Username/Password!");
			nng_mtx_unlock(conf->auths.mtx);
			return 0;
		}
	}
	nng_mtx_unlock(conf->auths.mtx);
	if (cparam->pro_ver == 5) {
		return BAD_USER_NAME_OR_PASSWORD;
	} else {
		return 0x05;
	}
}

nng_msg *
nano_msg_notify(conn_param *cparam, uint8_t code, uint8_t retain, bool online)
{
	nni_msg *   msg = NULL;
	mqtt_string string, topic;
	char        buff[512];
	const char *username = "";
	const char *clientid = "";
	const char *proto_name = "";
	const char *ip_addr = cparam->ip_addr_v4;

	if (cparam->username.body != NULL) {
		username = (const char *) cparam->username.body;
	}
	if (cparam->clientid.body != NULL) {
		clientid = (const char *) cparam->clientid.body;
	}
	if (cparam->pro_name.body != NULL) {
		proto_name = (const char *) cparam->pro_name.body;
	}
	if (online) {
		snprintf(buff, 256, CONNECT_MSG, username, nni_timestamp(),
		    proto_name, cparam->keepalive_mqtt, code, cparam->pro_ver,
		    clientid, cparam->clean_start, ip_addr);
		log_warn("%s online!", clientid);
	} else {
		snprintf(buff, 256, DISCONNECT_MSG, username, nni_timestamp(),
		    code, clientid, ip_addr);
		log_warn("%s offline!", clientid);
	}

    string.body = buff;
	string.len  = strlen(string.body);
	topic.body  = CLIENT_STATUS_TOPIC;
	topic.len   = strlen(CLIENT_STATUS_TOPIC);

	msg = nano_encode_publish_msg(cparam->pro_ver, 0, retain, false,
	    (uint8_t *) string.body, string.len, NULL, topic.body,
	    clientid);
	if (msg != NULL) {
		nni_mqtt_proto_data *mqtt = nni_msg_get_proto_data(msg);
		mqtt->var_header.publish.notify_code = code;
	}
	return msg;
}

uint8_t
nano_msg_notify_code(nng_msg *msg)
{
	nni_mqtt_proto_data *mqtt = nni_msg_get_proto_data(msg);
	return mqtt != NULL ? mqtt->var_header.publish.notify_code : 0;
}

/**
 * @brief
 *
 * @param msg SUB/UNSUB packet
 * @param root root node of nano_pipe_db linked table
 * @param cparam connection param
 * @return nano_pipe_db* pointer of newly added pipe_db
 */
nano_pipe_db *
nano_msg_get_subtopic(nni_msg *msg, nano_pipe_db *root, conn_param *cparam)
{
	char * topic;
	nano_pipe_db *db = NULL, *tmp = NULL, *iter = NULL;
	uint8_t       len_of_topic = 0, len_of_varint = 0, *payload_ptr;
	uint32_t      len;
	size_t        bpos = 0, remain = 0;
	bool          repeat = false;

	if (nni_msg_get_type(msg) != CMD_SUBSCRIBE)
		return NULL;
	if (nni_msg_len(msg) < 2)
		return NULL;

	if (root != NULL) {
		db = root;
		while (db->next != NULL) {
			db = db->next;
		}
	}

	if (cparam->pro_ver == MQTT_PROTOCOL_VERSION_v5) {
		if (nni_msg_len(msg) < 3)
			return NULL;
		len = get_var_integer(
		    (uint8_t *) nni_msg_body(msg) + 2, &len_of_varint);
		payload_ptr =
		    (uint8_t *) nni_msg_body(msg) + 2 + len + len_of_varint;
	} else {
		payload_ptr = (uint8_t *) nni_msg_body(msg) + 2;
	}
	nni_msg_set_payload_ptr(msg, payload_ptr);
	remain = nni_msg_len(msg) - 2;

	while (bpos < remain) {
		NNI_GET16(payload_ptr + bpos, len_of_topic);

		if (len_of_topic != 0) {

			log_trace("The current process topic is %s",
			    payload_ptr + bpos + 2);
			iter = root;
			while (iter) {
				if (strlen(iter->topic) == len_of_topic &&
				    !strncmp((char *) (payload_ptr + bpos + 2),
				        iter->topic, len_of_topic)) {
					repeat = true;
					bpos += (2 + len_of_topic);

					// Safety check before peeking at QoS byte
					if (bpos >= remain) {
						return NULL;
					}

					if (iter->qos !=
					    *(payload_ptr + bpos)) {
						iter->qos =
						    *(payload_ptr + bpos);
					}
					bpos += 1;
				}
				iter = iter->next;
			}

			if (repeat) {
				repeat = false;
				continue;
			}

			if (NULL != db) {
				tmp = db;
				db  = db->next;
			}
			db       = nng_alloc(sizeof(nano_pipe_db));
			topic    = nng_alloc(len_of_topic + 1);
			db->prev = tmp;
			if (bpos == 0 && root == NULL) {
				root = db;
			} else {
				tmp->next = db;
			}
			db->root = root;
			if (topic == NULL || db == NULL) {
				nng_free(db, sizeof(nano_pipe_db));
				nng_free(topic, len_of_topic + 1);
				NNI_ASSERT("ERROR: nng_alloc");
				return NULL;
			} else {
				bpos += 2;
			}
			strncpy(
			    topic, (char *) payload_ptr + bpos, len_of_topic);
			topic[len_of_topic] = 0x00;
			db->topic           = topic;
			bpos += len_of_topic;
		} else {
			NNI_ASSERT("ERROR : topic length error.");
			return NULL;
		}

		// Ensure at least 1 byte is left for QoS
		if (bpos >= remain) {
			log_error("Invalid subscribe packet: missing QoS byte");
			return NULL;
		}

		db->qos  = *(payload_ptr + bpos);
		db->next = NULL;
		log_trace("sub topic: %s qos : %x\n", db->topic, db->qos);
		bpos += 1;
	}

	return root;
}

void
nano_msg_free_pipedb(nano_pipe_db *db)
{
	uint8_t       len;
	nano_pipe_db *db_next;

	if (NULL == db) {
		return;
	}
	db = db->root;

	while (db) {
		len = strlen(db->topic);
		nng_free(db->topic, len);
		db_next = db->next;
		nng_free(db, sizeof(nano_pipe_db));
		db = db_next;
	}
	return;
}

void
nano_msg_ubsub_free(nano_pipe_db *db)
{
	nano_pipe_db *ptr, *tmp;
	uint8_t       len;

	if (NULL == db) {
		return;
	}
	if (db == db->root) {
		ptr = db;
		tmp = db->next;
		while (ptr) {
			ptr->root = tmp;
			ptr       = ptr->next;
		}
	} else {
		tmp            = db->prev;
		tmp->next      = db->next;
		db->next->prev = tmp;
	}

	len = strlen(db->topic);
	nng_free(db->topic, len);
	nng_free(db, sizeof(nano_pipe_db));
	return;
}

// Check the span before adding its offset and length or deriving a pointer.
static bool
nmq_span_valid(size_t length, size_t offset, size_t count)
{
	return offset <= length && count <= length - offset;
}

// The packet parser already checked the filter span. Printable ASCII
// without wildcards is valid without a second pass.
static inline int
mqtt_check_filter(const uint8_t *s, size_t len)
{
	uint8_t special = 0;
	for (size_t i = 0; i < len; i++) {
		special |= (uint8_t) (s[i] - 0x20) > 0x5e;
		special |= s[i] == '+' || s[i] == '#';
	}
	if (!special) {
		return ERR_SUCCESS;
	}
	if (utf8_check((const char *) s, len) != ERR_SUCCESS) {
		return ERR_MALFORMED_UTF8;
	}
	for (size_t i = 0; i < len; i++) {
		if (s[i] != '+' && s[i] != '#') {
			continue;
		}
		// A wildcard occupies a whole level. Only + may precede /.
		if ((i > 0 && s[i - 1] != '/') ||
		    (i + 1 < len && (s[i] == '#' || s[i + 1] != '/'))) {
			return ERR_INVAL;
		}
	}
	return ERR_SUCCESS;
}

enum filter_action {
	FILTER_COLLECT,
	FILTER_SUBSCRIBE,
	FILTER_UNSUBSCRIBE,
};

// Check packet structure and options before changing subscriptions.
// Keep the first span so a single-filter request reads its length once.
static int
nmq_parse_filters(nng_msg *msg, uint8_t ver, enum filter_action action,
    mqtt_buf *first, uint32_t *subid)
{
	bool     subscribe    = action != FILTER_UNSUBSCRIBE;
	size_t   pos          = 2;
	size_t   body_len;
	uint32_t parsed_subid = 0;

	if (msg == NULL) {
		return -1;
	}
	body_len = nni_msg_len(msg);
	if (body_len < pos) {
		return subscribe ? -1 : -3;
	}
	uint8_t *body = nni_msg_body(msg);
	uint16_t pid;
	NNI_GET16(body, pid);
	if (pid == 0) {
		return -2;
	}
	// MQTT 3.1 permits DUP on retries. Later versions reserve all four
	// flags. Body-only callers have no fixed header to validate.
	uint8_t mask = ver == MQTT_PROTOCOL_VERSION_v31 ? 0x07 : 0x0f;
	if (nni_msg_header_len(msg) != 0 &&
	    (*(uint8_t *) nni_msg_header(msg) & mask) != 0x02) {
		return -1;
	}

	if (ver == MQTT_PROTOCOL_VERSION_v5) {
		uint32_t prop_len;
		// A variable byte integer occupies at most four bytes.
		struct pos_buf buf = {
			.curpos = body + pos,
			.endpos = body + pos +
			    (body_len - pos < 4 ? body_len - pos : 4),
		};

		if (read_variable_integer(&buf, &prop_len) != MQTT_SUCCESS) {
			return -1;
		}
		pos = (size_t) (buf.curpos - body);
		if (!nmq_span_valid(body_len, pos, prop_len)) {
			return -1;
		}
		buf.endpos = buf.curpos + prop_len;
		while (buf.curpos < buf.endpos) {
			switch (*buf.curpos++) {
			case USER_PROPERTY:
				for (int j = 0; j < 2; j++) {
					mqtt_buf str;
					if (read_str_data(&buf, &str) != MQTT_SUCCESS) {
						return -3;
					}
				}
				break;
			case SUBSCRIPTION_IDENTIFIER:
				// A nonzero value means we already read the one allowed ID.
				if (!subscribe || parsed_subid != 0) {
					return -2;
				}
				if (read_variable_integer(&buf, &parsed_subid) !=
				    MQTT_SUCCESS) {
					return -3;
				}
				if (parsed_subid == 0) {
					return -1;
				}
				break;
			default:
				log_error("Invalid property id");
				return -2;
			}
		}
		pos = (size_t) (buf.curpos - body);
	}

	// Both SUBSCRIBE and UNSUBSCRIBE require at least one filter.
	if (pos >= body_len) {
		return -1;
	}
	size_t opt_size = subscribe ? 1 : 0;
	int    count = 0;
	while (pos < body_len) {
		uint16_t len;
		if (body_len - pos < 2 + opt_size) {
			return -3;
		}
		NNI_GET16(body + pos, len);
		pos += 2;
		if (len == 0) {
			return -1;
		}
		if (len + opt_size > body_len - pos) {
			return -3;
		}
		// Only the subscription cache can reuse already validated text
		// on an exact match. It checks new text before inserting it.
		const uint8_t *topic = body + pos;
		if (action != FILTER_SUBSCRIBE &&
		    mqtt_check_filter(topic, len) != ERR_SUCCESS) {
			return -1;
		}
		if (len >= 7 && memcmp(topic, "$share/", 7) == 0) {
			const uint8_t *group = topic + 7;
			const uint8_t *slash = memchr(group, '/', len - 7);
			if (slash == NULL || slash == group || slash + 1 == topic + len ||
			    memchr(group, '+', slash - group) != NULL ||
			    (subscribe && (body[pos + len] & 0x04))) {
				return -1;
			}
		}
		if (subscribe) {
			uint8_t opt = body[pos + len];
			if (ver == MQTT_PROTOCOL_VERSION_v5) {
				if ((opt & 0xc0) || (opt & 3) == 3 ||
				    (opt & 0x30) == 0x30) {
					return -1;
				}
			} else if (opt > 2) {
				return -1;
			}
		}
		if (count++ == 0) {
			first->buf = body + pos;
			first->length = len;
		}
		pos += len + opt_size;
	}
	if (subid != NULL) {
		*subid = parsed_subid;
	}
	return count;
}

int
nni_mqtt_receive_filters(nni_pipe *pipe, nni_msg *msg, bool subscribe)
{
	conn_param *cp = pipe->conn_param;
	if (!cp->broker_subscriptions) {
		// Standalone NNG users have no broker subscription callback.
		return subscribe
		    ? nmq_subinfo_decode(msg, pipe->subinfol, cp->pro_ver)
		    : nmq_unsubinfo_decode(msg, pipe->subinfol, cp->pro_ver);
	}
	// The broker can still reject this request or lose ownership of the
	// session. Check every filter now, without mutating delivery options.
	mqtt_buf first;
	return nmq_parse_filters(msg, cp->pro_ver,
	    subscribe ? FILTER_COLLECT : FILTER_UNSUBSCRIBE, &first, NULL);
}

// Call only for subsequent filters counted by nmq_parse_filters.
static void
nmq_next_filter(mqtt_buf *filter, bool subscribe)
{
	uint8_t *next = filter->buf + filter->length + (subscribe ? 1 : 0);
	NNI_GET16(next, filter->length);
	filter->buf = next + 2;
}

// Publish the owned topic queue only after every allocation succeeds.
int
nmq_subtopic_decode(nng_msg *msg, uint8_t ver, topic_queue **ptq)
{
	mqtt_buf     filter;
	topic_queue *tq = NULL;
	topic_queue *curtq = NULL;
	int          num;

	if (ptq == NULL) {
		return -1;
	}
	num = nmq_parse_filters(msg, ver, FILTER_COLLECT, &filter, NULL);
	if (num < 0) {
		return num;
	}

	for (int i = 0; i < num; i++) {
		if (i != 0) {
			nmq_next_filter(&filter, true);
		}

		topic_queue *node = topic_queue_init(
		    (char *) filter.buf, filter.length);
		if (node == NULL) {
			topic_queue_release(tq);
			return -2;
		}
		if (tq == NULL) {
			tq = node;
		} else {
			curtq->next = node;
		}
		curtq = node;
	}
	*ptq = tq;

	return num;
}

static subinfo *
nmq_subinfo_find(nni_list *list, const mqtt_buf *filter)
{
	// Filters are nonempty. Check the last byte first to skip comparing
	// long common prefixes when only the device suffix differs.
	const size_t last = filter->length - 1;
	subinfo     *sn;
	NNI_LIST_FOREACH(list, sn) {
		if (sn->topic_len == filter->length &&
		    (uint8_t) sn->topic[last] == filter->buf[last] &&
		    memcmp(sn->topic, filter->buf, last) == 0) {
			return sn;
		}
	}
	return NULL;
}

static void
nmq_subinfo_free(nni_list *list, subinfo *sn)
{
	nni_list_remove(list, sn);
	nni_free(sn, sizeof(*sn) + sn->topic_len + 1);
}

static subinfo *
nmq_subinfo_new(const mqtt_buf *filter)
{
	subinfo *sn = nni_alloc(sizeof(*sn) + filter->length + 1);
	if (sn == NULL) {
		return NULL;
	}
	sn->pending_opt = 0;
	sn->topic_len = filter->length;
	memcpy(sn->topic, filter->buf, filter->length);
	sn->topic[filter->length] = '\0';
	NNI_LIST_NODE_INIT(&sn->node);
	return sn;
}

void
nni_mqtt_subinfo_clear(nni_list *list)
{
	subinfo *sn;
	while ((sn = nni_list_first(list)) != NULL) {
		nmq_subinfo_free(list, sn);
	}
}

static void
nmq_subinfo_set(subinfo *sn, uint32_t subid, uint8_t opt)
{
	sn->subid           = subid;
	sn->qos             = opt & 0x03;
	sn->no_local        = (opt & 0x04) >> 2;
	sn->rap             = (opt & 0x08) >> 3;
	sn->retain_handling = (opt & 0x30) >> 4;
}

int
nmq_subscription_apply(nmq_subscription_batch *batch, char *key,
    const topic_node *filter, uint8_t cmd, uint32_t subid, bool *existed)
{
	struct dbtree *db = batch->db;
	uint32_t id = batch->id;
	conn_param *cp = batch->cp;
	bool subscribe = cmd == CMD_SUBSCRIBE;
	if (filter == NULL || key == NULL || db == NULL ||
	    (subscribe && existed == NULL) || (!subscribe && cmd != CMD_UNSUBSCRIBE)) {
		return NNG_EINVAL;
	}
	if (cp == NULL || !cp->broker_subscriptions) {
		return subscribe
		    ? dbhash_subscribe(db, id, cp, key, filter->qos, existed)
		    : dbhash_unsubscribe(db, id, cp, key);
	}
	if (filter->topic.body == NULL || filter->topic.len <= 0 ||
	    filter->topic.len > UINT16_MAX) {
		return NNG_EINVAL;
	}

	nni_pipe *pipe = batch->pipe;
	if (pipe == NULL) {
		if (nni_pipe_find(&pipe, id) != 0) {
			return NNG_ECLOSED;
		}
		if (pipe->conn_param != cp || pipe->sub_lock == NULL) {
			nni_pipe_rele(pipe);
			return NNG_ECLOSED;
		}
		// A reference pins storage only. The table still checks retirement
		// for each filter, including a handoff between calls.
		batch->pipe = pipe;
	}

	// A filter may be mounted in the tree but must match the unmounted
	// topic on this transport. UNSUBSCRIBE supplies a counted span.
	mqtt_buf wire = {
		.buf = (uint8_t *) filter->topic.body,
		.length = (uint32_t) filter->topic.len,
	};
	int rv = NNG_ECLOSED;
	nni_mtx_lock(pipe->sub_lock);
	nni_list *list = pipe->subinfol;
	if (list == NULL) {
		goto done;
	}
	subinfo *sn = nmq_subinfo_find(list, &wire);
	if (!subscribe) {
		rv = dbhash_unsubscribe(db, id, cp, key);
		if (rv == 0 && sn != NULL) {
			nmq_subinfo_free(list, sn);
		}
		goto done;
	}

	// Reserve storage before changing either index. A session handoff
	// seals the old connection under the table lock before moving the list.
	bool fresh = sn == NULL;
	if (fresh && (sn = nmq_subinfo_new(&wire)) == NULL) {
		rv = NNG_ENOMEM;
		goto done;
	}
	rv = dbhash_subscribe(db, id, cp, key, filter->qos, existed);
	if (rv != 0) {
		if (fresh) {
			nni_free(sn, sizeof(*sn) + sn->topic_len + 1);
		}
		goto done;
	}
	if (!fresh) {
		nni_list_remove(list, sn);
	}
	nmq_subinfo_set(sn, subid, filter->qos | (filter->no_local << 2) |
	        (filter->rap << 3) | (filter->retain_handling << 4));
	nni_list_append(list, sn);
done:
	nni_mtx_unlock(pipe->sub_lock);
	return rv;
}

void
nmq_subscription_finish(nmq_subscription_batch *batch)
{
	if (batch->pipe != NULL) {
		nni_pipe_rele(batch->pipe);
		batch->pipe = NULL;
	}
}

int
nmq_apply_subscription(struct dbtree *db, uint32_t id, conn_param *cp,
    char *key, const topic_node *filter, uint8_t cmd, uint32_t subid,
    bool *existed)
{
	nmq_subscription_batch batch = { .db = db, .id = id, .cp = cp };
	int rv = nmq_subscription_apply(&batch, key, filter, cmd, subid, existed);
	nmq_subscription_finish(&batch);
	return rv;
}

// Changed nodes form a suffix in wire order. Remember each node's first
// move only, so repeating a filter needs no additional allocation.
static int
nmq_subinfo_batch(nni_list *list, mqtt_buf filter, int num, uint32_t subid)
{
	subinfo *changes = NULL;
	int      rv = num;

	for (int i = 0; i < num; i++) {
		if (i != 0) {
			nmq_next_filter(&filter, true);
		}
		subinfo *sn = nmq_subinfo_find(list, &filter);
		if (sn == NULL) {
			if (mqtt_check_filter(filter.buf, filter.length) !=
			    ERR_SUCCESS) {
				rv = -1;
				break;
			}
			if ((sn = nmq_subinfo_new(&filter)) == NULL) {
				rv = -2;
				break;
			}
			sn->restore_before = sn; // New node, remove on rollback.
		} else {
			if (sn->pending_opt == 0) {
				// Only untouched successors belong to the original prefix.
				subinfo *next = nni_list_next(list, sn);
				sn->restore_before = next && next->pending_opt == 0
				    ? next : NULL;
			}
			nni_list_remove(list, sn);
		}
		if (sn->pending_opt == 0) {
			sn->prev_change = changes;
			changes = sn;
		}
		// Bit 7 is reserved on the wire. Mark even a zero option as pending.
		sn->pending_opt = filter.buf[filter.length] | 0x80;
		nni_list_append(list, sn);
	}

	// In reverse order, an original successor is back in place before
	// we need it. Defer changing the options until every filter succeeds.
	while (changes != NULL) {
		subinfo *sn = changes;
		changes = sn->prev_change;
		if (rv >= 0) {
			nmq_subinfo_set(sn, subid, sn->pending_opt);
		} else if (sn->restore_before == sn) {
			nmq_subinfo_free(list, sn);
			continue;
		} else {
			nni_list_remove(list, sn);
			if (sn->restore_before == NULL) {
				nni_list_append(list, sn);
			} else {
				nni_list_insert_before(list, sn, sn->restore_before);
			}
		}
		sn->pending_opt = 0;
		sn->prev_change = NULL;
		sn->restore_before = NULL;
	}
	return rv;
}

int
nmq_subinfo_decode(nng_msg *msg, void *l, uint8_t ver)
{
	uint32_t subid;
	mqtt_buf filter;
	subinfo *sn;
	int      num;

	if (l == NULL) {
		return -1;
	}
	num = nmq_parse_filters(msg, ver, FILTER_SUBSCRIBE, &filter, &subid);
	if (num < 0) {
		return num;
	}

	if (num > 1 && !nni_list_empty(l)) {
		return nmq_subinfo_batch(l, filter, num, subid);
	}

	// A single filter or a first subscription needs no undo log.
	for (int i = 0; i < num; i++) {
		if (i != 0) {
			nmq_next_filter(&filter, true);
		}
		sn = (i == 0 && num > 1) ? NULL : nmq_subinfo_find(l, &filter);
		if (sn != NULL) {
			nni_list_remove(l, sn);
		} else {
			bool valid = mqtt_check_filter(
			    filter.buf, filter.length) == ERR_SUCCESS;
			if (!valid || (sn = nmq_subinfo_new(&filter)) == NULL) {
				// Any earlier filters were added to an empty list.
				if (i != 0) {
					nni_mqtt_subinfo_clear(l);
				}
				return valid ? -2 : -1;
			}
		}
		nmq_subinfo_set(sn, subid, filter.buf[filter.length]);
		nni_list_append(l, sn);
	}
	return num;
}

int
nmq_unsubinfo_decode(nng_msg *msg, void *l, uint8_t ver)
{
	mqtt_buf filter;
	int      num;

	if (l == NULL) {
		return -1;
	}
	num = nmq_parse_filters(msg, ver, FILTER_UNSUBSCRIBE, &filter, NULL);
	if (num < 0) {
		return num;
	}

	for (int i = 0; i < num; i++) {
		if (i != 0) {
			nmq_next_filter(&filter, false);
		}
		subinfo *sn = nmq_subinfo_find(l, &filter);
		if (sn != NULL) {
			nmq_subinfo_free(l, sn);
		}
	}
	return num;
}

// Compare one level at a time. Empty levels count, and a trailing /#
// can match even when the topic ends before its separator.
static bool
match_topic_levels(const char *filter, const char *topic, size_t n)
{
	if (strpbrk(filter, "+#") == NULL) {
		return false;
	}
	if (n == SIZE_MAX) {
		n = strlen(topic);
	}
	for (;;) {
		size_t      flen = strcspn(filter, "/");
		const char *sep  = memchr(topic, '/', n);
		size_t      len  = sep == NULL ? n : (size_t) (sep - topic);

		if (flen != len || memcmp(filter, topic, len) != 0) {
			if (flen == 1 && *filter == '#') {
				return true;
			}
			if (flen != 1 || *filter != '+') {
				return false;
			}
		}
		if (filter[flen] == '\0') {
			return sep == NULL;
		}
		filter += flen + 1;
		if (sep == NULL) {
			return filter[0] == '#' &&
			    (filter[1] == '\0' || filter[1] == '/');
		}
		topic = sep + 1;
		n -= len + 1;
	}
}

bool
topic_filter(const char *origin, const char *input)
{
	if (input == NULL || origin == NULL) {
		return false;
	}
	if (strcmp(origin, input) == 0) {
		return true;
	}
	return match_topic_levels(origin, input, SIZE_MAX);
}

bool
topic_filtern(const char *origin, const char *input, size_t n)
{
	if (input == NULL || origin == NULL) {
		return false;
	}
	n = nni_strnlen(input, n);
	if (strlen(origin) == n && memcmp(origin, input, n) == 0) {
		return true;
	}
	return match_topic_levels(origin, input, n);
}

/**
 * @brief skip the "$share/<group>/" prefix of a shared
 * 		  subscription filter, so that the remainder can be
 * 		  used for topic matching (topic_filter/topic_filtern)
 *
 * @param filter subscription topic filter
 * @return const char* pointer into *filter right after the shared
 *         prefix; the original filter if it is not a well-formed
 *         shared subscription filter
 */
const char *
shared_filter_skip(const char *filter)
{
	const char *pos;

	if (filter == NULL || filter[0] != '$')
		return filter;
	if (strncmp(filter, "$share/", strlen("$share/")) != 0)
		return filter;
	pos = strchr(filter + strlen("$share/"), '/');
	if (pos == NULL || *(pos + 1) == '\0')
		return filter;
	return pos + 1;
}

/**
 * packet: orginal buffer
 * len: max len to decode
 * remainning_length: result
 * used_bytes: bits used
*/
int
mqtt_get_remaining_length(uint8_t *packet, uint32_t len,
    uint32_t *remainning_length, uint8_t *used_bytes)
{
	int      multiplier = 1;
	int32_t  lword      = 0;
	uint8_t  lbytes     = 0;
	uint8_t *ptr        = packet + 1;
	uint8_t *start      = ptr;

	for (size_t i = 0; i < 4; i++) {
		if ((size_t) (ptr - start + 1) > len) {
			return MQTT_ERR_PAYLOAD_SIZE;
		}
		lbytes++;
		uint8_t byte = ptr[0];
		lword += (byte & 127) * multiplier;
		multiplier *= 128;
		ptr++;
		if ((byte & 128) == 0) {
			if (lbytes > 1 && byte == 0) {
				return MQTT_ERR_INVAL;
			} else {
				*remainning_length = lword;
				if (used_bytes) {
					*used_bytes = lbytes;
				}
				return MQTT_SUCCESS;
			}
		}
	}

	return MQTT_ERR_INVAL;
}


typedef struct {
	topics *        topic;
	const uint8_t * body;
	size_t          remote_len;
	size_t          topic_len;
	char *          dynamic_topic;
	size_t          dynamic_topic_len;
} nng_sub0_dest_topic_ctx;

typedef struct {
	const uint8_t *body;
	size_t         body_len;
	size_t         remote_len;
	const char *   delimiter;
	size_t         delimiter_len;
	size_t         topic_len;
	size_t         payload_off;
} nng_sub0_payload_ctx;

/**
 * @brief Extract payload offset and final topic_len from NNG message body.
 *
 * Exact-topic matching: the message topic must be identical to remote_topic,
 * i.e. the configured delimiter must immediately follow the remote_topic
 * prefix in the message body and be followed by a non-empty payload. A body
 * extending the topic beyond remote_topic (e.g. "topic_can1234:payload"
 * against remote_topic "topic_can"), a bare topic (no delimiter), or a body
 * too short to hold topic + delimiter + payload is rejected.
 *
 * @param ctx payload context with body, body_len, remote_len, delimiter info
 * @return true if payload extraction succeeded, false if validation failed
 *         (body too short, or delimiter not immediately after remote_topic).
 *         On success, ctx->payload_off and ctx->topic_len are updated.
 */
static bool
nng_sub0_extract_payload(nng_sub0_payload_ctx *ctx)
{
	ctx->topic_len   = ctx->remote_len;
	ctx->payload_off = ctx->remote_len;

	if (ctx->body_len <= ctx->remote_len + ctx->delimiter_len ||
	    memcmp(ctx->body + ctx->remote_len, ctx->delimiter,
	        ctx->delimiter_len) != 0) {
		return false;
	}
	ctx->payload_off = ctx->remote_len + ctx->delimiter_len;

	return true;
}

/**
 * @brief Resolve destination MQTT topic for NNG->MQTT conversion.
 *
 * Topic resolution priority:
 * 1. If local_topic is configured in rule, use it directly (no allocation).
 * 2. If remote_topic does not carry a trailing delimiter (remote_topic_len ==
 *    remote_len), reuse remote_topic as-is (optimization: avoids heap
 *    allocation).
 * 3. Otherwise, allocate a new string from message body[0..topic_len]
 *    and store in ctx->dynamic_topic.
 *
 * With exact-topic matching, topic_len always equals remote_len; the dynamic
 * allocation path only remains for rules whose remote_topic ends with the
 * delimiter itself (e.g. remote_topic "topic_can:").
 *
 * @param ctx dest_topic context with topic rule, body, topic_len
 * @return pointer to destination MQTT topic string:
 *         - ctx->topic->local_topic if set
 *         - ctx->topic->remote_topic if reusable (no trailing delimiter)
 *         - dynamically allocated string from body otherwise
 *         - NULL if memory allocation fails
 *         Caller must free dynamic_topic via ctx->dynamic_topic after use.
 */
static char *
nng_sub0_resolve_dest_topic(nng_sub0_dest_topic_ctx *ctx)
{
	if (ctx->topic->local_topic != NULL && ctx->topic->local_topic_len > 0) {
		return ctx->topic->local_topic;
	}

	if (ctx->topic->remote_topic_len == ctx->remote_len) {
		return ctx->topic->remote_topic;
	}

	ctx->dynamic_topic = nng_alloc(ctx->topic_len + 1);
	if (ctx->dynamic_topic == NULL) {
		return NULL;
	}

	memcpy(ctx->dynamic_topic, ctx->body, ctx->topic_len);
	ctx->dynamic_topic[ctx->topic_len] = '\0';
	ctx->dynamic_topic_len             = ctx->topic_len;

	return ctx->dynamic_topic;
}

/**
 * @brief convert NNG sub0 msg to standard MQTT V4 msg.
 *
 * @param origin original NNG sub msg
 * @param snode  NNG subscription node config, used for topic mapping
 * @return nng_msg, or NULL if the message does not exactly match any rule
 *         (in which case the message is discarded by the caller)
 */
nng_msg *
nng_sub0_msg_adapter(nng_msg *origin, conf_nng_sub_node *snode)
{
	nng_msg       *mqtt_msg          = NULL;
	char          *dynamic_topic     = NULL;
	size_t         dynamic_topic_len = 0;
	const uint8_t *body              = nng_msg_body(origin);
	size_t         body_len          = nng_msg_len(origin);

	if (body == NULL || body_len == 0) {
		log_error("Empty origin message");
		return NULL;
	}

	const uint8_t *payload_data   = body;
	size_t         payload_len    = body_len;
	const char    *matched_remote = NULL;
	char          *dest_topic     = NULL;
	uint8_t        qos            = 0;

	if (snode != NULL && snode->sub_list != NULL) {
		for (size_t i = 0; i < snode->inwards_count; i++) {
			topics *topic = snode->sub_list[i];
			if (topic == NULL || topic->remote_topic == NULL ||
			    topic->remote_topic_len == 0) {
				continue;
			}

			const char *delimiter     = "/";
			size_t      delimiter_len = 1;

			if (topic->nng_delimiter != NULL &&
			    topic->nng_delimiter_len > 0) {
				delimiter     = topic->nng_delimiter;
				delimiter_len = topic->nng_delimiter_len;
			}

			size_t remote_len = topic->remote_topic_len;
			if (remote_len >= delimiter_len &&
			    memcmp(topic->remote_topic + remote_len - delimiter_len,
			        delimiter, delimiter_len) == 0) {
				remote_len -= delimiter_len;
			}
			if (remote_len == 0) {
				continue;
			}
			if (body_len < remote_len || body[0] != topic->remote_topic[0] ||
			    memcmp(body, topic->remote_topic, remote_len) != 0) {
				continue;
			}

			nng_sub0_payload_ctx payload_ctx = {
				.body          = body,
				.body_len      = body_len,
				.remote_len    = remote_len,
				.delimiter     = delimiter,
				.delimiter_len = delimiter_len,
				.topic_len     = remote_len,
				.payload_off   = remote_len,
			};
			if (!nng_sub0_extract_payload(&payload_ctx)) {
				continue;
			}

			matched_remote = topic->remote_topic;
			nng_sub0_dest_topic_ctx dest_ctx = {
				.topic             = topic,
				.body              = body,
				.remote_len        = remote_len,
				.topic_len         = payload_ctx.topic_len,
				.dynamic_topic     = NULL,
				.dynamic_topic_len = 0,
			};
			dest_topic = nng_sub0_resolve_dest_topic(&dest_ctx);
			if (dest_topic == NULL) {
				log_error("Alloc topic buffer failed");
				return NULL;
			}
			dynamic_topic     = dest_ctx.dynamic_topic;
			dynamic_topic_len = dest_ctx.dynamic_topic_len;

			qos = topic->qos;
			payload_data = body + payload_ctx.payload_off;
			payload_len  = body_len - payload_ctx.payload_off;
			break;
		}
	}

	if (matched_remote == NULL) {
		log_warn("NNG sub0 msg does not exactly match any remote_topic, "
		         "discard it");
		return NULL;
	}

	if (dest_topic == NULL) {
		log_error("No destination topic configured for NNG sub0 msg");
		if (dynamic_topic != NULL) {
			nng_free(dynamic_topic, dynamic_topic_len + 1);
		}
		return NULL;
	}

	log_debug("nng sub0 msg matched remote_topic %s, mapped to %s",
	    matched_remote ? matched_remote : "NULL",
	    dest_topic ? dest_topic : "NULL");

	mqtt_msg = nano_encode_publish_msg(MQTT_PROTOCOL_VERSION_v311, qos,
	    false, false, payload_data, payload_len, NULL, dest_topic, NULL);

	if (mqtt_msg == NULL) {
		log_error("Build MQTT msg from NNG sub0 msg failed");
	}
	if (dynamic_topic != NULL) {
		nng_free(dynamic_topic, dynamic_topic_len + 1);
	}
	return mqtt_msg;
}

bool
is_msg_expired(nng_msg *msg)
{
	if (msg == NULL) {
		return false;
	}
	if (nng_msg_cmd_type(msg) == CMD_PUBLISH_V5) {
		property *prop = nng_mqtt_msg_get_publish_property(msg);
		nng_time       rtime = nni_msg_get_timestamp(msg);
		nng_time       ntime = nng_clock();
		property_data *data  = property_get_value(prop, MESSAGE_EXPIRY_INTERVAL);
		if (data && ntime > rtime + ((nng_time)data->p_value.u32 * 1000)) {
			return true;
		} else if (data) {
			// TODO replace exp interval with new value without
			// touching prop?
			//  data->p_value.u32 =
			//      data->p_value.u32 - (ntime - rtime) / 1000;
		}
	}
	return false;
}
