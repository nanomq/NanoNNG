// Copyright 2024 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.

#include <string.h>
#include "core/nng_impl.h"
#include "nng/nng.h"
#include "nng/exchange/stream/stream.h"
#include "nng/exchange/stream/raw_stream.h"
#ifdef SUPP_PARQUET
#include "nng/exchange/stream/someip_stream.h"
#endif
#include "nng/mqtt/mqtt_client.h"

nng_id_map *stream_node_map = NULL;

/* Held across codec calls so unregister/dlclose cannot free the node
 * or unmap the function while a reader is inside it. Codecs do not
 * call back into stream_*; pthread_rwlock is not recursive. */
static nni_rwlock stream_map_lk = NNI_RWLOCK_INITIALIZER;

enum {
	STREAM_OP_DECODE = 0,
	STREAM_OP_ENCODE = 1,
	STREAM_OP_CMD    = 2,
};

static void *
stream_invoke(uint8_t id, void *buf, int op)
{
	void *(*fn)(void *) = NULL;
	void *rv = NULL;

	nni_rwlock_rdlock(&stream_map_lk);
	if (stream_node_map != NULL) {
		stream_node *snode = nng_id_get(stream_node_map, id);
		if (snode != NULL) {
			if (op == STREAM_OP_DECODE) {
				fn = snode->decode;
			} else if (op == STREAM_OP_ENCODE) {
				fn = snode->encode;
			} else {
				fn = snode->cmd_parser;
			}
		}
	}
	if (fn != NULL) {
		rv = fn(buf);
	}
	nni_rwlock_unlock(&stream_map_lk);
	return rv;
}

int stream_register(char *name,
					uint8_t id,
					void *(*decode)(void *),
					void *(*encode)(void *),
					void *(*cmd_parser)(void *))
{
	stream_node *snode = NULL;

	if (decode == NULL || encode == NULL || cmd_parser == NULL) {
		return NNG_EINVAL;
	}

	nni_rwlock_wrlock(&stream_map_lk);
	if (stream_node_map == NULL) {
		nni_rwlock_unlock(&stream_map_lk);
		return NNG_EINVAL;
	}

	snode = nng_id_get(stream_node_map, id);
	if (snode != NULL) {
		nni_rwlock_unlock(&stream_map_lk);
		return NNG_EEXIST;
	}

	snode = nng_alloc(sizeof(*snode));
	if (snode == NULL) {
		nni_rwlock_unlock(&stream_map_lk);
		return NNG_ENOMEM;
	}

	snode->name   = name;
	snode->id     = id;
	snode->decode = decode;
	snode->encode = encode;
	snode->cmd_parser = cmd_parser;

	nng_id_set(stream_node_map, id, snode);
	nni_rwlock_unlock(&stream_map_lk);

	return 0;
}

int stream_unregister(uint8_t id)
{
	stream_node *snode = NULL;

	nni_rwlock_wrlock(&stream_map_lk);
	if (stream_node_map == NULL) {
		nni_rwlock_unlock(&stream_map_lk);
		return NNG_ENOENT;
	}
	snode = nng_id_get(stream_node_map, id);
	if (snode == NULL) {
		nni_rwlock_unlock(&stream_map_lk);
		return NNG_ENOENT;
	}

	nng_id_remove(stream_node_map, id);
	nni_rwlock_unlock(&stream_map_lk);

	nng_free(snode->name, strlen(snode->name) + 1);
	nng_free(snode, sizeof(*snode));

	return 0;
}

void *stream_decode(uint8_t id, void *buf)
{
	return stream_invoke(id, buf, STREAM_OP_DECODE);
}

void *stream_encode(uint8_t id, void *buf)
{
	return stream_invoke(id, buf, STREAM_OP_ENCODE);
}

void *stream_cmd_parser(uint8_t id, void *buf)
{
	// If input buffer is NULL, parser should return NULL directly.
	// This avoids passing a NULL pointer down to specific cmd parsers
	// (e.g. raw_cmd_parser) which expect a valid string and would
	// otherwise trigger undefined behavior.
	if (buf == NULL) {
		return NULL;
	}

	return stream_invoke(id, buf, STREAM_OP_CMD);
}

uint8_t *
stream_msg_payload(void *msg, uint32_t *out_len)
{
	uint32_t plen = 0;
	uint8_t *payload;

	if (out_len != NULL) {
		*out_len = 0;
	}
	if (msg == NULL) {
		return NULL;
	}

	if (nng_msg_get_proto_data(msg) != NULL) {
		/* Built by nng_mqtt_msg_alloc: the publish payload lives in
		 * the MQTT proto data, and payload_ptr is not set. */
		payload = nng_mqtt_msg_get_publish_payload(msg, &plen);
	} else {
		/* Broker copy made by hook_entry: plain nng_msg_alloc with
		 * header and body appended, no proto data. payload_ptr is
		 * a cursor into the body, so check it before using it. */
		uint8_t *body = nng_msg_body(msg);
		uint8_t *pptr = nng_msg_payload_ptr(msg);
		size_t   blen = nng_msg_len(msg);

		payload = NULL;
		if (body != NULL && pptr != NULL && pptr >= body &&
		    (size_t) (pptr - body) <= blen) {
			payload = pptr;
			plen    = (uint32_t) (blen - (size_t) (pptr - body));
		}
	}
	if (out_len != NULL) {
		*out_len = plen;
	}
	return payload;
}

#define UNUSED(x) ((void) x)

void stream_node_destory(void *id, void *value)
{
	UNUSED(id);
	stream_node *snode = value;

	nng_free(snode->name, strlen(snode->name) + 1);
	nng_free(snode, sizeof(*snode));

	return;
}

void stream_decoded_data_free(struct stream_decoded_data *data)
{
	if (data != NULL) {
		if (data->data != NULL) {
			nng_free(data->data, data->len);
		}
		nng_free(data, sizeof(*data));
	}

	return;
}

void stream_data_out_free(struct stream_data_out *data)
{
	/* Codecs return parquet_data_alloc() objects. Use the matching
	 * allocator and the same ownership rules with Parquet ON and OFF. */
	parquet_data_free((parquet_data *) data);
}

void stream_data_in_free(struct stream_data_in *sdata)
{
	if (sdata == NULL) {
		return;
	}

	if (sdata->datas != NULL) {
		nng_free(sdata->datas, sizeof(void *) * sdata->len);
	}

	/* msgs holds borrowed nng_msg pointers. Free the array only. */
	if (sdata->msgs != NULL) {
		nng_free(sdata->msgs, sizeof(void *) * sdata->len);
	}

	if (sdata->keys != NULL) {
		nng_free(sdata->keys, sizeof(uint64_t) * sdata->len);
	}

	if (sdata->lens != NULL) {
		nng_free(sdata->lens, sizeof(uint32_t) * sdata->len);
	}

	nng_free(sdata, sizeof(struct stream_data_in));

	return;
}

int stream_sys_init(void)
{
	int ret = 0;

	// Allow stream_sys_init to be called multiple times safely.
	// If already initialized, just return success.
	// Unlock before raw_stream_register(): it calls stream_register(),
	// which takes the same write lock.
	nni_rwlock_wrlock(&stream_map_lk);
	if (stream_node_map != NULL) {
		nni_rwlock_unlock(&stream_map_lk);
		return 0;
	}

	ret = nng_id_map_alloc(&stream_node_map, 0, 0, false);
	nni_rwlock_unlock(&stream_map_lk);
	if (ret != 0) {
		return ret;
	}

	raw_stream_register();
#ifdef SUPP_PARQUET
	// Ring queries use ordinary full batches. Only the file writer encodes.
	char *archive_name = nng_strdup("someip_archive");
	ret = archive_name == NULL ? NNG_ENOMEM :
	    stream_register(archive_name, SOMEIP_ARCHIVE_STREAM_ID,
	        raw_decode, raw_encode, raw_cmd_parser);
	if (ret != 0) {
		if (archive_name != NULL) nng_strfree(archive_name);
		stream_sys_fini();
		return ret;
	}
	ret = someip_stream_register();
	if (ret != 0) {
		stream_sys_fini();
		return ret;
	}
#endif

	return 0;
}

void stream_sys_fini(void)
{
	// Make stream_sys_fini idempotent so that double fini
	// does not lead to double-free on the id map.
	nni_rwlock_wrlock(&stream_map_lk);
	if (stream_node_map == NULL) {
		nni_rwlock_unlock(&stream_map_lk);
		return;
	}

	nng_id_map_foreach(stream_node_map, stream_node_destory);
	nng_id_map_free(stream_node_map);
	stream_node_map = NULL;
	nni_rwlock_unlock(&stream_map_lk);

	return;
}
#ifndef SUPP_PARQUET
parquet_data *parquet_data_alloc(char **schema, parquet_data_packet ***payload_arr,
    uint64_t *ts, uint32_t col_len, uint32_t row_len)
{
	parquet_data *data = nng_zalloc(sizeof(*data));
	if (data == NULL) return NULL;
	data->ts = ts;
	data->col_len = col_len + 1;
	data->row_len = row_len;
	data->schema = schema;
	data->payload_arr = payload_arr;
	return data;
}

void parquet_data_payloads_borrowed(parquet_data *data)
{
	if (data) data->payload_borrowed = true;
}
void parquet_data_ts_borrowed(parquet_data *data)
{
	if (data) data->ts_borrowed = true;
}
void parquet_data_schema_borrowed(parquet_data *data)
{
	if (data) data->schema_borrowed = true;
}
void parquet_data_packets_contiguous(parquet_data *data)
{
	if (data) data->packets_contiguous = true;
}

void parquet_data_free(parquet_data *data)
{
	if (data == NULL) return;
	for (uint32_t c = 0; data->payload_arr && c + 1 < data->col_len; c++) {
		parquet_data_packet **column = data->payload_arr[c];
		if (column == NULL) continue;
		for (uint32_t r = 0; r < data->row_len; r++) {
			parquet_data_packet *packet = column[r];
			if (packet == NULL) continue;
			if (!data->payload_borrowed && packet->data != NULL) {
				nng_free(packet->data, packet->size);
			}
			if (!data->packets_contiguous) {
				nng_free(packet, sizeof(*packet));
			}
		}
		if (data->packets_contiguous && data->row_len != 0) {
			nng_free(column[0], data->row_len * sizeof(parquet_data_packet));
		}
		nng_free(column, data->row_len * sizeof(*column));
	}
	if (!data->schema_borrowed && data->schema != NULL) {
		for (uint32_t c = 0; c < data->col_len; c++) {
			if (data->schema[c]) nng_free(data->schema[c], strlen(data->schema[c]) + 1);
		}
		nng_free(data->schema, data->col_len * sizeof(char *));
	}
	if (!data->ts_borrowed) nng_free(data->ts, data->row_len * sizeof(uint64_t));
	if (data->payload_arr != NULL) {
		nng_free(data->payload_arr,
		    (data->col_len - 1) * sizeof(*data->payload_arr));
	}
	nng_free(data, sizeof(*data));
}
#endif
