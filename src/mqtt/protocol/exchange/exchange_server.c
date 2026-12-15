// Copyright 2023 NanoMQ Team, Inc. <jaylin@emqx.io>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "core/nng_impl.h"
#include "nng/protocol/mqtt/mqtt.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "nng/mqtt/mqtt_client.h"
#include "nng/exchange/exchange.h"
#include "nng/exchange/exchange_client.h"
#include "nng/exchange/stream/stream.h"
#include "nng/exchange/stream/raw_stream.h"
#include "supplemental/mqtt/mqtt_msg.h"
#include "nng/protocol/reqrep0/rep.h"
#if defined(SUPP_PARQUET)
#include "nng/supplemental/nanolib/parquet.h"
#endif
#include "nng/supplemental/nanolib/blf.h"

#define NANO_MAX_MQ_BUFFER_LEN 1024

#ifndef NNI_PROTO_EXCHANGE_V0
#define NNI_PROTO_EXCHANGE_V0 NNI_PROTO(15, 0)
#endif

typedef struct exchange_sock_s         exchange_sock_t;
typedef struct exchange_node_s         exchange_node_t;
typedef struct exchange_pipe_s         exchange_pipe_t;

static nng_aio *query_reset_aio = NULL;
static nng_atomic_int *query_limit = NULL;
static nng_exchange_mqtt_publish_fn g_mqtt_publish_fn = NULL;
/* Replay/control only: no MQTT publish or stream encode path takes this lock.
 * Clearing the callback also waits for an in-flight publish to finish. */
static nni_mtx replay_publish_lock = NNI_MTX_INITIALIZER;

#define REPLAY_CMD_PREFIX     "replay-"
#define REPLAY_CMD_PREFIX_LEN 7

// one MQ, one Sock(TBD), one PIPE
struct exchange_pipe_s {
	nni_pipe        *pipe;
	exchange_sock_t *sock;
	bool             closed;
	uint32_t         id;
};

enum exchange_reason_codes {
	EXCHANGE_ERR_OK,
	EXCHANGE_ERR_NONE,
	EXCHANGE_ERR_TOO_FREQ,
	EXCHANGE_ERR_NOT_READY,
	EXCHANGE_ERR_KEY,
	EXCHANGE_ERR_CMD,
	EXCHANGE_ERR_RB_DECODE,
	EXCHANGE_ERR_PAR_DECODE,
	EXCHANGE_ERR_PAR_DATA_DECODE,
	EXCHANGE_ERR_PAR_SEARCH,
};

// struct exchange_ctx {
// 	nni_list_node    node;
// 	sub0_sock       *sock;
// 	exchange_pipe_t *pipe;
// 	nni_list         topics;     // TODO: Consider patricia trie
// 	nni_list         recv_queue; // can have multiple pending receives
// };

//TODO replace it with pipe
struct exchange_node_s {
	exchange_t      *ex;
	exchange_sock_t *sock;
};

struct exchange_sock_s {
	nni_mtx          mtx;
	bool             timed;
	uint64_t         last_ms;
	nni_atomic_bool  closed;
	nni_id_map       rbmsgmap;
	exchange_node_t *ex_node;
	nng_socket      *pair0_sock;
	nni_aio          query_aio;
	nni_lmq          lmq;
};


static void exchange_sock_init(void *arg, nni_sock *sock);
static void exchange_sock_fini(void *arg);
static void exchange_sock_open(void *arg);
static void exchange_sock_send(void *arg, nni_aio *aio);
static void exchange_sock_recv(void *arg, nni_aio *aio);

static int
exchange_add_ex(exchange_sock_t *s, exchange_t *ex, bool timed)
{
	nni_mtx_lock(&s->mtx);

	if (s->ex_node != NULL) {
		log_error("exchange client add exchange failed! ex_node is not NULL!\n");
		nni_mtx_unlock(&s->mtx);
		return -1;
	}

	exchange_node_t *node;
	node = (exchange_node_t *)nng_alloc(sizeof(exchange_node_t));
	if (node == NULL) {
		log_error("exchange client add exchange failed! No memory!\n");
		nni_mtx_unlock(&s->mtx);
		return -1;
	}

	node->ex = ex;
	node->sock = s;

	s->timed = timed;
	s->ex_node = node;
	nni_mtx_unlock(&s->mtx);
	return 0;
}

static void query_send_eof(nng_socket *sock, nng_aio *aio, int pcode, int rcode)
{
	NNI_ARG_UNUSED(aio);
	nng_msg *msg = NULL;
	char rc[32];
	int len = snprintf(rc, sizeof(rc), "%d,%d", pcode, rcode);
	unsigned char eof[2] = { 0x0B, 0xAD };
	if (nng_msg_alloc(&msg, 0) != 0) return;
	if (nng_msg_append(msg, eof, sizeof(eof)) != 0 ||
	    nng_msg_append(msg, rc, (size_t) len) != 0 ||
	    nng_sendmsg(*sock, msg, 0) != 0) {
		nng_msg_free(msg);
	}
}

void
nng_exchange_set_mqtt_publish_fn(nng_exchange_mqtt_publish_fn fn)
{
	nni_mtx_lock(&replay_publish_lock);
	g_mqtt_publish_fn = fn;
	nni_mtx_unlock(&replay_publish_lock);
}

void
nng_exchange_replay_cmd_free(nng_exchange_replay_cmd *cmd)
{
	if (cmd == NULL) {
		return;
	}
	if (cmd->pub_topic != NULL) {
		nng_strfree(cmd->pub_topic);
		cmd->pub_topic = NULL;
	}
	cmd->start_key   = 0;
	cmd->end_key     = 0;
	cmd->interval_ms = 0;
}

int
nng_exchange_replay_cmd_parse(const char *input, nng_exchange_replay_cmd *out)
{
	const char *p;
	char       *end;

	if (input == NULL || out == NULL) {
		return -1;
	}
	memset(out, 0, sizeof(*out));

	if (strncmp(input, REPLAY_CMD_PREFIX, REPLAY_CMD_PREFIX_LEN) != 0) {
		return -1;
	}
	p = input + REPLAY_CMD_PREFIX_LEN;
	if (*p < '0' || *p > '9') {
		return -1;
	}
	errno = 0;
	out->start_key = (uint64_t) strtoull(p, &end, 10);
	if (errno == ERANGE || end == p || *end != '-') {
		return -1;
	}
	p = end + 1;

	if (*p < '0' || *p > '9') {
		return -1;
	}
	errno = 0;
	out->end_key = (uint64_t) strtoull(p, &end, 10);
	if (errno == ERANGE || end == p || *end != '-') {
		return -1;
	}
	p = end + 1;

	if (*p < '0' || *p > '9') {
		return -1;
	}
	errno = 0;
	out->interval_ms = (uint64_t) strtoull(p, &end, 10);
	if (errno == ERANGE || end == p || *end != '-' ||
	    out->interval_ms > INT32_MAX) {
		return -1;
	}
	p = end + 1;

	if (*p == '\0') {
		return -1;
	}
	if (out->start_key > out->end_key) {
		return -1;
	}

	out->pub_topic = nng_strdup(p);
	if (out->pub_topic == NULL) {
		return -1;
	}
	return 0;
}

static void
query_send_replay_summary(nng_socket *sock, uint32_t sent, uint32_t failed,
    uint32_t total)
{
	nng_msg *msg = NULL;
	char     buf[96];
	int      n;

	if (nng_msg_alloc(&msg, 0) != 0) {
		return;
	}
	n = snprintf(buf, sizeof(buf), "replay_ok,%u,%u,%u", sent, failed, total);
	if (n <= 0 || nng_msg_append(msg, buf, (size_t) n) != 0 ||
	    nng_sendmsg(*sock, msg, 0) != 0) nng_msg_free(msg);
}

#if defined(SUPP_PARQUET)
static inline void parquet_datas_ret_free(
    parquet_data_ret **parquet_datas, uint32_t size);

static bool
replay_ready(exchange_sock_t *s)
{
	nni_mtx_lock(&replay_publish_lock);
	bool ready = g_mqtt_publish_fn != NULL;
	nni_mtx_unlock(&replay_publish_lock);
	return ready && !nni_atomic_get_bool(&s->closed);
}

static bool
replay_wait(exchange_sock_t *s, uint64_t delay)
{
	while (replay_ready(s)) {
		if (delay == 0) return true;
		nng_duration step = delay > 50 ? 50 : (nng_duration) delay;
		nng_msleep(step);
		delay -= step;
	}
	return false;
}

static void
query_replay(exchange_sock_t *s, const nng_exchange_replay_cmd *cmd, int rc[2])
{
	parquet_filename_range  file_range;
	parquet_data_ret      **parquet_datas = NULL;
	uint32_t                file_count    = 0;
	const char             *schema[]      = { "data" };
	uint32_t                sent          = 0;
	uint32_t                failed        = 0;
	uint32_t                total         = 0;
	uint64_t                prev_ts       = 0;
	bool                    have_prev     = false;
	char                   *ex_topic;

	rc[0] = EXCHANGE_ERR_OK;
	rc[1] = EXCHANGE_ERR_OK;

	if (!replay_ready(s)) {
		log_error("replay: mqtt publish callback not registered");
		rc[0] = EXCHANGE_ERR_NOT_READY;
		query_send_replay_summary(s->pair0_sock, 0, 0, 0);
		return;
	}

	ex_topic = s->ex_node->ex->topic;
	if (strcmp(cmd->pub_topic, ex_topic) == 0) {
		log_warn("replay pub_topic equals exchange topic '%s' "
		         "(write-back risk)",
		    ex_topic);
	}

	file_range.filename = NULL;
	file_range.keys[0]  = cmd->start_key;
	file_range.keys[1]  = cmd->end_key;

	parquet_datas = parquet_get_data_packets_in_range_by_column(&file_range,
	    ex_topic, schema, 1, &file_count);
	if (parquet_datas == NULL || file_count == 0) {
		log_warn("replay: no parquet data in range");
		rc[0] = EXCHANGE_ERR_NONE;
		parquet_datas_ret_free(parquet_datas, file_count);
		query_send_replay_summary(s->pair0_sock, 0, 0, 0);
		return;
	}

	for (uint32_t fi = 0; fi < file_count; fi++) {
		parquet_data_ret *ret = parquet_datas[fi];
		if (ret == NULL || ret->row_len == 0 || ret->col_len == 0 ||
		    ret->ts == NULL || ret->payload_arr == NULL ||
		    ret->payload_arr[0] == NULL) {
			continue;
		}

		for (uint32_t row = 0; row < ret->row_len; row++) {
			parquet_data_packet *pkt;
			uint64_t             ts;
			int                  prv;

			pkt = ret->payload_arr[0][row];
			if (pkt == NULL || pkt->data == NULL || pkt->size == 0) {
				continue;
			}

			ts = ret->ts[row];
			uint64_t delay = 0;
			if (have_prev) {
				if (cmd->interval_ms > 0) delay = cmd->interval_ms;
				else if (ts >= prev_ts) delay = ts - prev_ts;
				else log_warn("replay: non-monotonic timestamps");
			}
			if (!replay_wait(s, delay)) {
				rc[0] = EXCHANGE_ERR_NOT_READY;
				goto done;
			}
			nni_mtx_lock(&replay_publish_lock);
			if (g_mqtt_publish_fn == NULL || nni_atomic_get_bool(&s->closed)) {
				nni_mtx_unlock(&replay_publish_lock);
				rc[0] = EXCHANGE_ERR_NOT_READY;
				goto done;
			}
			prv = g_mqtt_publish_fn(cmd->pub_topic, pkt->data,
			    pkt->size, 0, false);
			nni_mtx_unlock(&replay_publish_lock);
			total++;
			if (prv == 0) {
				sent++;
			} else {
				failed++;
				log_warn("replay: publish failed rv=%d topic=%s",
				    prv, cmd->pub_topic);
			}
			prev_ts   = ts;
			have_prev = true;
		}
	}

done:
	parquet_datas_ret_free(parquet_datas, file_count);
	query_send_replay_summary(s->pair0_sock, sent, failed, total);
	log_info("replay done sent=%u failed=%u total=%u", sent, failed, total);
}
#else
static void
query_replay(exchange_sock_t *s, const nng_exchange_replay_cmd *cmd, int rc[2])
{
	NNI_ARG_UNUSED(cmd);
	log_error("replay: parquet support not enabled");
	rc[0] = EXCHANGE_ERR_NOT_READY;
	rc[1] = EXCHANGE_ERR_OK;
	query_send_replay_summary(s->pair0_sock, 0, 0, 0);
}
#endif

static inline void parquet_data_ret_free(struct parquet_data_ret *parquet_data)
{
	if (parquet_data == NULL) {
		return;
	}
	if (parquet_data->payload_arr != NULL) {
		for (uint32_t j = 0; j < parquet_data->col_len; j++) {
			if (parquet_data->payload_arr[j] != NULL) {
				for (uint32_t k = 0; k < parquet_data->row_len; k++) {
					if (parquet_data->payload_arr[j][k] != NULL) {
						if (parquet_data->payload_arr[j][k]->data != NULL) {
							nng_free(parquet_data->payload_arr[j][k]->data, parquet_data->payload_arr[j][k]->size);
						}
						nng_free(parquet_data->payload_arr[j][k], sizeof(parquet_data_packet));
					}
				}
				nng_free(parquet_data->payload_arr[j], sizeof(parquet_data_packet *) * parquet_data->row_len);
			}
		}
		nng_free(parquet_data->payload_arr, sizeof(parquet_data_packet **) * parquet_data->col_len);
	}

	if (parquet_data->schema != NULL) {
		for (uint32_t i = 0; i < parquet_data->col_len; i++) {
			if (parquet_data->schema[i] != NULL) {
				nng_free(parquet_data->schema[i], strlen(parquet_data->schema[i]) + 1);
			}
		}
		nng_free(parquet_data->schema, sizeof(char *) * parquet_data->col_len);
	}

	if (parquet_data->ts != NULL) {
		nng_free(parquet_data->ts, sizeof(uint64_t) * parquet_data->row_len);
	}

	nng_free(parquet_data, sizeof(struct parquet_data_ret));

	return;
}

static inline void parquet_datas_ret_free(parquet_data_ret **parquet_datas, uint32_t size)
{
	if (parquet_datas == NULL) {
		return;
	}
	for (uint32_t i = 0; i < size; i ++) {
		parquet_data_ret *parquet_data = parquet_datas[i];
		parquet_data_ret_free(parquet_data);
	}

	nng_free(parquet_datas, sizeof(parquet_data_ret *) * size);

	return;
}

static inline void ringbus_stream_data_in_free(struct stream_data_in *stream_data_in)
{
	stream_data_in_free(stream_data_in);
}

static struct stream_data_in *ringbus_stream_data_in_init(uint32_t count, nng_msg **msgList)
{
	struct stream_data_in *stream_data = NULL;

	if (msgList == NULL || count == 0) {
		return NULL;
	}

	stream_data = nng_alloc(sizeof(struct stream_data_in));
	if (stream_data == NULL) {
		log_error("Failed to allocate memory for stream_data\n");
		return NULL;
	}
	stream_data->len  = count;
	stream_data->msgs = nng_alloc(sizeof(void *) * count);
	if (stream_data->msgs == NULL) {
		log_error("Failed to allocate memory for stream_data->msgs\n");
		nng_free(stream_data, sizeof(struct stream_data_in));
		return NULL;
	}
	stream_data->keys = nng_alloc(sizeof(uint64_t) * count);
	if (stream_data->keys == NULL) {
		log_error("Failed to allocate memory for stream_data->keys\n");
		nng_free(stream_data->msgs, sizeof(void *) * count);
		nng_free(stream_data, sizeof(struct stream_data_in));
		return NULL;
	}

	for (uint32_t i = 0; i < count; i++) {
		stream_data->msgs[i] = msgList[i];
		stream_data->keys[i] = nni_msg_get_timestamp(msgList[i]);
	}

	return stream_data;
}

static void
ringbus_projection_free(parquet_data_ret *view)
{
	if (view == NULL) return;
	/* Only these two pointer arrays and the view belong to the projection.
	 * Column names, rows, cells and timestamps still belong to encoded. */
	nng_free(view->schema, sizeof(char *) * view->col_len);
	nng_free(view->payload_arr,
	    sizeof(parquet_data_packet **) * view->col_len);
	nng_free(view, sizeof(*view));
}

static parquet_data_ret *
ringbus_parquet_data_ret_init(const parquet_data *encoded, const struct cmd_data *cmd)
{
	parquet_data_ret source;
	if (cmd == NULL || parquet_data_view(encoded, &source) != 0) {
		return NULL;
	}
	uint32_t cols = 0;
	for (uint32_t c = 0; c < source.col_len; c++) {
		bool match = cmd->schema_len == 0;
		for (uint32_t j = 0; !match && j < cmd->schema_len; j++) {
			match = strcmp(source.schema[c], cmd->schema[j]) == 0;
		}
		if (match) cols++;
	}
	parquet_data_ret *view = nng_alloc(sizeof(*view));
	if (view == NULL) return NULL;
	*view = source;
	view->col_len = cols;
	/* A projected topic can be absent from an older pivot batch. Keep its
	 * timestamps, just as rows with a NULL cell in a present column do. */
	if (cols == 0) {
		view->schema = NULL;
		view->payload_arr = NULL;
		return view;
	}
	view->schema = nng_alloc(sizeof(char *) * cols);
	view->payload_arr = nng_alloc(sizeof(parquet_data_packet **) * cols);
	if (view->schema == NULL || view->payload_arr == NULL) {
		ringbus_projection_free(view);
		return NULL;
	}
	uint32_t dst = 0;
	for (uint32_t c = 0; c < source.col_len; c++) {
		bool match = cmd->schema_len == 0;
		for (uint32_t j = 0; !match && j < cmd->schema_len; j++) {
			match = strcmp(source.schema[c], cmd->schema[j]) == 0;
		}
		if (match) {
			view->schema[dst] = source.schema[c];
			view->payload_arr[dst++] = source.payload_arr[c];
		}
	}
	return view;
}

static struct stream_decoded_data *
fuzz_search_result_cat(exchange_sock_t *s, nng_msg **msgs, uint32_t count,
    struct cmd_data *cmd)
{
	uint8_t type = s->ex_node->ex->streamType;
	struct stream_data_in *in = ringbus_stream_data_in_init(count, msgs);
	if (in == NULL) return NULL;
	in->timed = s->timed;
	parquet_data *encoded = stream_encode(type, in);
	ringbus_stream_data_in_free(in);
	if (encoded == NULL) return NULL;
	parquet_data_ret all;
	struct stream_decoded_data *decoded = NULL;
	if (cmd->schema_len == 0 && parquet_data_view(encoded, &all) == 0) {
		decoded = stream_decode(type, &all);
	} else {
		parquet_data_ret *view = ringbus_parquet_data_ret_init(encoded, cmd);
		decoded = view ? stream_decode(type, view) : NULL;
		/* stream_decode borrows view; even on failure do not deep-free it. */
		ringbus_projection_free(view);
	}
	parquet_data_free(encoded);
	return decoded;
}

/* Called under s->mtx, which also serializes enqueue and drain. Keep the
 * references while the caller processes the records outside the lock. */
static int
exchange_snapshot_locked(exchange_sock_t *s, uint64_t start, uint64_t end,
    uint32_t *count, nng_msg ***msgs)
{
	int rv;
	if (s->ex_node == NULL || s->ex_node->ex->rb_count != 1) {
		return NNG_ESTATE;
	}
	if (!s->timed && start == end) {
		*count = 1;
		rv = exchange_client_get_msgs_by_key(s, start, 1, msgs);
		if (rv == 0) {
			nni_msg_set_untyped_data((*msgs)[0], (void *) (uintptr_t) start);
		}
	} else {
		rv = exchange_client_get_msgs_fuzz(s, start, end, count, msgs);
	}
	if (rv == 0) {
		for (uint32_t i = 0; i < *count; i++) {
			nni_msg_clone((*msgs)[i]);
		}
	}
	return rv;
}

/* Release the snapshot references even when a codec fails. */
static void
query_msgs_free(nng_msg **msgs, uint32_t count)
{
	if (msgs == NULL) return;
	for (uint32_t i = 0; i < count; i++) nng_msg_free(msgs[i]);
	nng_free(msgs, sizeof(*msgs) * count);
}

static int
query_prepare_messages(nng_msg **msgs, uint32_t count, uint8_t type)
{
	/* Broker messages already have a payload pointer and are read-only.
	 * Lazy MQTT decode modifies the message, so give it a private wire
	 * copy before a concurrent drain can start decoding the original. */
	for (uint32_t i = 0; i < count; i++) {
		nng_msg *src = msgs[i];
		uint32_t len;
		if (nng_msg_payload_ptr(src) != NULL ||
		    (type == RAW_STREAM_ID &&
		        nng_mqtt_msg_get_publish_payload(src, &len) != NULL)) {
			continue;
		}
		nng_msg *copy;
		if (nng_msg_alloc(&copy, 0) != 0) {
			return NNG_ENOMEM;
		}
		if (nng_msg_header_append(copy, nng_msg_header(src),
		        nng_msg_header_len(src)) != 0 ||
		    nng_msg_append(copy, nng_msg_body(src), nng_msg_len(src)) != 0) {
			nng_msg_free(copy);
			return NNG_ENOMEM;
		}
		nng_msg_set_cmd_type(copy, nng_msg_get_cmd_type(src));
		nng_msg_set_timestamp(copy, nng_msg_get_timestamp(src));
		msgs[i] = copy;
		nng_msg_free(src);
	}
	return 0;
}

static int
query_snapshot(exchange_sock_t *s, uint64_t start, uint64_t end,
    uint32_t *count, nng_msg ***msgs)
{
	nni_mtx_lock(&s->mtx);
	int rv = exchange_snapshot_locked(s, start, end, count, msgs);
	if (rv == 0 &&
	    (rv = query_prepare_messages(*msgs, *count, s->ex_node->ex->streamType)) != 0) {
		query_msgs_free(*msgs, *count);
		*msgs = NULL;
		*count = 0;
	}
	nni_mtx_unlock(&s->mtx);
	return rv;
}

static int
query_send_buffer(exchange_sock_t *s, const void *data, size_t len)
{
	nng_msg *msg = NULL;
	int rv = nng_msg_alloc(&msg, len);
	if (rv != 0) return rv;
	if (len != 0) memcpy(nng_msg_body(msg), data, len);
	if (s->pair0_sock == NULL) {
		nng_msg_free(msg);
		return NNG_ECLOSED;
	}
	rv = nng_sendmsg(*s->pair0_sock, msg, 0);
	if (rv != 0) nng_msg_free(msg);
	return rv;
}

static void
query_send_sync(exchange_sock_t *s, struct cmd_data *cmd, int rc[2])
{
	nng_msg *reply = NULL;
	if (nng_msg_alloc(&reply, 0) != 0) {
		rc[0] = rc[1] = EXCHANGE_ERR_PAR_DATA_DECODE;
		return;
	}
	uint32_t count_rb = 0;
	nng_msg **msgs = NULL;
	int rb_status = query_snapshot(s, cmd->start_key, cmd->end_key, &count_rb, &msgs);
#if defined(SUPP_PARQUET)
	uint32_t count = 0;
	parquet_filename_range range = { NULL, { cmd->start_key, cmd->end_key } };
	parquet_data_ret **rows = parquet_get_data_packets_in_range_by_column(
	    &range, s->ex_node->ex->topic, (const char **) cmd->schema,
	    cmd->schema_len, &count);
	if (rows == NULL) {
		rc[0] = EXCHANGE_ERR_NONE;
	} else {
		/* Decode and release each result immediately, avoiding an additional
		 * array of all decoded files alongside the assembled reply. */
		for (uint32_t i = 0; i < count; i++) {
			if (rows[i] != NULL && rows[i]->row_len == 0) {
				parquet_data_ret_free(rows[i]);
				continue;
			}
			struct stream_decoded_data *decoded = rows[i] ?
			    stream_decode(s->ex_node->ex->streamType, rows[i]) : NULL;
			if (decoded == NULL || nng_msg_append(reply,
			        decoded->data, decoded->len) != 0) {
				rc[0] = EXCHANGE_ERR_PAR_DATA_DECODE;
			}
			stream_decoded_data_free(decoded);
			parquet_data_ret_free(rows[i]);
		}
		nng_free(rows, sizeof(*rows) * count);
	}
#endif
	if (rb_status == 0) {
		struct stream_decoded_data *decoded = fuzz_search_result_cat(
		    s, msgs, count_rb, cmd);
		query_msgs_free(msgs, count_rb);
		if (decoded == NULL || nng_msg_append(reply, decoded->data,
		        decoded->len) != 0) {
			rc[1] = EXCHANGE_ERR_RB_DECODE;
		}
		stream_decoded_data_free(decoded);
	} else {
		rc[1] = rb_status == NNG_ENOMEM ? EXCHANGE_ERR_RB_DECODE : EXCHANGE_ERR_NONE;
	}
	if (nng_sendmsg(*s->pair0_sock, reply, 0) != 0) nng_msg_free(reply);
}

static void query_send_async(exchange_sock_t *s, struct cmd_data *cmd_data, int rc[2])
{
	struct stream_decoded_data *ringbus_decoded_data = NULL;

#if defined(SUPP_PARQUET)
	parquet_filename_range **file_ranges = NULL;

	file_ranges = parquet_get_file_ranges(cmd_data->start_key, cmd_data->end_key, s->ex_node->ex->topic);
	if (file_ranges != NULL) {
		uint32_t size = 0;
		uint32_t file_range_idx = 0;
		parquet_filename_range *file_range = NULL;

		file_range = file_ranges[file_range_idx++];
		if (file_range == NULL) {
			log_error("file range is null");
		}
		while (file_range != NULL) {
			parquet_data_ret **parquet_datas = NULL;

			parquet_datas = parquet_get_data_packets_in_range_by_column(file_range,
																		s->ex_node->ex->topic,
																		(const char **)cmd_data->schema,
																		cmd_data->schema_len,
																		&size);
			if (parquet_datas != NULL) {
				if (size < 1) {
					log_warn("parquet_datas size: %d", size);
					rc[0] = EXCHANGE_ERR_PAR_SEARCH;
				}
				for (uint32_t i = 0; i < size; i++) {
					if (parquet_datas[i] != NULL && parquet_datas[i]->row_len == 0)
						continue; // Valid empty interval inside this file's span.
					if (parquet_datas[i] != NULL) {
						struct stream_decoded_data *parquet_decoded_data = NULL;

						parquet_decoded_data = stream_decode(s->ex_node->ex->streamType, parquet_datas[i]);
						if (parquet_decoded_data != NULL && parquet_decoded_data->len > 0) {
							log_info("parquet_decoded_data[%d] size: %d", i, parquet_decoded_data->len);
							if (query_send_buffer(s, parquet_decoded_data->data,
							        parquet_decoded_data->len) != 0) {
								rc[0] = EXCHANGE_ERR_PAR_DATA_DECODE;
							}
						} else {
							rc[0] = EXCHANGE_ERR_PAR_DATA_DECODE;
							if (parquet_decoded_data == NULL) {
								log_warn("parquet_decoded_data is null");
							} else {
								log_warn("parquet_decoded_data len : %d", parquet_decoded_data->len);
							}
						}
						stream_decoded_data_free(parquet_decoded_data);
					} else {
						rc[0] = EXCHANGE_ERR_PAR_DECODE;
						log_error("parquet_datas[%d] is NULL", i);
					}
				}
				parquet_datas_ret_free(parquet_datas, size);
			} else {
				rc[0] = EXCHANGE_ERR_PAR_SEARCH;
				log_error("parquet_get_data_packets_in_range_by_column failed!");
			}
			nng_free((void *)file_range->filename, strlen(file_range->filename) + 1);
			nng_free(file_range, sizeof(parquet_filename_range));
			file_range = file_ranges[file_range_idx++];
		}
		nng_free(file_ranges, sizeof(parquet_filename_range *) * file_range_idx);
	} else {
		log_error("parquet_find_file_range %ld~%ld failed!",
				cmd_data->start_key, cmd_data->end_key);
		rc[0] = EXCHANGE_ERR_NONE;
	}
#endif

	uint32_t count = 0;
	nng_msg **msgList = NULL;
	int ret = query_snapshot(s, cmd_data->start_key, cmd_data->end_key, &count, &msgList);
	if (ret == 0 && count != 0 && msgList != NULL) {
		ringbus_decoded_data = fuzz_search_result_cat(s, msgList, count, cmd_data);
		if (ringbus_decoded_data == NULL) {
			rc[1] = EXCHANGE_ERR_RB_DECODE;
			log_error("fuzz_search_result_cat failed!");
		}
		query_msgs_free(msgList, count);
	} else {
		rc[1] = ret == NNG_ENOMEM ? EXCHANGE_ERR_RB_DECODE : EXCHANGE_ERR_NONE;
		log_warn("ringbus failed! count: %d", count);
	}

	if (ringbus_decoded_data != NULL) {
		if (ringbus_decoded_data->len > 0 && query_send_buffer(s,
		        ringbus_decoded_data->data, ringbus_decoded_data->len) != 0) {
			rc[1] = EXCHANGE_ERR_RB_DECODE;
		}
		stream_decoded_data_free(ringbus_decoded_data);
	}

	return;
}

static void cmd_data_free(struct cmd_data *cmd_data)
{
	if (cmd_data != NULL) {
		if (cmd_data->schema != NULL) {
			for (uint32_t i = 0; i < cmd_data->schema_len; i++) {
				if (cmd_data->schema[i] != NULL) {
					nng_free(cmd_data->schema[i], strlen(cmd_data->schema[i]) + 1);
				}
			}
			nng_free(cmd_data->schema, sizeof(char *) * cmd_data->schema_len);
		}
		nng_free(cmd_data, sizeof(struct cmd_data));
	}

	return;
}

static void
query_cb(void *arg)
{
	int rv = 0;
	exchange_sock_t *s = arg;

	nni_aio *aio = &s->query_aio;
	nng_msg *msg = nng_aio_get_msg(aio);
	nng_aio_set_msg(aio, NULL);
	if (nng_aio_result(aio) != 0 || nni_atomic_get_bool(&s->closed)) {
		nng_msg_free(msg);
		return;
	}
	if (msg == NULL) {
		nng_recv_aio(*(s->pair0_sock), aio);
		log_error("NUll Commanding msg!");
		return;
	}

	if (query_limit != NULL) {
		rv = nng_atomic_dec_nv(query_limit);
		if (rv < 0) {
			log_warn("Hook searching too frequently");
			query_send_eof(s->pair0_sock, &s->query_aio,
					EXCHANGE_ERR_TOO_FREQ, EXCHANGE_ERR_TOO_FREQ);
			nng_recv_aio(*(s->pair0_sock), aio);
			nng_msg_free(msg);
			return;
		}
	}

	if (s->ex_node == NULL || s->ex_node->ex == NULL || s->ex_node->ex->topic[0] == 0) {
		query_send_eof(s->pair0_sock, &s->query_aio,
				EXCHANGE_ERR_NOT_READY, EXCHANGE_ERR_NOT_READY);
		nng_recv_aio(*(s->pair0_sock), aio);
		log_error("exchange_sock_t is not ready!");
		nng_msg_free(msg);
		return;
	}
	char *topic = s->ex_node->ex->topic;

	char *keystr = (char *)nng_msg_body(msg);
	size_t keylen = nng_msg_len(msg);
	if (keystr == NULL || keylen == 0 || keystr[keylen - 1] != '\0' ||
	    memchr(keystr, '\0', keylen - 1) != NULL) {
		query_send_eof(s->pair0_sock, &s->query_aio, EXCHANGE_ERR_KEY, EXCHANGE_ERR_KEY);
		nng_recv_aio(*(s->pair0_sock), aio);
		log_error("error in parsing keystr");
		nng_msg_free(msg);
		return;
	}


	log_info("Recv command: *** topic: ***");
	log_debug("Recv command: %s topic: %s", keystr, topic);

	/* replay-<start>-<end>-<interval_ms>-<pub_topic> (before stream_cmd_parser) */
	if (strncmp(keystr, REPLAY_CMD_PREFIX, REPLAY_CMD_PREFIX_LEN) == 0) {
		nng_exchange_replay_cmd rcmd;
		int                     codes[2] = { EXCHANGE_ERR_OK, EXCHANGE_ERR_OK };

		if (nng_exchange_replay_cmd_parse(keystr, &rcmd) != 0) {
			log_error("replay cmd parse failed: %s", keystr);
			query_send_eof(s->pair0_sock, &s->query_aio,
			    EXCHANGE_ERR_CMD, EXCHANGE_ERR_CMD);
			nng_recv_aio(*(s->pair0_sock), aio);
			nng_msg_free(msg);
			return;
		}
		query_replay(s, &rcmd, codes);
		nng_exchange_replay_cmd_free(&rcmd);
		query_send_eof(s->pair0_sock, &s->query_aio, codes[0], codes[1]);
		nng_recv_aio(*(s->pair0_sock), aio);
		nng_msg_free(msg);
		return;
	}

	struct cmd_data *cmd_data = stream_cmd_parser(s->ex_node->ex->streamType, keystr);
	if (cmd_data == NULL) {
		log_error("stream_cmd_parser failed!");
		query_send_eof(s->pair0_sock, &s->query_aio, EXCHANGE_ERR_CMD, EXCHANGE_ERR_CMD);
		nng_recv_aio(*(s->pair0_sock), aio);
		nng_msg_free(msg);
		return;
	}

	int codes[2] = { EXCHANGE_ERR_OK };
	if (cmd_data->start_key > cmd_data->end_key ||
	    (cmd_data->schema_len > UINT16_MAX ||
	        (cmd_data->schema_len > 0 && cmd_data->schema == NULL))) {
		codes[0] = codes[1] = EXCHANGE_ERR_CMD;
	} else if (cmd_data->is_sync) {
		query_send_sync(s, cmd_data, codes);
	} else {
		query_send_async(s, cmd_data, codes);
	}

	query_send_eof(s->pair0_sock, &s->query_aio, codes[0], codes[1]);
	nng_recv_aio(*(s->pair0_sock), aio);
	cmd_data_free(cmd_data);
	nng_msg_free(msg);

	return;
}

#define QUERY_RESET_DURATION 5

static void query_reset_cb(void *arg)
{
	uint32_t *query_limit_conf = (uint32_t *)arg;

	nng_duration duration;

	duration = QUERY_RESET_DURATION * 1000;

	nng_atomic_set(query_limit, *query_limit_conf);

	nng_sleep_aio(duration, query_reset_aio);

	return;
}

static void
exchange_sock_init(void *arg, nni_sock *sock)
{
	NNI_ARG_UNUSED(sock);
	exchange_sock_t *s = arg;

	nni_atomic_init_bool(&s->closed);
	nni_atomic_set_bool(&s->closed, false);
	nni_mtx_init(&s->mtx);
	nni_id_map_init(&s->rbmsgmap, 0, 0, true);
	s->timed = false;
	s->last_ms = 0;
	s->pair0_sock = NULL;

	nni_lmq_init(&s->lmq, 256);

	nni_aio_init(&s->query_aio, query_cb, s);


	return;
}

static void
exchange_sock_fini(void *arg)
{
	exchange_sock_t *s = arg;
	exchange_node_t *ex_node;
//	nng_msg *msg;

	ex_node = s->ex_node;

//	if ((msg = nni_aio_get_msg(&s->ex_aio)) != NULL) {
//		nni_aio_set_msg(&s->ex_aio, NULL);
//		nni_msg_free(msg);
//	}

	nni_aio_fini(&s->query_aio);

	if (ex_node != NULL) {
		exchange_release(ex_node->ex);
		nni_free(ex_node, sizeof(*ex_node));
		s->ex_node = NULL;
	}

	nni_id_map_fini(&s->rbmsgmap);
	nni_lmq_fini(&s->lmq);
	nni_mtx_fini(&s->mtx);

	return;
}

static void
exchange_sock_open(void *arg)
{
	NNI_ARG_UNUSED(arg);
	return;
}

static void
exchange_sock_close(void *arg)
{
	exchange_sock_t *s = arg;

	nni_atomic_set_bool(&s->closed, true);
	nni_aio_stop(&s->query_aio);
	nni_aio_close(&s->query_aio);

	return;
}

/* The socket mutex serializes changes to the ring and its index. */
static inline int
exchange_client_handle_msg(exchange_node_t *ex_node, uint64_t key,
    nni_msg *msg, nni_aio *aio)
{
	exchange_sock_t *s = ex_node->sock;
	nni_id_map *index = &s->rbmsgmap;
	nni_aio_set_prov_data(aio, NULL);

	if (ex_node->ex->rb_count != 1) {
		return -1;
	}

	ringBuffer_t *rb = ex_node->ex->rbs[0];
	bool rollover = rb->size == rb->cap && rb->fullOp != RB_FULL_NONE;
	if (s->timed) {
		/* The socket mutex orders concurrent senders. Clamp a late sample
		 * without inventing future milliseconds. Within a millisecond the
		 * ring position identifies the row. Index only the first one for
		 * legacy single-message lookups, including after rollover. */
		if (key < s->last_ms) {
			key = s->last_ms;
			nni_msg_set_timestamp(msg, key);
		}
		if (!rollover && rb->size > 0 && key == s->last_ms) {
			return exchange_handle_msg(ex_node->ex, key, msg, aio);
		}
	} else if (nni_id_get(index, key) != NULL) {
		log_error("Exchange requires unique message keys");
		return -1;
	}

	nni_id_map next_batch;
	nni_id_map *dest = index;
	if (rollover) {
		/* Every rollover removes the entire old batch. Reserve the new
		 * index entry before enqueue takes ownership of the message. */
		nni_id_map_init(&next_batch, 0, 0, true);
		dest = &next_batch;
	}
	if (nni_id_set(dest, key, msg) != 0) {
		log_error("Failed to index exchange message");
		return -1;
	}

	int rv = exchange_handle_msg(ex_node->ex, key, msg, aio);
	if (rv != 0) {
		/* A failed rollover may still own the same key in the old ring. */
		nni_id_remove(dest, key);
	}
	if (dest == &next_batch) {
		if (rv == 0 || rb->size == 0) {
			/* Some persistence failures also empty the ring. */
			nni_id_map_fini(index);
			*index = next_batch;
		} else {
			nni_id_map_fini(&next_batch);
		}
	}
	if (rv != 0) {
		log_error("Failed to enqueue exchange message");
		return -1;
	}
	if (s->timed) s->last_ms = key;
	return 0;
}

static inline void
exchange_do_send(exchange_node_t *ex_node, nni_msg *msg, nni_aio *user_aio)
{
	int ret = 0;

	exchange_sock_t *s = ex_node->sock;
	if (nni_atomic_get_bool(&s->closed)) {
		// This occurs if the mqtt_pipe_close has been called.
		// In that case we don't want any more processing.
		log_error("[***]exchange sock is closed!");
		log_debug("[%s]exchange sock is closed!", ex_node->ex->topic);
		nni_aio_set_msg(user_aio, msg);
		nni_aio_finish_error(user_aio, NNG_EINVAL);
		return;
	}

	uint64_t timestamp = nni_msg_get_timestamp(msg);
	ret = exchange_client_handle_msg(ex_node, timestamp, msg, user_aio);
	if (ret != 0) {
		/* A rejected publish can be retried on another exchange. */
		if (s->timed) {
			nni_msg_set_timestamp(msg, timestamp);
		}
		log_error("[***]exchange handle msg failed%d!", ret);
		log_debug("[%s]exchange handle msg failed%d!", ex_node->ex->topic, ret);
		nni_aio_set_msg(user_aio, msg);
		nni_aio_finish_error(user_aio, NNG_EINVAL);
	} else {
		nng_msg *tmsg = nng_aio_get_msg(user_aio);
		if (tmsg != NULL) {
			char *topic = ex_node->ex->topic;
			nng_msg_set_conn_param(tmsg, topic);
			nng_msg_set_cmd_type(tmsg, ex_node->ex->streamType);
			nng_msg_set_payload_ptr(tmsg, (uint8_t *)ex_node->ex->chunk_size);
			nni_aio_set_msg(user_aio, tmsg);
		}
		nni_aio_finish(user_aio, 0, 0);
	}

	return;
}

static void
exchange_sock_send(void *arg, nni_aio *aio)
{
	nni_msg         *msg = NULL;
	exchange_node_t *ex_node = NULL;
	exchange_sock_t *s = arg;

	if (nni_aio_begin(aio) != 0) {
		log_error("reuse aio in exchanging!");
		return;
	}

	msg = nni_aio_get_msg(aio);
	nni_aio_set_msg(aio, NULL);
	nni_aio_set_prov_data(aio, NULL);
	if (msg == NULL || nni_msg_get_type(msg) != CMD_PUBLISH) {
		if (msg == NULL)
			log_error("Get null msg!");
		else
			log_error("Invalid msg type %d!", nni_msg_get_type(msg));
		nni_aio_set_msg(aio, msg);
		nni_aio_finish_error(aio, NNG_EINVAL);
		return;
	}

	nni_mtx_lock(&s->mtx);
	if (s->ex_node == NULL) {
		log_error("NULL s->ex_node!");
		nni_aio_set_msg(aio, msg);
		nni_aio_finish_error(aio, NNG_EINVAL);
		nni_mtx_unlock(&s->mtx);
		return;
	}

	ex_node = s->ex_node;
	exchange_do_send(ex_node, msg, aio);
	nni_mtx_unlock(&s->mtx);
	return;
}

/**
 * For exchanger, sock_recv is meant for consuming msg from MQ actively
*/
static void
exchange_sock_recv(void *arg, nni_aio *aio)
{
	int ret = 0;
	uint64_t key = 0;
	uint64_t startKey = 0;
	uint64_t endKey = 0;
	uint32_t count = 0;
	nni_msg *msg = NULL;
	nng_msg **list = NULL;
	exchange_sock_t *s = arg;

	if (nni_aio_begin(aio) != 0) {
		log_error("reuse aio in exchanging!");
		return;
	}
	nni_mtx_lock(&s->mtx);
	msg = nni_aio_get_msg(aio);
	if (msg == NULL) {
		log_error("NUll Commanding msg!");
		nni_mtx_unlock(&s->mtx);
		nni_aio_finish_error(aio, NNG_EINVAL);
		return;
	}

	nni_aio_set_prov_data(aio, NULL);
	nni_aio_set_msg(aio, NULL);

	/* A socket can be opened before its exchange/ringbus is bound. Keep all
	 * control operations from dereferencing that missing state. */
	if (s->ex_node == NULL || s->ex_node->ex == NULL ||
	    s->ex_node->ex->rb_count != 1 || s->ex_node->ex->rbs[0] == NULL) {
		nni_mtx_unlock(&s->mtx);
		nni_aio_finish_error(aio, NNG_ESTATE);
		return;
	}

	nng_time *tss = (nng_time *)nni_msg_get_proto_data(msg);
	if (tss == NULL) {
		key = nni_msg_get_timestamp(msg);

		count = 1;
		ret = exchange_client_get_msgs_by_key(s, key, count, &list);
		if (ret != 0) {
			log_warn("exchange_client_get_msgs_by_key failed!");
			nni_mtx_unlock(&s->mtx);
			nni_aio_finish_error(aio, NNG_EINVAL);
			return;
		}
	} else {
		if (tss[2] == 0) {
			/* fuzz search */
			startKey = tss[0];
			endKey = tss[1];

			ret = exchange_client_get_msgs_fuzz(s, startKey, endKey, &count, &list);
			if (ret != 0) {
				log_warn("exchange_client_get_msgs_fuzz failed!");
				nni_mtx_unlock(&s->mtx);
				nni_aio_finish_error(aio, NNG_EINVAL);
				return;
			}
		} else if (tss[2] == NNG_EXCHANGE_RECV_SNAPSHOT) {
			if (exchange_snapshot_locked(s, tss[0], tss[1], &count, &list) != 0) {
				nni_mtx_unlock(&s->mtx);
				nni_aio_finish_error(aio, NNG_EINVAL);
				return;
			}
		} else if (tss[2] == 1 || tss[2] == NNG_EXCHANGE_RECV_DRAIN_CHECKED) {
			/* clean up and return */
			/* Only one exchange with one ringBuffer now */
			nng_mtx_lock(s->ex_node->ex->rbs[0]->ring_lock);
			if (tss[2] == NNG_EXCHANGE_RECV_DRAIN_CHECKED &&
			    s->ex_node->ex->rbs[0]->size == 0) {
				nng_mtx_unlock(s->ex_node->ex->rbs[0]->ring_lock);
				nni_mtx_unlock(&s->mtx);
				nni_aio_finish_error(aio, NNG_ENOENT);
				return;
			}
			ret = ringBuffer_get_and_clean_msgs(s->ex_node->ex->rbs[0], &count, &list);
			if (ret != 0) {
				log_warn("ringBuffer_get_and_clean_msgs failed!");
				nng_mtx_unlock(s->ex_node->ex->rbs[0]->ring_lock);
				nni_mtx_unlock(&s->mtx);
				nni_aio_finish_error(aio, NNG_EINVAL);
				return;
			}
			nng_mtx_unlock(s->ex_node->ex->rbs[0]->ring_lock);
			nni_id_map_fini(&s->rbmsgmap);
		} else if (tss[2] == 2) {
			/* Change MQ fullOp to tss[1] */
			/* Only one exchange with one ringBuffer now */
			nng_mtx_lock(s->ex_node->ex->rbs[0]->ring_lock);
			ret = ringBuffer_set_fullOp(s->ex_node->ex->rbs[0], tss[1]);
			if (ret != 0) {
				log_warn("ringBuffer_fullOp failed!");
				nng_mtx_unlock(s->ex_node->ex->rbs[0]->ring_lock);
				nni_mtx_unlock(&s->mtx);
				nni_aio_finish_error(aio, NNG_EINVAL);
				return;
			}
			nng_mtx_unlock(s->ex_node->ex->rbs[0]->ring_lock);
		}
	}

	nni_aio_set_msg(aio, (void *)list);
	nni_aio_set_prov_data(aio, (void *)(uintptr_t)count);
	nni_mtx_unlock(&s->mtx);
	nni_aio_finish(aio, 0, 0);

	return;
}

static int
exchange_sock_bind_exchange(void *arg, const void *v, size_t sz, nni_opt_type t)
{
	exchange_sock_t *s = arg;
	int rv;

	NNI_ARG_UNUSED(sz);
	NNI_ARG_UNUSED(t);

	conf_exchange_node * node = *(conf_exchange_node **) v;

	char    **rbsName = NULL;
	uint32_t *rbsCap = NULL;
	uint8_t  *rbsFullOp = NULL;
	for (int i = 0; i<(int)node->rbufs_sz; ++i) {
		cvector_push_back(rbsName, node->rbufs[i]->name);
		cvector_push_back(rbsCap, node->rbufs[i]->cap);
		cvector_push_back(rbsFullOp, node->rbufs[i]->fullOp);
	}

	exchange_t *ex = NULL;
	rv = exchange_init(&ex, node->name, node->topic, node->streamType, node->chunk_size,
			rbsCap, rbsName, rbsFullOp, cvector_size(rbsName));

	cvector_free(rbsName);
	cvector_free(rbsCap);
	cvector_free(rbsFullOp);
	if (rv != 0) {
		log_error("Failed to exchange_init %d", rv);
		return rv;
	}

	/* Parquet keys are broker arrival times. Other exchanges, including
	 * BLF, still use unique application-supplied keys. */
	rv = exchange_add_ex(s, ex, node->parquet && node->parquet->enable);

	return (rv);
}

static int
exchange_sock_get_rbmsgmap(void *arg, void *v, size_t *szp, nni_opt_type t)
{
	exchange_sock_t *s = arg;
	int              rv;

	nni_mtx_lock(&s->mtx);
	rv = nni_copyout_ptr(&s->rbmsgmap, v, szp, t);
	nni_mtx_unlock(&s->mtx);
	return (rv);
}

static int
exchange_sock_start_limit_timer(void *arg, const void *v, size_t sz, nni_opt_type t)
{
	NNI_ARG_UNUSED(arg);
	NNI_ARG_UNUSED(sz);
	NNI_ARG_UNUSED(t);
	conf_exchange_node *node = *(conf_exchange_node **)v;

	nng_atomic_alloc(&query_limit);

	nni_aio_alloc(&query_reset_aio, query_reset_cb, &node->limit_frequency);

	nng_aio_finish(query_reset_aio, 0);

	return 0;
}

int
exchange_client_get_msg_by_key(void *arg, uint64_t key, nng_msg **msg)
{
	exchange_sock_t *s = arg;
	nni_id_map *rbmsgmap = &s->rbmsgmap;

	if (msg == NULL) {
		return -1;
	}

	nni_msg *tmsg = NULL;
	tmsg = nni_id_get(rbmsgmap, key);
	if (tmsg == NULL) {
		return -1;
	}

	*msg = tmsg;
	return 0;
}

int
exchange_client_get_msgs_by_key(void *arg, uint64_t key, uint32_t count, nng_msg ***list)
{
	int ret = 0;
	nni_msg *tmsg = NULL;
	exchange_sock_t *s = arg;

	nni_id_map *rbmsgmap = &s->rbmsgmap;
	tmsg = nni_id_get(rbmsgmap, key);
	if (tmsg == NULL || list == NULL) {
		log_error("tmsg is NULL or list is NULL\n");
		return -1;
	}

	if (count == 1) {
		nng_msg **newList = nng_alloc(sizeof(nng_msg *));
		if (newList == NULL) {
			log_error("Failed to allocate memory for newList\n");
			return -1;
		}

		newList[0] = tmsg;
		*list = newList;
	} else {
		/* Only one exchange with one ringBuffer now */
		ret = ringBuffer_search_msgs_by_key(s->ex_node->ex->rbs[0], key, count, list);
		if (ret != 0 || *list == NULL) {
			log_error("ringBuffer_get_msgs_by_key failed!\n");
			return -1;
		}
	}

	return 0;
}

int
exchange_client_get_msgs_fuzz(void *arg, uint64_t start, uint64_t end, uint32_t *count, nng_msg ***list)
{
	int ret = 0;
	exchange_sock_t *s = arg;

	/* Only one exchange with one ringBuffer now */
	ret = ringBuffer_search_msgs_fuzz(s->ex_node->ex->rbs[0], start, end, count, list);
	if (ret != 0 || *list == NULL) {
		return -1;
	}

	return 0;
}

void
decToHex(unsigned char decimal, char *hexadecimal)
{
	unsigned char remainder = 0;
	if (decimal > 0) {
		remainder = decimal % 16;
		if (remainder < 10) {
			hexadecimal[1] = remainder + '0';
		} else {
			hexadecimal[1] = remainder + 'a' - 10;
		}

		decimal /= 16;
		remainder = decimal % 16;
		if (remainder < 10) {
			hexadecimal[0] = remainder + '0';
		} else {
			hexadecimal[0] = remainder + 'a' - 10;
		}
	}

	return;
}

#if defined(SUPP_BLF)
static char *
get_file_bname(char *fpath)
{
	char *bname;
#ifdef _WIN32
	if ((bname = nng_alloc(strlen(fpath) + 16)) == NULL) return NULL;
	char ext[16];
	_splitpath_s(fpath,
		NULL, 0,    // Don't need drive
		NULL, 0,    // Don't need directory
		bname, strlen(fpath) + 15,  // just the filename
		ext, 15);
	strncpy(bname + strlen(bname), ext, 15);
#else
	#include <libgen.h>
	bname = basename(fpath);
#endif
	return bname;
}

static int
get_persistence_files_raw(uint32_t sz, char **fnames, char ***file_raws)
{

	int ret = 0;
	long file_size = 0L;
	FILE *fp = NULL;
	char *payload = NULL;

	if (file_raws == NULL || fnames == NULL || sz == 0) {
		return -1;
	}

	*file_raws = nng_alloc(sz * sizeof(char *));
	if (*file_raws == NULL) {
		log_warn("Failed to allocate memory for file payload\n");
		return -1;
	}

	for (uint32_t i = 0; i < sz; i++) {
		fp = fopen(fnames[i], "rb");
		if (fp == NULL) {
			log_warn("Failed to open file\n");
			nng_free(*file_raws, sz * sizeof(char *));
			return -1;
		}
		fseek(fp, 0L, SEEK_END);
		file_size = ftell(fp);
		rewind(fp);

		payload = (char *)nng_alloc(file_size);
		if (payload == NULL) {
			log_warn("Failed to allocate memory for file payload\n");
			nng_free(*file_raws, sz * sizeof(char *));
			return -1;
		}

		ret = fread(payload, 1, file_size, fp);
		if (ret <= 0) {
			log_warn("Failed to read file\n");
			nng_free(payload, file_size);
			return -1;
		}
		fclose(fp);

		(*file_raws)[i] = nng_alloc(file_size * 2 + 1 + 1);
		if ((*file_raws)[i] == NULL) {
			log_warn("Failed to allocate memory for file payload\n");
			nng_free(payload, file_size);
			return -1;
		}
		(*file_raws)[i][file_size * 2 + 1] = '\0';

		for (int j = 0; j < file_size; ++j) {
			char hex[2];
			hex[0] = '0';
			hex[1] = '0';

			decToHex(payload[j] & 0xff, hex);

			(*file_raws)[i][j * 2] = hex[0];
			(*file_raws)[i][j * 2 + 1] = hex[1];
		}
		nng_free(payload, file_size);
	}

	return 0;
}

#if defined(SUPP_BLF)
static int
get_persistence_files(uint32_t sz, char **fnames, cJSON *obj)
{
	int ret;

	log_info("Ask MQ persistence and found.");
	const char ** filenames = nng_alloc(sizeof(char *) * sz);
	for (uint32_t i = 0; i < sz; ++i) {
		filenames[i] = get_file_bname((char *)fnames[i]);
	}

	cJSON *files_obj = cJSON_CreateStringArray((const char * const *)fnames, sz);
	cJSON_AddItemToObject(obj, "files", files_obj);
	if (!files_obj) {
		return -1;
	}

	cJSON *filenames_obj = cJSON_CreateStringArray(filenames, sz);
	if (!filenames_obj) {
		return -1;
	}
	cJSON_AddItemToObject(obj, "filenames", filenames_obj);

	char **file_raws = NULL;
	ret = get_persistence_files_raw(sz, fnames, &file_raws);
	if (ret != 0) {
		return -1;
	}

	cJSON *fileraws_obj = cJSON_CreateStringArray((const char * const *)file_raws, sz);
	if (!fileraws_obj) {
		return -1;
	}
	cJSON_AddItemToObject(obj, "fileraws", fileraws_obj);

	nng_free(filenames, sizeof(char *) * sz);

	for (int i = 0; i<(int)sz; ++i) {
		nng_free((void *)fnames[i], 0);
		nng_free(file_raws[i], 0);
	}

	nng_free(file_raws, sizeof(char *) * sz);
	nng_free(fnames, sz);

	return 0;
}
#endif
#endif

#ifdef SUPP_PARQUET
static int
dump_file_result_cat(char **msgList, int *msgLen, uint32_t count, cJSON *obj)
{
	uint32_t sz = 0;
	uint32_t pos = 0;

	if (msgList == NULL || msgLen == NULL || count == 0) {
		return -1;
	}

	for (uint32_t i = 0; i < count; i++) {
		sz += msgLen[i];
	}

	char **mqdata = nng_alloc(sizeof(char *) * count);
	memset(mqdata, 0, sizeof(char *) * count);
	for (uint32_t i = 0; i < count; i++) {
		if (sz >= pos + msgLen[i]) {
			mqdata[i] = nng_alloc(msgLen[i] * 2 + 1);
			memset(mqdata[i], '\0', msgLen[i] * 2 + 1);
			if (mqdata[i] == NULL) {
				log_warn("Failed to allocate memory for file payload\n");
				return -1;
			}
			for (int j = 0; j < msgLen[i]; ++j) {
				char *tmpch = (char *)msgList[i];
				char hex[2];
				hex[0] = '0';
				hex[1] = '0';

				decToHex(tmpch[j] & 0xff, hex);

				mqdata[i][j * 2] = hex[0];
				mqdata[i][j * 2 + 1] = hex[1];
			}
		} else {
			log_error("buffer overflow!");
			return -1;
		}
		pos += msgLen[i];
	}

	cJSON *files_obj = cJSON_CreateStringArray((const char * const*)mqdata, count);
	if (!files_obj) {
		return -1;
	}
	cJSON_AddItemToObject(obj, "file", files_obj);

	for (uint32_t i = 0; i < count; ++i) {
		nng_free(mqdata[i], 0);
	}
	nng_free(mqdata, sizeof(char *) * count);

	return 0;
}
#endif

#ifdef SUPP_PARQUET
static inline int find_keys_in_file(ringBuffer_t *rb, uint64_t *keys, uint32_t count, cJSON *obj)
{
	int ret = 0;
	int msgCount = 0;
	int *msgLen = NULL;
	char **msgs = NULL;

	/* Only one exchange with one ringBuffer now */
	msgCount = ringBuffer_get_msgs_from_file_by_keys(rb, keys, count, (void ***)&msgs, &msgLen);
	if (msgCount <= 0 || msgs == NULL || msgLen == NULL) {
		log_error("not found msgs in file!");
	} else {
		ret = dump_file_result_cat(msgs, msgLen, msgCount, obj);

		for(int i = 0; i < msgCount; ++i) {
			nng_free(msgs[i], 0);
		}
		nng_free(msgs, sizeof(char *) * msgCount);
		nng_free(msgLen, sizeof(int) * msgCount);

		if (ret != 0) {
			log_error("dump_file_result_cat failed!");
			return -1;
		}
	}

	return 0;
}
#endif

static int
exchange_pipe_init(void *arg, nni_pipe *pipe, void *s)
{
	NNI_ARG_UNUSED(arg);
	NNI_ARG_UNUSED(pipe);
	NNI_ARG_UNUSED(s);
	return (0);
}

static int
exchange_pipe_start(void *arg)
{
	NNI_ARG_UNUSED(arg);
	return 0;
//	exchange_pipe_t *p = arg;
//	exchange_sock_t *s = p->sock;

	// might be useful in MQ switching
	// if (nni_pipe_peer(p->pipe) != NNI_PROTO_EXCHANGE_V0) {
	// 	// Peer protocol mismatch.
	// 	return (NNG_EPROTO);
	// }
	// int rv = nni_id_set(&s->pipes, nni_pipe_id(p->pipe), p);
	return (0);
}

static void
exchange_pipe_stop(void *arg)
{
	NNI_ARG_UNUSED(arg);
	return;
}

static int
exchange_pipe_close(void *arg)
{
	NNI_ARG_UNUSED(arg);
	return (0);
}

static void
exchange_pipe_fini(void *arg)
{
	NNI_ARG_UNUSED(arg);
	return;
}

static nni_proto_pipe_ops exchange_pipe_ops = {
	.pipe_size  = sizeof(exchange_pipe_t),
	.pipe_init  = exchange_pipe_init,
	.pipe_fini  = exchange_pipe_fini,
	.pipe_start = exchange_pipe_start,
	.pipe_close = exchange_pipe_close,
	.pipe_stop  = exchange_pipe_stop,
};

static nni_proto_ctx_ops exchange_ctx_ops = {
	.ctx_size    = 0,
	.ctx_init    = NULL,
	.ctx_fini    = NULL,
	.ctx_recv    = NULL,
	.ctx_send    = NULL,
	.ctx_options = NULL,
};

static nni_option exchange_sock_options[] = {
	{
	    .o_name = NNG_OPT_EXCHANGE_BIND,
	    .o_set  = exchange_sock_bind_exchange,
	},
	{
		.o_name = NNG_OPT_EXCHANGE_GET_RBMSGMAP,
		.o_get  = exchange_sock_get_rbmsgmap,
	},
	{
		.o_name = NNG_OPT_EXCHANGE_START_LIMIT_TIMER,
		.o_set  = exchange_sock_start_limit_timer,
	},
	{
	    .o_name = NULL,
	},
};

static nni_proto_sock_ops exchange_sock_ops = {
	.sock_size    = sizeof(exchange_sock_t),
	.sock_init    = exchange_sock_init,
	.sock_fini    = exchange_sock_fini,
	.sock_open    = exchange_sock_open,
	.sock_close   = exchange_sock_close,
	.sock_options = exchange_sock_options,
	.sock_send    = exchange_sock_send,
	.sock_recv    = exchange_sock_recv,
};

static nni_proto exchange_proto = {
	.proto_version  = NNI_PROTOCOL_VERSION,
	// necessary for compatbility with req of NNG-SP 
	.proto_self     = { NNG_REP0_SELF, NNG_REP0_SELF_NAME },
	.proto_peer     = { NNG_REP0_PEER, NNG_REP0_PEER_NAME },
	.proto_flags    = NNI_PROTO_FLAG_SNDRCV,
	.proto_sock_ops = &exchange_sock_ops,
	.proto_pipe_ops = &exchange_pipe_ops,
	.proto_ctx_ops  = &exchange_ctx_ops,
};

// init pair0_sock inside of exchange_sock, only allowed being called once at init
static void
exchange_sock_setsock(void *arg, void *data)
{
	exchange_sock_t *s = arg;
	s->pair0_sock      = data;
	// to start first recv
	nng_recv_aio(*s->pair0_sock, &s->query_aio);
	log_info("start to recv\n");
}

int
nng_exchange_client_open(nng_socket *sock)
{
	return (nni_proto_mqtt_open(sock, &exchange_proto, exchange_sock_setsock));
}
