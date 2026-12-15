// Copyright 2024 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
#ifndef STREAM_H
#define STREAM_H
#include "nng/nng.h"
#include "nng/supplemental/util/idhash.h"
#include "nng/supplemental/nanolib/log.h"
#ifdef SUPP_PARQUET
#include "nng/supplemental/nanolib/parquet.h"
#else
#include "nng/supplemental/nanolib/parquet_data.h"
#endif

/* Dynamic codecs can be loaded without the message routing runtime. */
#if defined(SUPP_STREAM_PLUGIN) || (defined(SUPP_PLUGIN) && defined(SUPP_AI_STREAM))
#define NNG_STREAM_DYNAMIC
#endif

typedef struct stream_node {
	char *name;
	uint8_t id;
	void *(*decode)(void *);
	void *(*encode)(void *);
	void *(*cmd_parser)(void *);
} stream_node;

#ifndef SUPP_PARQUET
struct parquet_data {
	// Payload_arr should col first.
	// First column of schema should be
	// ts, can not be changed.
	// col_len is payload_arr col_len,
	// schema len = col_len + 1, 1 is ts col.
	uint32_t               col_len;
	uint32_t               row_len;
	uint64_t              *ts;
	char                 **schema;
	parquet_data_packet ***payload_arr;
};
#endif

/* col_len counts data columns; schema also contains ts at index 0. */
struct stream_data_out {
	uint32_t col_len;
	uint32_t row_len;
	uint64_t *ts;
	char **schema;
	parquet_data_packet ***payload_arr;
};

struct stream_data_in {
	/* msgs[i] is nng_msg*; not owned by stream_data_in (caller keeps lifetime). */
	void    **msgs;
	/* Exchange keys / timestamps, aligned with msgs. */
	uint64_t *keys;
	uint32_t  len;
	/* Timed streams use row order to distinguish equal millisecond values.
	 * Explicit application keys retain the codec's grouping semantics. */
	bool      timed;
};

/* Extract payload from an nng_msg for stream / exchange codecs.
 * Prefers nng_msg_payload_ptr (broker MQTT and non-MQTT frames). Only when
 * that is unset and CMD marks MQTT PUBLISH does it decode once and cache
 * payload_ptr. Returns NULL when msg is NULL; *out_len may be NULL. */
NNG_DECL uint8_t *stream_msg_payload(void *msg, uint32_t *out_len);

struct stream_decoded_data {
	void *data;
	uint32_t len;
};

struct cmd_data {
	bool is_sync;
	uint64_t start_key;
	uint64_t end_key;
	uint32_t schema_len;
	char **schema;
};

NNG_DECL int stream_register(char *name, uint8_t id,
						 void *(*decode)(void *),
						 void *(*encode)(void *),
						 void *(*cmd_parser)(void *));
/* Dynamic builds wait for active callbacks before unloading code.
 * Do not unregister/fini from a codec callback. In static builds, codecs
 * have static lifetime: register/unregister/init/fini require quiescent workers;
 * normal encode/decode/parser calls need no lifecycle synchronization. */
NNG_DECL int stream_unregister(uint8_t id);
NNG_DECL bool stream_is_registered(uint8_t id);
/* Parse sync|async-<uint64 start>-<uint64 end>[-schema]. The schema pointer
 * borrows input; NULL means no schema suffix. Rejects overflow/empty ranges. */
NNG_DECL int stream_parse_cmd_range(const char *input, bool *sync,
    uint64_t *start, uint64_t *end, const char **schema);
NNG_DECL void *stream_decode(uint8_t id, void *buf);
NNG_DECL void *stream_encode(uint8_t id, void *buf);
NNG_DECL void *stream_cmd_parser(uint8_t id, void *buf);
/* Returns 0 if the registry is already ready. In dynamic builds, callers
 * (including codec callbacks) get NNG_ECLOSED while fini drains callbacks.
 * Initialization can be retried after fini returns. */
NNG_DECL int stream_sys_init(void);
NNG_DECL void stream_sys_fini(void);

NNG_DECL void stream_decoded_data_free(struct stream_decoded_data *data);
NNG_DECL void stream_data_out_free(struct stream_data_out *data);
NNG_DECL void stream_data_in_free(struct stream_data_in *sdata);
#endif
