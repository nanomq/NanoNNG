#include <arrow/io/file.h>
#include <arrow/util/key_value_metadata.h>
#include <parquet/stream_reader.h>
#include <parquet/stream_writer.h>

// Select Arrow encryption key API.
// Default 14: std::string keys + FileDecryptionProperties::DeepClone().
// SecureString APIs landed in Arrow 22.0.0 (GH-31603 / #46017); set
// NNG_ARROW_VERSION_MAJOR>=22 (CMake -DNNG_ARROW_VERSION_MAJOR=22).
#ifndef NNG_ARROW_VERSION_MAJOR
#define NNG_ARROW_VERSION_MAJOR 14
#endif
#if NNG_ARROW_VERSION_MAJOR >= 22
#include <arrow/util/secure_string.h>
#endif

#include "nng/supplemental/nanolib/log.h"
#include "nng/supplemental/nanolib/md5.h"
#include "nng/supplemental/nanolib/parquet.h"
#include "nng/supplemental/nanolib/queue.h"
#include "nng/exchange/stream/stream.h"
#include "parquet_file_manager.h"
#include "someip_parquet.h"
#include "someip_archive_reader.hpp"
#include <assert.h>
#include <atomic>
#include <dirent.h>
#include <fstream>
#if defined(__linux__) && defined(__GLIBC__)
#include <malloc.h>
#endif
#include <inttypes.h>
#include <cstdint>
#include <cstddef>
#include <iostream>
#include <new>
#include <string>
#include <errno.h>
#include <sys/stat.h>
#include <thread>
#include <ctime>
#include <vector>
#include <dirent.h>
#include <regex.h>

using namespace std;
using parquet::ConvertedType;
using parquet::Encoding;
using parquet::Repetition;
using parquet::Type;
using parquet::schema::GroupNode;
using parquet::schema::PrimitiveNode;
#define PARQUET_END 1024

struct SchemaColumn {
	char                             *name;
	shared_ptr<parquet::ColumnReader> reader;
};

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
	/* When true, payload->data points into caller msgs; do not nng_free it. */
	bool payload_borrowed;
	/* When true, ts aliases caller memory; do not free it. */
	bool ts_borrowed;
	/* When true, schema strings and array are caller-owned; do not free. */
	bool schema_borrowed;
	/* When true, packet structs are one contiguous block per column. */
	bool packets_contiguous;
	/* Owned five-column SOME/IP storage; NULL for legacy data. */
	void *someip_data;
};

/* stream_encode() exposes this object through stream_data_out. Keep
 * ownership flags in that public view as well as the column metadata. */
#define CHECK_STREAM_OUTPUT_FIELD(field)                                      \
	static_assert(offsetof(parquet_data, field) ==                          \
	        offsetof(struct stream_data_out, field),                       \
	    "stream_data_out/parquet_data layout mismatch: " #field)
static_assert(sizeof(parquet_data) == sizeof(struct stream_data_out),
    "stream_data_out/parquet_data size mismatch");
CHECK_STREAM_OUTPUT_FIELD(col_len);
CHECK_STREAM_OUTPUT_FIELD(row_len);
CHECK_STREAM_OUTPUT_FIELD(ts);
CHECK_STREAM_OUTPUT_FIELD(schema);
CHECK_STREAM_OUTPUT_FIELD(payload_arr);
CHECK_STREAM_OUTPUT_FIELD(payload_borrowed);
CHECK_STREAM_OUTPUT_FIELD(ts_borrowed);
CHECK_STREAM_OUTPUT_FIELD(schema_borrowed);
CHECK_STREAM_OUTPUT_FIELD(packets_contiguous);
CHECK_STREAM_OUTPUT_FIELD(someip_data);
#undef CHECK_STREAM_OUTPUT_FIELD


#define DO_IT_IF_NOT_NULL(func, arg1, arg2) \
	if (arg1) {                         \
		func(arg1, arg2);           \
	}

#define FREE_IF_NOT_NULL(free, size) DO_IT_IF_NOT_NULL(nng_free, free, size)

#define _Atomic(X) std::atomic<X>
atomic_bool is_available = false;
#define WAIT_FOR_AVAILABLE    \
	while (!is_available) \
		nng_msleep(10);

#define UINT64_MAX_DIGITS 20

#if NNG_ARROW_VERSION_MAJOR >= 22
static arrow::util::SecureString
parquet_make_secure_string(const char *key)
{
	std::string key_str(key);
	return arrow::util::SecureString(std::move(key_str));
}

class UniformKeyRetriever : public parquet::DecryptionKeyRetriever {
	arrow::util::SecureString key_;

public:
	explicit UniformKeyRetriever(const char *key)
	    : key_(parquet_make_secure_string(key))
	{
	}
	arrow::util::SecureString
	GetKey(const std::string &) override
	{
		return key_;
	}
};
#else
class UniformKeyRetriever : public parquet::DecryptionKeyRetriever {
	std::string key_;

public:
	explicit UniformKeyRetriever(const std::string &key) : key_(key) {}
	std::string
	GetKey(const std::string &) override
	{
		return key_;
	}
};
#endif

parquet_file_manager file_manager;
CircularQueue        parquet_queue;
pthread_mutex_t      parquet_queue_mutex     = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t       parquet_queue_not_empty = PTHREAD_COND_INITIALIZER;

static bool parquet_resolve_and_set_decryption_properties(
	parquet::ReaderProperties &reader_properties, conf_parquet *conf,
	const char *filename);

static char *
get_file_name(conf_parquet
 *conf, uint64_t key_start, uint64_t key_end)
{
	char *file_name = NULL;
	char *dir       = conf->dir;
	char *prefix    = conf->file_name_prefix;

	size_t prefix_len = prefix != NULL ? strlen(prefix) : 0;

	file_name = (char *) malloc(prefix_len + strlen(dir) +
	    UINT64_MAX_DIGITS + UINT64_MAX_DIGITS + 16);
	if (file_name == NULL) {
		log_error("Failed to allocate memory for file name.");
		return NULL;
	}


	sprintf(file_name, "%s/%s-%" PRIu64 "~%" PRIu64 ".parquet", dir,
	    prefix, key_start, key_end);
	return file_name;
}

string
gen_random(const int len)
{
	static const char alphanum[] = "0123456789"
	                               "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	                               "abcdefghijklmnopqrstuvwxyz";
	string       tmp_s;
	tmp_s.reserve(len);

	for (int i = 0; i < len; ++i) {
		tmp_s += alphanum[rand() % (sizeof(alphanum) - 1)];
	}
	return tmp_s;
}

static bool
parquet_ensure_dir(const char *dir)
{
	struct stat st;
	if (dir == NULL || dir[0] == '\0') {
		return false;
	}
	if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) {
		return true;
	}
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		log_error("Failed to create directory %s, errno: %d", dir,
		    errno);
		return false;
	}
	if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) {
		return true;
	}
	log_error("Directory %s is not available after create", dir);
	return false;
}

static char *
get_random_file_name(conf_parquet *conf, char *prefix, uint64_t key_start,
    uint64_t key_end)
{
	char       *file_name = NULL;
	const char *dir       = "/tmp";

	if (conf != NULL && conf->tmp_dir != NULL && conf->tmp_dir[0] != '\0') {
		dir = conf->tmp_dir;
	}
	if (!parquet_ensure_dir(dir)) {
		log_error("Abort temp parquet filename: cannot use dir %s",
		    dir);
		return NULL;
	}

	file_name = (char *) malloc(strlen(prefix) + strlen(dir) +
	    UINT64_MAX_DIGITS + UINT64_MAX_DIGITS + 16);
	if (file_name == NULL) {
		log_error("Failed to allocate memory for file name.");
		return NULL;
	}

	sprintf(file_name, "%s/%s-%" PRIu64 "~%" PRIu64 ".parquet", dir,
	    prefix, key_start, key_end);
	log_debug("file_name: %s", file_name);
	log_error("file_name: ***");
	return file_name;
}

static shared_ptr<GroupNode>
setup_schema(char **schema, uint32_t schema_col)
{
	parquet::schema::NodeVector fields;
	if (NULL == schema[0]) {
		log_error("Schema value is NULL!");
		return NULL;
	}
	// Set ts column
	fields.push_back(
	    PrimitiveNode::Make(schema[0], parquet::Repetition::REQUIRED,
	        parquet::Type::INT64, parquet::ConvertedType::UINT_64));

	// Set data column(like canid+busid or raw data...)
	for (uint32_t i = 1; i < schema_col; i++) {
		if (NULL == schema[i]) {
			log_error("Schema value is NULL!");
			return NULL;
		}
		fields.push_back(
		    PrimitiveNode::Make(schema[i], Repetition::OPTIONAL,
		        Type::BYTE_ARRAY, ConvertedType::NONE));
	}

	return static_pointer_cast<GroupNode>(
	    GroupNode::Make("schema", Repetition::REQUIRED, fields));
}

parquet_file_range *
parquet_file_range_alloc(uint32_t start_idx, uint32_t end_idx, char *filename)
{
	parquet_file_range *range = new parquet_file_range;
	range->start_idx          = start_idx;
	range->end_idx            = end_idx;
	range->filename           = nng_strdup(filename);
	return range;
}

void
parquet_file_range_free(parquet_file_range *range)
{
	if (range) {
		FREE_IF_NOT_NULL(range->filename, strlen(range->filename));
		delete range;
	}
}

parquet_data *
parquet_data_alloc(char **schema, parquet_data_packet ***payload_arr,
    uint64_t *ts, uint32_t col_len, uint32_t row_len)
{
	if (payload_arr == NULL || schema == NULL || col_len == 0 ||
	    row_len == 0) {
		log_error("payload || schema should not be NULL, col || row "
		          "len should't == 0");
	}
	parquet_data *data = new (std::nothrow) parquet_data;
	if (data == NULL) {
		return NULL; // Memory allocation failed
	}
	data->ts               = ts;
	data->col_len          = col_len + 1;
	data->row_len          = row_len;
	data->schema           = schema;
	data->payload_arr      = payload_arr;
	data->payload_borrowed = false;
	data->ts_borrowed      = false;
	data->schema_borrowed  = false;
	data->packets_contiguous = false;
	data->someip_data = NULL;
	return data;
}

parquet_data *
parquet_data_alloc_someip(someip_batch *batch)
{
	if (batch == NULL) return NULL;
	parquet_data *data = new (std::nothrow) parquet_data();
	if (data == NULL) return NULL;
	data->col_len = 5;
	data->row_len = batch->rows;
	data->ts = batch->batch_index;
	data->schema = someip_batch_schema(batch);
	data->ts_borrowed = true;
	data->schema_borrowed = true;
	data->someip_data = batch;
	return data;
}

void
parquet_data_payloads_borrowed(parquet_data *data)
{
	if (data != NULL) {
		data->payload_borrowed = true;
	}
}

void
parquet_data_ts_borrowed(parquet_data *data)
{
	if (data != NULL) {
		data->ts_borrowed = true;
	}
}

void
parquet_data_schema_borrowed(parquet_data *data)
{
	if (data != NULL) {
		data->schema_borrowed = true;
	}
}

void
parquet_data_packets_contiguous(parquet_data *data)
{
	if (data != NULL) {
		data->packets_contiguous = true;
	}
}

void
parquet_data_free(parquet_data *data)
{
	if (data == NULL) return;
	if (data->someip_data != NULL) {
		someip_batch_free(data->someip_data);
		delete data;
		return;
	}
	for (uint32_t c = 0; data->payload_arr && c + 1 < data->col_len; c++) {
		parquet_data_packet **column = data->payload_arr[c];
		if (column == NULL) continue;
		/* Packet layout and payload ownership are independent. */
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
			if (data->schema[c] != NULL) {
				nng_free(data->schema[c], strlen(data->schema[c]) + 1);
			}
		}
		nng_free(data->schema, data->col_len * sizeof(*data->schema));
	}
	if (!data->ts_borrowed) {
		nng_free(data->ts, data->row_len * sizeof(*data->ts));
	}
	if (data->payload_arr != NULL) {
		nng_free(data->payload_arr,
		    (data->col_len - 1) * sizeof(*data->payload_arr));
	}
	delete data;
}

parquet_object *
parquet_object_alloc(parquet_data *data, parquet_type type, nng_aio *aio,
    void *aio_arg, char *topic)
{
	parquet_object *elem = new (std::nothrow) parquet_object;
	if (elem == NULL) {
		return NULL;
	}
	parquet_file_ranges *ranges = new (std::nothrow) parquet_file_ranges;
	if (ranges == NULL) {
		/* Allocation failure does not transfer ownership of data. */
		delete elem;
		return NULL;
	}
	elem->data           = data;
	elem->type           = type;
	elem->aio            = aio;
	elem->aio_arg        = aio_arg;
	elem->topic          = topic;
	elem->rv             = 0;
	elem->ranges        = ranges;
	elem->ranges->range = NULL;
	elem->ranges->start = 0;
	elem->ranges->size  = 0;
	return elem;
}

void
parquet_object_free(parquet_object *elem)
{
	if (elem) {
		if (elem->data) {
			parquet_data_free(elem->data);
		}
		if (elem->aio != NULL) {
			nng_aio_set_prov_data(elem->aio, elem->aio_arg);
			nng_aio_set_output(elem->aio, 1, elem->ranges);
			nng_aio_finish_sync(elem->aio, elem->rv);
		}

		for (int i = 0; i < elem->ranges->size; i++) {
			parquet_file_range_free(elem->ranges->range[i]);
		}
		free(elem->ranges->range);
		delete elem->ranges;
		delete elem;
	}
}

int
parquet_write_batch_async(parquet_object *elem)
{
	conf_parquet *conf = file_manager.fetch_conf(elem->topic);
	if (conf == NULL || !conf->enable) {
		log_debug("Parquet %s is not ready or not launch!", elem->topic);
		log_error("Parquet *** is not ready or not launch!");
		return -1;
	}

	log_debug("WAIT_FOR_AVAILABLE");
	WAIT_FOR_AVAILABLE
	log_debug("WAIT_FOR parquet_queue_mutex");
	pthread_mutex_lock(&parquet_queue_mutex);
	if (IS_EMPTY(parquet_queue)) {
		pthread_cond_broadcast(&parquet_queue_not_empty);
		log_debug("broadcast signal!");
	}
	ENQUEUE(parquet_queue, elem);
	log_debug("enqueue element.");

	pthread_mutex_unlock(&parquet_queue_mutex);

	return 0;
}

int
parquet_write_batch_tmp_async(parquet_object *elem)
{
	conf_parquet *conf = file_manager.fetch_conf(elem->topic);
	if (conf == NULL || !conf->enable) {
		log_debug("Parquet %s is not ready or not launch!", elem->topic);
		log_error("Parquet *** is not ready or not launch!");
		return -1;
	}

	elem->type = WRITE_TEMP_RAW;
	log_debug("WAIT_FOR_AVAILABLE");
	WAIT_FOR_AVAILABLE
	log_debug("WAIT_FOR parquet_queue_mutex");
	pthread_mutex_lock(&parquet_queue_mutex);
	if (IS_EMPTY(parquet_queue)) {
		pthread_cond_broadcast(&parquet_queue_not_empty);
	}
	ENQUEUE(parquet_queue, elem);
	log_debug("enqueue element.");

	pthread_mutex_unlock(&parquet_queue_mutex);

	return 0;
}

shared_ptr<parquet::FileEncryptionProperties>
parquet_set_encryption(char **schema_arr, uint32_t schema_len, conf_parquet *conf)
{
	shared_ptr<parquet::FileEncryptionProperties> encryption_configurations;

	// Encrypt all columns with a same key. left footer plain (uniform encryption)
	std::map<std::string, std::shared_ptr<parquet::ColumnEncryptionProperties>>
		column_encryption_map;

	for (int i = 0; i < (int) schema_len; ++i) {
		const char *col_name = schema_arr[i];
		parquet::ColumnEncryptionProperties::Builder col_builder(
		    col_name);
#if NNG_ARROW_VERSION_MAJOR >= 22
		col_builder.key(parquet_make_secure_string(conf->encryption.key))
		    ->key_metadata("col_key_metadata");
#else
		col_builder.key(conf->encryption.key)
		    ->key_metadata("col_key_metadata");
#endif
		column_encryption_map[col_name] = col_builder.build();
	}

#if NNG_ARROW_VERSION_MAJOR >= 22
	parquet::FileEncryptionProperties::Builder file_encryption_builder(
	    parquet_make_secure_string(conf->encryption.key));
#else
	parquet::FileEncryptionProperties::Builder file_encryption_builder(
	    conf->encryption.key);
#endif
	auto *enc_builder =
	    file_encryption_builder
	        .footer_key_metadata(conf->encryption.key_id)
	        ->encrypted_columns(column_encryption_map)
	        ->algorithm(static_cast<parquet::ParquetCipher::type>(
	            conf->encryption.type));
	if (conf->encryption.plaintext_footer) {
		enc_builder->set_plaintext_footer();
	}
	encryption_configurations = enc_builder->build();

	return encryption_configurations;
}

void
update_parquet_file_ranges(
    conf_parquet *conf, parquet_object *elem, parquet_file_range *range)
{
	if (conf->file_count == 0) {
		// No file count limit configured, free the range and return
		parquet_file_range_free(range);
		return;
	}
	if (elem->ranges->size < (int) conf->file_count) {
		elem->ranges->range =
		    (parquet_file_range **) realloc(elem->ranges->range,
		        sizeof(parquet_file_range *) * (++elem->ranges->size));
		elem->ranges->range[elem->ranges->size - 1] = range;
	} else {
		// Free old ranges and insert new ranges
		// update start index
		parquet_file_range_free(
		    elem->ranges->range[elem->ranges->start]);
		elem->ranges->range[elem->ranges->start] = range;
		elem->ranges->start++;
		elem->ranges->start %= elem->ranges->size;
	}
}

std::string
compute_and_rename_file_withMD5_CXX(const std::string &filename,
    const conf_parquet *conf, const std::string &topic)
{
	char md5_buffer[MD5_LEN + 1] = { 0 };
	log_debug("Computing MD5...");

	// Step 1: Compute MD5 checksum of the file
	if (ComputeFileMD5(filename.c_str(), md5_buffer) != 0) {
		log_error("Failed to calculate md5sum");
		if (remove(filename.c_str()) != 0) {
			log_error("Failed to remove file *** errno: %d", errno);
			log_debug("Failed to remove file %s errno: %d",
			    filename.c_str(), errno);
		}
		return {};
	}

	// Step 2: Extract timestamp substring from the original filename
	if (conf == NULL || conf->dir == NULL ||
	    conf->file_name_prefix == NULL) {
		log_error("Invalid parquet conf for rename, keep file ***");
		log_debug("Invalid parquet conf for rename, keep file %s",
		    filename.c_str());
		return {};
	}
	std::string prefix =
	    std::string(conf->dir) + "/" + conf->file_name_prefix;
	size_t ts_start_pos =
	    prefix.size() + 1; // assumes an extra separator ("/" or "_")
	size_t ts_end_pos = filename.rfind('.');
	if (ts_end_pos == std::string::npos || ts_end_pos <= ts_start_pos) {
		log_debug("Invalid filename format: %s", filename.c_str());
		log_error("Invalid filename format: ***");
		if (remove(filename.c_str()) != 0) {
			log_error("Failed to remove file *** errno: %d", errno);
			log_debug("Failed to remove file %s errno: %d",
			    filename.c_str(), errno);
		}

		return {};
	}
	std::string timestamp =
	    filename.substr(ts_start_pos, ts_end_pos - ts_start_pos);

	// Step 3: Get queue index for the topic
	uint32_t    index  = file_manager.get_queue_index(topic);
	std::string sindex = std::to_string(index);

	auto        node = file_manager.fetch_conf(topic);
	const char *name = NULL;
	if (node != NULL && node->name != NULL) {
		name = node->name;
	} else if (conf->name != NULL) {
		name = conf->name;
	}
	if (name == NULL) {
		log_error("parquet name is null, skip rename and keep file ***");
		log_debug("parquet name is null, skip rename and keep file %s",
		    filename.c_str());
		return {};
	}

	// Step 4: Build new filename:
	// <dir+prefix>_<name>-<timestamp>_<index>_<md5>.parquet
	std::string new_name = prefix + "_" + name + "-" + timestamp + "_" +
	    sindex + "_" + md5_buffer + ".parquet";

	// Step 5: Rename the file to the new name
	log_debug(
	    "Trying to rename %s to %s", filename.c_str(), new_name.c_str());
	log_info("Trying to rename file *** to ***");
	if (rename(filename.c_str(), new_name.c_str()) != 0) {
		log_debug("Failed to rename file %s to %s errno: %d",
		    filename.c_str(), new_name.c_str(), errno);
		log_error("Failed to rename file *** to *** errno: %d", errno);
		if (remove(filename.c_str()) != 0) {
			log_error("Failed to remove file *** errno: %d", errno);
			log_debug("Failed to remove file %s errno: %d",
			    filename.c_str(), errno);
		}
		return {};
	}

	return new_name;
}

char *
compute_and_rename_file_withMD5(
    const char *filename, const conf_parquet *conf, const char *topic)
{
	std::string result =
	    compute_and_rename_file_withMD5_CXX(filename, conf, topic);
	if (filename) {
		free((void *) filename); // Free the original filename as it's no longer needed
	}
	if (result.empty()) {
		return NULL;
	}

	char *out = (char *) malloc(result.size() + 1);
	if (out)
		strcpy(out, result.c_str());
	return out;
}

static const char *
parquet_cipher_to_str(conf_parquet *conf)
{
	if (conf == NULL || conf->encryption.enable == false) {
		return "NONE";
	}
	switch (conf->encryption.type) {
	case AES_GCM_V1:
		return "AES_GCM_V1";
	case AES_GCM_CTR_V1:
		return "AES_GCM_CTR_V1";
	default:
		return "UNKNOWN";
	}
}

static shared_ptr<arrow::KeyValueMetadata>
parquet_build_nmq_metadata(
    conf_parquet *conf, const char *topic, parquet_type write_type)
{
	shared_ptr<arrow::KeyValueMetadata> kv =
	    make_shared<arrow::KeyValueMetadata>();
	static std::atomic<uint64_t> raw_stream_number { 0 };

	const char *topic_value =
	    topic != NULL ? topic : (conf && conf->name ? conf->name : "");
	const char *key_id =
	    (conf && conf->encryption.key_id) ? conf->encryption.key_id : "";
	const char *wrap_alg    = (conf && conf->encryption.enable)
	    ? PARQUET_WRAP_ALG_NMQ_CONF_CIPHER_AES_GCM_BASE64
	    : "NONE";
	const char *wrapped_key = "";
	if (conf && conf->encryption.enable && conf->encryption.key_cipher) {
		wrapped_key = conf->encryption.key_cipher;
	}

	kv->Append("nmq.meta.version", "1");
	kv->Append("nmq.topic", topic_value);
	kv->Append("nmq.enc.cipher", parquet_cipher_to_str(conf));
	kv->Append("nmq.key.id", key_id);
	kv->Append("nmq.key.wrap_alg", wrap_alg);
	kv->Append("nmq.key.wrapped", wrapped_key);

	kv->Append("nmq.created_by", "NanoMQ");
	kv->Append("nmq.created_at", std::to_string((long long) time(NULL)));

	// Backward compatibility: keep legacy self-increment key for raw stream parquet.
	if (write_type == WRITE_SOMEIP_ARCHIVE) {
		kv->Append(someip_archive::extra_key, someip_archive::sparse_tag);
	}
	if (write_type == WRITE_RAW || write_type == WRITE_TEMP_RAW ||
	    write_type == WRITE_SOMEIP_ARCHIVE) {
		kv->Append(
		    "number", std::to_string(raw_stream_number.fetch_add(1)));
	}
	return kv;
}

int
parquet_write_core(conf_parquet *conf, char *filename,
    shared_ptr<GroupNode> schema, parquet_data *data, const char *topic,
    parquet_type write_type)
{

	char                 **schema_arr  = data->schema;
	uint32_t               col_len     = data->col_len;
	uint32_t               row_len     = data->row_len;
	uint64_t              *ts_arr      = data->ts;
	parquet_data_packet ***payload_arr = data->payload_arr;

	bool opened = false;
	string exception_msg = "";
	try {

		// Validate before opening the file. If any row is not a full
		// batch, keep every row in its original, unmarked raw format.
		char ts_col[] = "ts", data_col[] = "data", extra_col[] = "extra";
		char *archive_schema[] = { ts_col, data_col, extra_col };
		std::unique_ptr<someip_archive::SplitCodec> archive;
		if (write_type == WRITE_SOMEIP_ARCHIVE) {
			if (col_len != 2 || !payload_arr || !payload_arr[0] || data->someip_data)
				return -1;
			for (uint32_t r = 0; r < row_len; ++r) {
				auto *p = payload_arr[0][r];
				if (!p || !someip_archive::valid(p->data, p->size)) {
					log_warn("Invalid full SOME/IP batch at row %u, saving raw file", r);
					write_type = WRITE_RAW;
					break;
				}
			}
			if (write_type == WRITE_SOMEIP_ARCHIVE) {
				archive = std::make_unique<someip_archive::SplitCodec>();
				schema_arr = archive_schema;
				col_len = 3;
				schema = setup_schema(schema_arr, col_len);
			}
		}
		parquet::WriterProperties::Builder builder;
		log_debug("init builder");
		builder.created_by("NanoMQ")
		    ->version(parquet::ParquetVersion::PARQUET_2_6)
		    ->data_page_version(parquet::ParquetDataPageVersion::V2)
		    ->encoding(parquet::Encoding::PLAIN)
		    ->encoding(schema_arr[0], Encoding::DELTA_BINARY_PACKED)
		    ->compression(static_cast<arrow::Compression::type>(
		        conf->comp_type));
		if (conf->dictionary) {
			builder.enable_dictionary();
		} else {
			builder.disable_dictionary();
		}
		if (conf->compression_level > 0 &&
		    (conf->comp_type == GZIP || conf->comp_type == BROTLI ||
		        conf->comp_type == ZSTD)) {
			builder.compression_level(conf->compression_level);
		} else if (conf->compression_level > 0) {
			log_warn("compression_level is ignored for current "
			         "compress type");
		}
		if (conf->data_page_size > 0) {
			if (conf->data_page_size >
			    (uint64_t) INT64_MAX) {
				log_warn("data_page_size %" PRIu64
				         " exceeds INT64_MAX, ignored",
				    conf->data_page_size);
			} else {
				builder.data_pagesize(
				    (int64_t) conf->data_page_size);
			}
		}
		if (conf->dictionary_page_size > 0) {
			if (conf->dictionary_page_size >
			    (uint64_t) INT64_MAX) {
				log_warn("dictionary_page_size %" PRIu64
				         " exceeds INT64_MAX, ignored",
				    conf->dictionary_page_size);
			} else {
				builder.dictionary_pagesize_limit(
				    (int64_t) conf->dictionary_page_size);
			}
		}
		if (conf->write_batch_size > 0) {
			builder.write_batch_size(
			    (int64_t) conf->write_batch_size);
		}
		if (conf->enable_statistics) {
			builder.enable_statistics();
		} else {
			builder.disable_statistics();
		}
		if (conf->enable_page_checksum) {
			builder.enable_page_checksum();
		} else {
			builder.disable_page_checksum();
		}
		log_debug("check encry");
		if (conf->encryption.enable) {
			shared_ptr<parquet::FileEncryptionProperties>
			    encryption_configurations;
			encryption_configurations =
			    parquet_set_encryption(schema_arr, col_len, conf);
			builder.encryption(encryption_configurations);
		}

		if (data->someip_data != NULL) {
			auto batch = static_cast<someip_batch *>(data->someip_data);
			if (someip_batch_validate(batch) != 0) return -1;
			someip_parquet_encoding(builder, batch);
		}

		shared_ptr<parquet::WriterProperties> props = builder.build();
		using FileClass = arrow::io::FileOutputStream;
		shared_ptr<FileClass> out_file;
		PARQUET_ASSIGN_OR_THROW(out_file, FileClass::Open(filename));
		opened = true;
		shared_ptr<arrow::KeyValueMetadata> key_value_metadata =
		    parquet_build_nmq_metadata(conf, topic, write_type);
		if (data->someip_data != NULL) {
			auto batch = static_cast<someip_batch *>(data->someip_data);
			if (batch->version != 0) {
				key_value_metadata->Append("nmq.codec.metadata", batch->manifest);
			}
		}
		shared_ptr<parquet::ParquetFileWriter> file_writer;
		if (data->someip_data != NULL) {
			file_writer = parquet::ParquetFileWriter::Open(
			    out_file, schema, props, key_value_metadata);
		} else {
			file_writer = parquet::ParquetFileWriter::Open(out_file, schema, props);
			file_writer->AddKeyValueMetadata(key_value_metadata);
		}

		// Append a RowGroup with a specific number of rows.
		parquet::RowGroupWriter *rg_writer =
		    file_writer->AppendRowGroup();

		if (data->someip_data != NULL) {
			someip_parquet_write_columns(rg_writer,
			    static_cast<someip_batch *>(data->someip_data));
			rg_writer->Close();
			file_writer->Close();
			PARQUET_THROW_NOT_OK(out_file->Close());
			return 0;
		}

		// Write the Int64 column
		log_debug("start doing int64 write");
		parquet::Int64Writer *int64_writer =
		    static_cast<parquet::Int64Writer *>(
		        rg_writer->NextColumn());
		for (uint32_t r = 0; r < row_len; r++) {
			int64_t value            = ts_arr[r];
			int16_t definition_level = 1;
			int64_writer->WriteBatch(
			    1, &definition_level, nullptr, &value);
		}
		log_debug("stop doing int64 write");

		// Both archive columns are generated from the same borrowed
		// MQTT bytes. Never mutate the in-memory Exchange batch.
		for (uint32_t c = 0; c < col_len - 1; c++) {
			parquet::ByteArrayWriter *ba_writer =
			    static_cast<parquet::ByteArrayWriter *>(
			        rg_writer->NextColumn());
			for (uint32_t r = 0; r < row_len; r++) {

				const auto *packet = payload_arr[archive ? 0 : c][r];
				if (packet != nullptr) {
					int16_t definition_level = 1;
					parquet::ByteArray value(packet->size, packet->data);
					if (archive) {
						const auto &row = c == 0
						    ? archive->compact(packet->data, packet->size)
						    : archive->extra(packet->data, packet->size, r);
						value.ptr = row.data();
						value.len = static_cast<uint32_t>(row.size());
					}
					ba_writer->WriteBatch(1,
					    &definition_level, nullptr,
					    &value);
				} else {
					int16_t definition_level = 0;
					ba_writer->WriteBatch(1,
					    &definition_level, nullptr,
					    nullptr);
				}
			}
		}
		// Close the RowGroupWriter
		rg_writer->Close();
		// Close the ParquetFileWriter
		file_writer->Close();
		PARQUET_THROW_NOT_OK(out_file->Close());
		log_debug("stop doing ByteArray write");

	} catch (const exception &e) {
		exception_msg = e.what();
		log_error("exception_msg=[***]");
		log_debug("exception_msg=[%s]", exception_msg.c_str());
		if (opened) remove(filename);
		return -1;
	}

	return 0;
}

int
someip_parquet_write_file(conf_parquet *conf, const char *filename,
    parquet_data *data, const char *topic)
{
	if (conf == nullptr || filename == nullptr || data == nullptr ||
	    data->someip_data == nullptr || topic == nullptr) return -1;
	try {
		auto schema = someip_parquet_schema(
		    static_cast<someip_batch *>(data->someip_data));
		return parquet_write_core(conf, const_cast<char *>(filename),
		    schema, data, topic, WRITE_RAW);
	} catch (const std::exception &) {
		return -1;
	}
}

int
parquet_write_tmp(parquet_object *elem)
{

	conf_parquet *conf = file_manager.fetch_conf(elem->topic);
	if (conf == NULL || !conf->enable) {
		log_debug("Parquet %s is not ready or not launch!", elem->topic);
		log_error("Parquet *** is not ready or not launch!");
		return -1;
	}

	char    **schema_arr = elem->data->schema;
	uint32_t  col_len    = elem->data->col_len;
	uint32_t  row_len    = elem->data->row_len;
	uint64_t *ts_arr     = elem->data->ts;

	shared_ptr<GroupNode> schema = elem->data->someip_data != NULL ?
	    someip_parquet_schema(static_cast<someip_batch *>(elem->data->someip_data)) :
	    setup_schema(schema_arr, col_len);

	if (NULL == schema) {
		log_error("Schema set error.");
		return -1;
	}

	log_debug("parquet_write");

	string prefix  = gen_random(6);
	prefix         = "nanomq" + prefix;
	char *filename = get_random_file_name(
	    conf, prefix.data(), ts_arr[0], ts_arr[row_len - 1]);
	if (filename == NULL) {
		log_error("Failed to get file name");
		return -1;
	}

	if (parquet_write_core(
	        conf, filename, schema, elem->data, elem->topic,
	        elem->type) != 0) {
		log_error("parquet_write_core failed for ***");
		log_debug("parquet_write_core failed for %s", filename);
		free(filename);
		return -1;
	}
	parquet_file_range *range =
	    parquet_file_range_alloc(0, row_len - 1, filename);
	free(filename);
	update_parquet_file_ranges(conf, elem, range);

	// Create a ParquetFileWriter instance
	parquet::WriterProperties::Builder builder;

	return 0;
}

int
parquet_write(parquet_object *elem)
{

	conf_parquet *conf = file_manager.fetch_conf(elem->topic);
	if (conf == NULL || !conf->enable) {
		log_debug("Parquet %s is not ready or not launch!", elem->topic);
		log_error("Parquet *** is not ready or not launch!");
		return -1;
	}

	char    **schema_arr = elem->data->schema;
	uint32_t  col_len    = elem->data->col_len;
	uint32_t  row_len    = elem->data->row_len;
	uint64_t *ts_arr     = elem->data->ts;

	shared_ptr<GroupNode> schema = elem->data->someip_data != NULL ?
	    someip_parquet_schema(static_cast<someip_batch *>(elem->data->someip_data)) :
	    setup_schema(schema_arr, col_len);

	if (NULL == schema) {
		log_error("Schema set error.");
		return -1;
	}

	log_debug("parquet_write");
	char *filename = get_file_name(conf, ts_arr[0], ts_arr[row_len - 1]);
	if (filename == NULL) {
		log_error("Failed to get file name");
		return -1;
	}

	if (parquet_write_core(
	        conf, filename, schema, elem->data, elem->topic,
	        elem->type) != 0) {
		log_error("parquet_write_core failed for ***");
		log_debug("parquet_write_core failed for %s", filename);
		free(filename);
		return -1;
	}
	char *md5_file_name =
	    compute_and_rename_file_withMD5(filename, conf, elem->topic);
	if (md5_file_name == nullptr) {
		log_error("fail to get md5 from parquet file");
		return -1;
	}


	parquet_file_range *range = parquet_file_range_alloc(
	    0, elem->data->row_len - 1, md5_file_name);
	update_parquet_file_ranges(conf, elem, range);

	log_debug("wait for parquet_queue_mutex");
	pthread_mutex_lock(&parquet_queue_mutex);
	file_manager.update_queue(elem->topic, md5_file_name);
	pthread_mutex_unlock(&parquet_queue_mutex);

	log_info("flush finished!");
	return 0;
}

void *
parquet_write_loop_v2(void *arg)
{
	(void(arg));

	while (true) {
		// wait for mqtt messages to send method request
		pthread_mutex_lock(&parquet_queue_mutex);

		while (IS_EMPTY(parquet_queue)) {
			pthread_cond_wait(
			    &parquet_queue_not_empty, &parquet_queue_mutex);
		}

		log_debug("fetch element from parquet queue");
		parquet_object *ele =
		    (parquet_object *) DEQUEUE(parquet_queue);

		pthread_mutex_unlock(&parquet_queue_mutex);

		switch (ele->type) {
		case WRITE_SOMEIP_ARCHIVE:
		case WRITE_RAW:
		case WRITE_CAN:
			ele->rv = parquet_write(ele);
			break;
		case WRITE_TEMP_RAW:
			ele->rv = parquet_write_tmp(ele);
			break;
		default:
			ele->rv = NNG_EINVAL;
			break;
		}
		parquet_object_free(ele);

#if defined(__linux__) && defined(__GLIBC__)
		/* The flush freed the batch buffers; hand the idle arena
		 * pages back to the OS so RSS tracks live data instead of
		 * staying at the high-water mark. */
		malloc_trim(0);
#endif
	}
	return NULL;
}


int
parquet_write_launcher(conf_exchange *conf)
{
	INIT_QUEUE(parquet_queue);

	for (size_t i = 0; i < conf->count; i++) {
		file_manager.add_queue(conf->nodes[i]);
	}

	is_available = true;
	pthread_t write_thread;
	int       result =
	    pthread_create(&write_thread, NULL, parquet_write_loop_v2, conf);
	if (result != 0) {
		log_error("Failed to create parquet write thread.");
		return -1;
	}

	return 0;
}

static void
get_range(const char *name, uint64_t range[2])
{
	// {prefix}_{topic}-{start_ts}~{end_ts}_{md5}.parquet
	const char *ts_start = strrchr(name, '-');
	if (!ts_start) {
		range[0] = range[1] = 0;
		return;
	}
	ts_start++;

	char md5[33] = { 0 };

	if (sscanf(ts_start, "%" SCNu64 "~%" SCNu64 "_%32[^.]", &range[0], &range[1], md5) !=
	    3) {
		range[0] = range[1] = 0;
	}
}

static bool
compare_callback(void *name, uint64_t key)
{
	uint64_t range[2] = { 0 };
	get_range((const char *) name, range);
	return (key >= range[0] && key <= range[1]);
}

static bool
compare_callback_span(void *name, uint64_t low, uint64_t high)
{
	uint64_t range[2] = { 0 };
	get_range((const char *) name, range);
	return !(low > range[1] || high < range[0]);
}

const char *
parquet_find(const char *topic, uint64_t key)
{
	conf_parquet *conf = file_manager.fetch_conf(topic);
	if (conf == NULL || conf->enable == false) {
		log_debug("Parquet %s is not ready or not launch!", topic);
		log_error("Parquet *** is not ready or not launch!");
		return NULL;
	}

	WAIT_FOR_AVAILABLE
	const char *value = NULL;
	void       *elem  = NULL;
	pthread_mutex_lock(&parquet_queue_mutex);
	auto queue = file_manager.fetch_queue(topic);
	if (queue == NULL) {
		pthread_mutex_unlock(&parquet_queue_mutex);
		return NULL;
	}
	FOREACH_QUEUE(*queue, elem)
	{
		if (elem) {
			if (compare_callback(elem, key)) {
				value = nng_strdup((char *) elem);
				goto found;
			}
		}
	}
found:
	pthread_mutex_unlock(&parquet_queue_mutex);
	return value;
}

const char **
parquet_find_span(
    const char *topic, uint64_t start_key, uint64_t end_key, uint32_t *size)
{

	if (start_key > end_key) {
		log_error("Start key can't be greater than end_key.");
		*size = 0;
		return NULL;
	}
	WAIT_FOR_AVAILABLE
	uint64_t     low        = start_key;
	uint64_t     high       = end_key;
	uint32_t     local_size = 0;
	const char  *value      = NULL;
	const char **array      = NULL;
	const char **ret        = NULL;
	void        *elem       = NULL;

	pthread_mutex_lock(&parquet_queue_mutex);

	auto queue = file_manager.fetch_queue(topic);
	if (queue == NULL) {
		pthread_mutex_unlock(&parquet_queue_mutex);
		*size = 0;
		return NULL;
	}
	if (queue->size != 0) {
		array = (const char **) nng_alloc(sizeof(char *) * queue->size);
		if (array == NULL) {
			goto done;
		}
		ret = array;
		FOREACH_QUEUE(*queue, elem)
		{
			if (elem) {
				if (compare_callback_span(elem, low, high)) {
					value    = nng_strdup((char *) elem);
					if (value == NULL) {
						while (local_size > 0) {
							nng_strfree((char *) ret[--local_size]);
						}
						nng_free(ret, sizeof(char *) * queue->size);
						ret = NULL;
						goto done;
					}
					*array++ = value;
					++local_size;
				}
			}
		}
	}

done:
	pthread_mutex_unlock(&parquet_queue_mutex);
	(*size) = local_size;
	return ret;
}

bool
parquet_read_set_property(
    parquet::ReaderProperties &reader_properties, const char *key)
{
	if (key != NULL && strlen(key) > 0) {
		parquet::FileDecryptionProperties::Builder builder;
#if NNG_ARROW_VERSION_MAJOR >= 22
		shared_ptr<parquet::FileDecryptionProperties>
		    decryption_configuration =
		        builder.footer_key(parquet_make_secure_string(key))
		            ->key_retriever(
		                std::make_shared<UniformKeyRetriever>(key))
		            ->build();
		reader_properties.file_decryption_properties(
		    decryption_configuration);
#else
		shared_ptr<parquet::FileDecryptionProperties>
		    decryption_configuration =
		        builder.footer_key(key)
		            ->key_retriever(
		                std::make_shared<UniformKeyRetriever>(key))
		            ->build();
		// Arrow <22 requires a deep clone before attaching to reader props.
		reader_properties.file_decryption_properties(
		    decryption_configuration->DeepClone());
#endif
		return true;
	}
	return false;
}

// Return 0 when no exception happened.
static int
parquet_check_is_compat_and_decrypt(
		char *filename, bool &is_compat_mode, bool &is_encrypted)
{
	string exception_msg = "";
	parquet::ReaderProperties reader_properties =
	    parquet::default_reader_properties();

	// Access MetaData and decide if we need a decryption_configuration
	try {
		unique_ptr<parquet::ParquetFileReader> parquet_reader =
		    parquet::ParquetFileReader::OpenFile(
		        filename, false, reader_properties);

		// Get the File MetaData
		shared_ptr<parquet::FileMetaData> file_metadata =
		    parquet_reader->metadata();
		auto kv = file_metadata->key_value_metadata();
		if (kv == nullptr) {
			is_compat_mode = true;
			is_encrypted   = false;
		} else {
			int idx;
			if (((idx = kv->FindKey("nmq.created_by")) >= 0) &&
			     (kv->value(idx).compare("NanoMQ") == 0)) {
				// Yes. It's a parquet file owned by NanoMQ
				if (((idx = kv->FindKey("nmq.key.wrap_alg")) >= 0) &&
				     (kv->value(idx).compare(PARQUET_WRAP_ALG_NMQ_CONF_CIPHER_AES_GCM_BASE64) == 0) &&
					((idx = kv->FindKey("nmq.key.wrapped")) >= 0) &&
					 (kv->value(idx).length() > 0)) {
					is_compat_mode = false;
					is_encrypted = true;
				}
			} else {
				is_compat_mode = true;
				is_encrypted   = false;
			}
		}
	} catch (const exception &e) {
		exception_msg = e.what();
		log_error("access metadata exception_msg=[***]");
		log_debug("access metadata exception_msg=[%s]", exception_msg.c_str());
		return -1;
	}
	return 0;
}

static uint8_t *
parquet_read(conf_parquet *conf, char *filename, uint64_t key, uint32_t *len)
{
	parquet::ReaderProperties reader_properties =
	    parquet::default_reader_properties();

	string exception_msg = "";
	bool is_compat_mode = false;
	bool is_encrypted = false;

	if (0 != parquet_check_is_compat_and_decrypt(
				filename, is_compat_mode, is_encrypted)) {
		log_warn("failed to check mode and encryption for parquet ***, skip");
		log_debug("failed to check mode and encryption for parquet %s, skip", filename);
		return NULL;
	}

	if (is_compat_mode == false && is_encrypted == true) {
		log_info("parquet mode [v1] [encrypted]: ***");
		log_debug("parquet mode [v1] [encrypted]: %s", filename);
		if (false == parquet_resolve_and_set_decryption_properties(
						reader_properties, conf, filename)) {
			log_error("Can't read encrypted parquet due to no encryption config");
			return NULL;
		}
	} else if (is_compat_mode == false && is_encrypted == false) {
		log_info("parquet mode [v1]: ***");
		log_debug("parquet mode [v1]: %s", filename);
	} else {
		log_info("parquet mode [compat]: ***");
		log_debug("parquet mode [compat]: %s", filename);
	}

	try {
		unique_ptr<parquet::ParquetFileReader> parquet_reader =
		    parquet::ParquetFileReader::OpenFile(
		        filename, false, reader_properties);

		// Get the File MetaData
		shared_ptr<parquet::FileMetaData> file_metadata =
		    parquet_reader->metadata();
		if (someip_archive::marked(*file_metadata)) {
			auto *packet = someip_archive::points(*parquet_reader, {key})[0];
			if (!packet) return nullptr;
			auto *original = packet->data;
			*len = packet->size;
			free(packet);
			return original;
		}
		if (file_metadata->num_columns() < 2 ||
		    file_metadata->schema()->Column(0)->physical_type() != Type::INT64 ||
		    file_metadata->schema()->Column(1)->physical_type() != Type::BYTE_ARRAY) {
			log_error("Raw packet reader cannot decode this column layout");
			return NULL;
		}


		int num_row_groups =
		    file_metadata
		        ->num_row_groups(); // Get the number of RowGroups
		for (int r = 0; r < num_row_groups; ++r) {

			shared_ptr<parquet::RowGroupReader>
			    row_group_reader = parquet_reader->RowGroup(
			        r); // Get the RowGroup Reader
			int64_t values_read = 0;
			int64_t rows_read   = 0;
			int16_t definition_level;
			int16_t repetition_level;
			shared_ptr<parquet::ColumnReader> column_reader;

			// Get the Column Reader for the Int64 column
			column_reader = row_group_reader->Column(0);
			parquet::Int64Reader *int64_reader =
			    static_cast<parquet::Int64Reader *>(
			        column_reader.get());

			int i = 0;
			while (int64_reader->HasNext()) {
				int64_t value;
				rows_read = int64_reader->ReadBatch(1,
				    &definition_level, &repetition_level,
				    &value, &values_read);
				if (1 == rows_read && 1 == values_read) {
					if (((uint64_t) value) == key)
						break;
				}
				i++;
			}

			// Get the Column Reader for the ByteArray column
			column_reader = row_group_reader->Column(1);
			parquet::ByteArrayReader *ba_reader =
			    static_cast<parquet::ByteArrayReader *>(
			        column_reader.get());

			if (ba_reader->HasNext()) {
				ba_reader->Skip(i);
			}

			if (ba_reader->HasNext()) {
				parquet::ByteArray value;
				rows_read =
				    ba_reader->ReadBatch(1, &definition_level,
				        nullptr, &value, &values_read);
				if (1 == rows_read && 1 == values_read) {
					uint8_t *ret = (uint8_t *) malloc(
					    value.len * sizeof(uint8_t));
					memcpy(ret, value.ptr, value.len);
					*len = value.len;
					return ret;
				}
			}
		}

	} catch (const exception &e) {
		exception_msg = e.what();
		log_error("exception_msg=[***]");
		log_debug("exception_msg=[%s]", exception_msg.c_str());
	}

	return NULL;
}

static vector<int>
get_keys_indexes(
    parquet::Int64Reader *int64_reader, const vector<uint64_t> &keys)
{
	vector<int> index_vector;
	int64_t     values_read = 0;
	int64_t     rows_read   = 0;
	int16_t     definition_level;
	int16_t     repetition_level;

	int index = 0;
	for (const auto &key : keys) {
		bool found = false;
		while (int64_reader->HasNext()) {
			int64_t value;
			rows_read =
			    int64_reader->ReadBatch(1, &definition_level,
			        &repetition_level, &value, &values_read);
			if (1 == rows_read && 1 == values_read) {
				if (((uint64_t) value) == key) {
					index_vector.push_back(index++);
					found = true;
					break;
				}
			}
			index++;
		}
		if (!found) {
			index_vector.push_back(-1);
		}
	}

	return index_vector;
}

static vector<int>
get_keys_indexes_fuzing(
    parquet::Int64Reader *int64_reader, vector<uint64_t> &ts, uint64_t start_key, uint64_t end_key)
{
	vector<int> index_vector;
	int64_t     values_read = 0;
	int64_t     rows_read   = 0;
	int16_t     definition_level;
	int16_t     repetition_level;

	int  index = 0;
	bool found = false;

	log_debug("start_key: %lu, end_key: %lu", start_key, end_key);

	while (int64_reader->HasNext()) {
		int64_t value;
		rows_read = int64_reader->ReadBatch(1, &definition_level,
		    &repetition_level, &value, &values_read);
		if (1 == rows_read && 1 == values_read) {
			log_trace("read value: %lu", value);
			if (((uint64_t) value) >= start_key && ((uint64_t) value) <= end_key) {
				index_vector.push_back(index++);
				ts.push_back(value);
				found = true;
				break;
			}
			index++;
		}
	}
	if (!found) {
		index_vector.push_back(-1);
		index_vector.push_back(-1);
	} else {
		found = false;
		while (int64_reader->HasNext()) {
			int64_t value;
			rows_read =
			    int64_reader->ReadBatch(1, &definition_level,
			        &repetition_level, &value, &values_read);
			log_trace("read value: %lu", value);
			if (1 == rows_read && 1 == values_read) {
				if (((uint64_t) value) > end_key) {
					index_vector.push_back(index - 1);
					found = true;
					break;
				} else if (((uint64_t) value) == end_key) {
					index_vector.push_back(index);
					ts.push_back(value);
					found = true;
					break;
				} else {
					ts.push_back(value);
				}
				index++;
			}
		}

		if (!found) {
			index_vector.push_back(index - 1);
		}
	}

	return index_vector;
}

static vector<parquet_data_packet *>
parquet_read(conf_parquet *conf, char *filename, vector<uint64_t> keys)
{
	vector<parquet_data_packet *> ret_vec;
	string                   path_int64 = "key";
	string                   path_str   = "data";
	parquet::ReaderProperties     reader_properties =
	    parquet::default_reader_properties();

	string exception_msg = "";
	bool is_compat_mode = false;
	bool is_encrypted = false;

	if (0 != parquet_check_is_compat_and_decrypt(
				filename, is_compat_mode, is_encrypted)) {
		log_warn("failed to check mode and encryption for parquet ***, skip");
		log_debug("failed to check mode and encryption for parquet %s, skip", filename);
		return ret_vec;
	}

	if (is_compat_mode == false && is_encrypted == true) {
		log_info("parquet mode [v1] [encrypted]: ***");
		log_debug("parquet mode [v1] [encrypted]: %s", filename);
		if (false == parquet_resolve_and_set_decryption_properties(
						reader_properties, conf, filename)) {
			log_error("Can't read encrypted parquet due to no encryption config");
			return ret_vec;
		}
	} else if (is_compat_mode == false && is_encrypted == false) {
		log_info("parquet mode [v1]: ***");
		log_debug("parquet mode [v1]: %s", filename);
	} else {
		log_info("parquet mode [compat]: ***");
		log_debug("parquet mode [compat]: %s", filename);
	}

	vector<int> index_vector(keys.size());

	try {
		unique_ptr<parquet::ParquetFileReader> parquet_reader =
		    parquet::ParquetFileReader::OpenFile(
		        filename, false, reader_properties);

		// Get the File MetaData
		shared_ptr<parquet::FileMetaData> file_metadata =
		    parquet_reader->metadata();
		if (someip_archive::marked(*file_metadata))
			return someip_archive::points(*parquet_reader, keys);
		if (file_metadata->num_columns() < 2 ||
		    file_metadata->schema()->Column(0)->physical_type() != Type::INT64 ||
		    file_metadata->schema()->Column(1)->physical_type() != Type::BYTE_ARRAY) {
			log_error("Raw packet reader cannot decode this column layout");
			return ret_vec;
		}


		int num_row_groups =
		    file_metadata
		        ->num_row_groups(); // Get the number of RowGroups

		for (int r = 0; r < num_row_groups; ++r) {

			shared_ptr<parquet::RowGroupReader>
			    row_group_reader = parquet_reader->RowGroup(
			        r); // Get the RowGroup Reader
			int64_t values_read = 0;
			int64_t rows_read   = 0;
			int16_t definition_level;
			shared_ptr<parquet::ColumnReader> column_reader;

			column_reader = row_group_reader->Column(0);
			parquet::Int64Reader *int64_reader =
			    static_cast<parquet::Int64Reader *>(
			        column_reader.get());

			index_vector = get_keys_indexes(int64_reader, keys);
			// Get the Column Reader for the ByteArray column
			column_reader = row_group_reader->Column(1);
			parquet::ByteArrayReader *ba_reader =
			    static_cast<parquet::ByteArrayReader *>(
			        column_reader.get());

			for (const auto &index : index_vector) {
				if (-1 == index) {
					ret_vec.push_back(NULL);
					continue;
				}

				if (ba_reader->HasNext()) {
					ba_reader->Skip(index - 1);
				}

				if (ba_reader->HasNext()) {
					parquet::ByteArray value;
					rows_read = ba_reader->ReadBatch(1,
					    &definition_level, nullptr, &value,
					    &values_read);
					if (1 == rows_read &&
					    1 == values_read) {
						parquet_data_packet *pack =
						    (parquet_data_packet *)
						        malloc(sizeof(
						            parquet_data_packet));
						pack->data =
						    (uint8_t *) malloc(
						        value.len *
						        sizeof(uint8_t));
						memcpy(pack->data, value.ptr,
						    value.len);
						pack->size = value.len;
						ret_vec.push_back(pack);
					}
				}
			}
		}

	} catch (const exception &e) {
		exception_msg = e.what();
		log_error("exception_msg=[***]");
		log_debug("exception_msg=[%s]", exception_msg.c_str());
	}

	return ret_vec;
}

string extract_topic(const string &file_path) {
	// New format: <prefix>_<topic>-<start>~<end>_<index>_<md5>.parquet
	std::regex new_fmt(
	    R"(.*?/[^/]*_(.*)-\d+~\d+_(?:\d+_)?[a-fA-F0-9]{32}\.parquet)");
	std::smatch matches;
	if (std::regex_match(file_path, matches, new_fmt) &&
	    matches.size() > 1) {
		return matches[1];
	}

	// Legacy format fallback.
	std::regex old_fmt(
	    R"(.*?/[^/]*_(.*?)_[a-fA-F0-9]{32}-\d+~\d+\.parquet)");
	if (std::regex_match(file_path, matches, old_fmt) &&
	    matches.size() > 1) {
		return matches[1];
	}

	return "";
}

struct parquet_runtime_metadata {
	string topic;
	string key_id;
	string wrapped_key;
	string wrap_alg;
	string cipher;
};

static bool
parquet_get_runtime_metadata(
    conf_parquet *conf, const char *filename, parquet_runtime_metadata *out)
{
	if (filename == NULL || out == NULL) {
		return false;
	}
	(void) conf;

	parquet::ReaderProperties reader_properties =
	    parquet::default_reader_properties();

	try {
		unique_ptr<parquet::ParquetFileReader> parquet_reader =
		    parquet::ParquetFileReader::OpenFile(
		        filename, false, reader_properties);
		shared_ptr<parquet::FileMetaData> file_metadata =
		    parquet_reader->metadata();
		auto kv = file_metadata->key_value_metadata();
		if (kv == nullptr) {
			return false;
		}

		int idx = kv->FindKey("nmq.topic");
		if (idx >= 0) {
			out->topic = kv->value(idx);
		}
		idx = kv->FindKey("nmq.key.id");
		if (idx >= 0) {
			out->key_id = kv->value(idx);
		}
		idx = kv->FindKey("nmq.key.wrapped");
		if (idx >= 0) {
			out->wrapped_key = kv->value(idx);
		}
		idx = kv->FindKey("nmq.key.wrap_alg");
		if (idx >= 0) {
			out->wrap_alg = kv->value(idx);
		}
		idx = kv->FindKey("nmq.enc.cipher");
		if (idx >= 0) {
			out->cipher = kv->value(idx);
		}
		return true;
	} catch (const exception &e) {
		log_warn("read parquet metadata failed: ***");
		log_debug("read parquet metadata failed: %s", e.what());
		return false;
	}
}

static string
parquet_topic_from_metadata(conf_parquet *conf, const char *filename)
{
	parquet_runtime_metadata md;
	if (parquet_get_runtime_metadata(conf, filename, &md)) {
		return md.topic;
	}
	return "";
}

static string
resolve_topic_with_fallback(conf_parquet *conf, const char *filename)
{
	string topic = parquet_topic_from_metadata(conf, filename);
	if (!topic.empty()) {
		return topic;
	}
	topic = extract_topic(filename == NULL ? "" : filename);
	if (!topic.empty()) {
		return topic;
	}
	return file_manager.find_topic_by_filename(filename);
}

static bool
load_key_from_metadata(
    conf_parquet *conf, const parquet_runtime_metadata &md, string *decoded_key)
{
	if (conf == NULL || decoded_key == NULL) {
		return false;
	}

	if (md.wrap_alg.empty() || md.wrapped_key.empty()) {
		return false;
	}

	char *plain_key = NULL;
	if (!conf_parquet_unwrap_runtime_key(
			md.wrapped_key.c_str(), md.wrap_alg.c_str(), &plain_key)) {
		return false;
	}

	if (plain_key == NULL || strlen(plain_key) == 0) {
		conf_parquet_free_runtime_key(plain_key);
		return false;
	}

	decoded_key->assign(plain_key);
	conf_parquet_free_runtime_key(plain_key);
	if (!decoded_key->empty()) {
		return true;
	}
	return false;
}

static bool
parquet_resolve_selected_decryption_key(conf_parquet *conf,
    const parquet_runtime_metadata *md, const char *filename,
    string *selected_key)
{
	if (conf == NULL || selected_key == NULL) {
		return false;
	}

	bool   has_local_key = (conf->encryption.key != NULL &&
	      strlen(conf->encryption.key) > 0);
	string local_key;
	if (has_local_key) {
		local_key = conf->encryption.key;
	}

	string metadata_key;
	bool   has_metadata_key = false;
	if (md != NULL) {
		has_metadata_key = load_key_from_metadata(conf, *md, &metadata_key);
		if (!has_metadata_key && !md->wrapped_key.empty()) {
			log_warn("Failed to unwrap metadata key for parquet ***");
			log_debug("Failed to unwrap metadata key for parquet %s",
			    filename == NULL ? "(null)" : filename);
		}
	}

	if (!has_local_key && !has_metadata_key) {
		log_error("No usable decryption key for parquet ***");
		log_debug("No usable decryption key for parquet %s",
		    filename == NULL ? "(null)" : filename);
		return false;
	}

	if (has_metadata_key) {
		if (has_local_key && local_key != metadata_key) {
			log_warn(
			    "Parquet key mismatch for ***, prefer metadata key");
			log_debug(
			    "Parquet key mismatch for %s, prefer metadata key",
			    filename == NULL ? "(null)" : filename);
		}
		*selected_key = metadata_key;
		return true;
	}

	*selected_key = local_key;
	return true;
}

static bool
parquet_resolve_and_set_decryption_properties(
    parquet::ReaderProperties &reader_properties, conf_parquet *conf,
    const char *filename)
{
	parquet_runtime_metadata md;
	parquet_runtime_metadata *md_ptr = NULL;
	if (parquet_get_runtime_metadata(conf, filename, &md)) {
		md_ptr = &md;
	}

	string selected_key;
	if (!parquet_resolve_selected_decryption_key(
			conf, md_ptr, filename, &selected_key)) {
		return false;
	}

	return parquet_read_set_property(reader_properties, selected_key.c_str());
}

vector<parquet_data_packet *>
parquet_find_data_packet(
    conf_parquet *conf, char *filename, vector<uint64_t> keys)
{
	vector<parquet_data_packet *> ret_vec;
	string topic = resolve_topic_with_fallback(conf, filename);
	if (conf == NULL && !topic.empty()) {
		conf = file_manager.fetch_conf(topic);
	}
	if (conf == NULL) {
		ret_vec.resize(keys.size(), nullptr);
		log_error("cannot resolve conf for parquet file ***");
		log_debug("cannot resolve conf for parquet file %s",
		    filename == NULL ? "(null)" : filename);
		return ret_vec;
	}

	parquet_runtime_metadata md;
	parquet_get_runtime_metadata(conf, filename, &md);
	if (topic.empty() && !md.topic.empty()) {
		topic = md.topic;
	}
	if (topic.empty() && conf->name != NULL) {
		topic = conf->name;
	}
	if (conf == NULL || !conf->enable) {
		log_debug("Parquet %s is not ready or not launch!", topic.c_str());
		log_error("Parquet *** is not ready or not launch!");
		return ret_vec;
	}


	WAIT_FOR_AVAILABLE
	void *elem = NULL;
	auto queue = file_manager.fetch_queue(topic);
	pthread_mutex_lock(&parquet_queue_mutex);
	if (queue == NULL) {
		pthread_mutex_unlock(&parquet_queue_mutex);
		ret_vec.resize(keys.size(), nullptr);
		return ret_vec;
	}
	FOREACH_QUEUE(*queue, elem)
	{
		if (elem && nng_strcasecmp((char *) elem, filename) == 0) {
			goto find;
		}
	}

find:
	pthread_mutex_unlock(&parquet_queue_mutex);

	if (elem) {
		ret_vec = parquet_read(conf, (char *) elem, keys);
	} else {

		ret_vec.resize(keys.size(), nullptr);
		log_debug("Not find file %s in file queue", (char *) elem);
	}
	return ret_vec;
}

parquet_data_packet *
parquet_find_data_packet(conf_parquet *conf, char *filename, uint64_t key)
{
	string topic = resolve_topic_with_fallback(conf, filename);
	if (conf == NULL && !topic.empty()) {
		conf = file_manager.fetch_conf(topic);
	}
	if (conf == NULL) {
		log_error("cannot resolve conf for parquet file ***");
		log_debug("cannot resolve conf for parquet file %s",
		    filename == NULL ? "(null)" : filename);
		return NULL;
	}

	parquet_runtime_metadata md;
	parquet_get_runtime_metadata(conf, filename, &md);
	if (topic.empty() && !md.topic.empty()) {
		topic = md.topic;
	}
	if (topic.empty() && conf->name != NULL) {
		topic = conf->name;
	}
	if (conf == NULL || !conf->enable) {
		log_debug("Parquet %s is not ready or not launch!", topic.c_str());
		log_error("Parquet *** is not ready or not launch!");
		return NULL;
	}
	WAIT_FOR_AVAILABLE
	void *elem  = NULL;
	auto  queue = file_manager.fetch_queue(topic);

	pthread_mutex_lock(&parquet_queue_mutex);
	if (queue == NULL) {
		pthread_mutex_unlock(&parquet_queue_mutex);
		return NULL;
	}
	FOREACH_QUEUE(*queue, elem)
	{
		if (elem && nng_strcasecmp((char *) elem, filename) == 0) {
			goto find;
		}
	}

find:
	pthread_mutex_unlock(&parquet_queue_mutex);

	if (elem) {
		uint32_t size = 0;
		uint8_t *data = parquet_read(conf, (char *) elem, key, &size);
		if (size) {
			parquet_data_packet *pack =
			    (parquet_data_packet *) malloc(
			        sizeof(parquet_data_packet));
			pack->data = data;
			pack->size = size;
			return pack;
		} else {
			log_debug(
			    "No key %ld in file: %s", key, (char *) elem);
		}
	}
	log_debug("Not find file %s in file queue", (char *) elem);
	return NULL;
}

parquet_data_packet **
parquet_find_data_packets(
    conf_parquet *conf, char **filenames, uint64_t *keys, uint32_t len)
{
	unordered_map<char *, vector<uint64_t>> file_name_map;
	vector<parquet_data_packet *>           ret_vec;
	parquet_data_packet                   **packets = NULL;
	// Get the file map
	for (uint32_t i = 0; i < len; i++) {
		vector<uint64_t> key_vec;
		if (filenames[i] == NULL) {
			log_error("filenames[%d] is NULL, len is %d", i, len);
			return NULL;
		}
		if (auto s = file_name_map.find(filenames[i]);
		    s != file_name_map.end()) {
			s->second.push_back(keys[i]);
		} else {
			key_vec.push_back(keys[i]);
			file_name_map.insert(pair(filenames[i], key_vec));
		}
	}

	// Traverse the map and get the vector of parquet_data_packet
	for (const auto &entry : file_name_map) {
		char                   *filename = entry.first;
		const vector<uint64_t> &sizes    = entry.second;

		auto tmp = parquet_find_data_packet(conf, filename, sizes);
		ret_vec.insert(ret_vec.end(), tmp.begin(), tmp.end());
	}

	if (!ret_vec.empty()) {
		packets = (parquet_data_packet **) malloc(
		    sizeof(parquet_data_packet *) * len);
		copy(ret_vec.begin(), ret_vec.end(), packets);
	}

	return packets;
}

static vector<SchemaColumn>
get_filtered_schema(shared_ptr<parquet::RowGroupReader> row_group_reader,
    shared_ptr<parquet::FileMetaData> file_metadata, const char **schema,
    uint16_t schema_len)
{
	vector<SchemaColumn> schema_vec;
	int                  num_columns = file_metadata->num_columns();

	for (int i = 1; i < num_columns; i++) {
		const char *column_name =
		    file_metadata->schema()->Column(i)->name().c_str();
		if (schema_len > 0) {
			bool in_schema = false;
			for (int j = 0; j < schema_len; j++) {
				if (strcmp(column_name, schema[j]) == 0) {
					in_schema = true;
					break;
				}
			}
			if (!in_schema)
				continue;
		}
		SchemaColumn col;
		col.name   = strdup(column_name);
		col.reader = row_group_reader->Column(i);
		schema_vec.push_back(col);
	}
	return schema_vec;
}

static parquet_data_packet **
read_column_data(shared_ptr<parquet::ColumnReader> column_reader,
    const vector<int> &index_vector, int64_t batch_size,
    int &total_values_read)
{
    auto ba_reader =
        dynamic_pointer_cast<parquet::ByteArrayReader>(column_reader);
    if (!ba_reader->HasNext()) {
        log_error("Next is NULL");
        return nullptr;
    }

    ba_reader->Skip(index_vector[0]);
    vector<parquet_data_packet *> ret_vec;
    while (total_values_read < batch_size) {
        vector<int16_t>            def_levels(batch_size);
        vector<int16_t>            rep_levels(batch_size);
        vector<parquet::ByteArray> values(batch_size);
        int64_t                    values_read = 0;
        int64_t                    rows_read =
            ba_reader->ReadBatch(batch_size, def_levels.data(),
                rep_levels.data(), values.data(), &values_read);

        // No more rows; avoid infinite loop
        if (rows_read == 0) {
            break;
        }

        for (int64_t r = 0, i = 0; r < rows_read; r++) {

            if (def_levels[r] == 0) { // NULL value
                log_trace("Row %lld is NULL", r);
                ret_vec.push_back(nullptr);
            } else {
                parquet_data_packet *pack =
                    (parquet_data_packet *) malloc(
                        sizeof(parquet_data_packet));
                if (!pack) {
                    log_error("Memory allocation failed for parquet_data_packet");
                    for (auto p : ret_vec) {
                        if (p) {
                            free(p->data);
                            free(p);
                        }
                    }
                    return nullptr;
                }
                pack->data = (uint8_t *) malloc(values[i].len * sizeof(uint8_t));
                memcpy(pack->data, values[i].ptr, values[i].len);
                pack->size = values[i++].len;
                ret_vec.push_back(pack);
            }

            total_values_read += 1; // advance for every row, including NULLs

            if (batch_size == total_values_read) {
                parquet_data_packet **payload_arr = nullptr;
                if (!ret_vec.empty()) {
                    payload_arr =
                        (parquet_data_packet **) malloc(
                            sizeof(parquet_data_packet *) *
                            ret_vec.size());
                    copy(ret_vec.begin(), ret_vec.end(),
                        payload_arr);
                }
                return payload_arr;
            }
        }
    }

    // Early exit without fulfilling batch_size: free partial buffers and return nullptr
    for (auto p : ret_vec) {
        if (p) {
            free(p->data);
            free(p);
        }
    }

    return nullptr;
}

static vector<SchemaColumn>
get_all_schema_except_ts(shared_ptr<parquet::RowGroupReader> row_group_reader,
    shared_ptr<parquet::FileMetaData> file_metadata)
{
	vector<SchemaColumn> schema_vec;
	int num_columns = file_metadata->num_columns();
	for (int i = 1; i < num_columns; i++) {
		SchemaColumn col;
		col.name = strdup(file_metadata->schema()->Column(i)->name().c_str());
		col.reader = row_group_reader->Column(i);
		schema_vec.push_back(col);
	}
	return schema_vec;
}

static parquet_data_ret *parquet_read_payload(shared_ptr<parquet::RowGroupReader> row_group_reader, 
                                              shared_ptr<parquet::FileMetaData> file_metadata, 
                                              const char **schema, 
                                              uint16_t schema_len, 
                                              vector<int> &index_vector) {
    parquet_data_ret *ret = nullptr;
    vector<SchemaColumn> schema_vec;
    if (schema_len > 0) {
        schema_vec = get_filtered_schema(row_group_reader, file_metadata, schema, schema_len);
    } else {
        //all schema, do not include ts column
        log_warn("schema len <= 0 get all schema don't include ts column");
        schema_vec = get_all_schema_except_ts(row_group_reader, file_metadata);
    }
    vector<parquet_data_packet **> ret_rows_vec;
    int64_t batch_size = index_vector[1] - index_vector[0] + 1;

    for (const auto &col : schema_vec) {
        int total_values_read = 0;
        parquet_data_packet **payload_arr = read_column_data(col.reader, index_vector, batch_size, total_values_read);
        if (payload_arr) {
            ret_rows_vec.push_back(payload_arr);
        } else {
            ret_rows_vec.push_back(nullptr);
        }
    }

    if (!schema_vec.empty()) {
        ret = (parquet_data_ret *)calloc(1, sizeof(parquet_data_ret));
        if (!ret) {
            log_error("malloc failed");
            return ret;
        }
        ret->col_len = schema_vec.size();
        ret->payload_arr = (parquet_data_packet ***)malloc(sizeof(parquet_data_packet **) * ret->col_len);
        ret->schema = (char **)malloc(sizeof(char *) * ret->col_len);
        for (size_t i = 0; i < schema_vec.size(); ++i) {
            ret->schema[i] = schema_vec[i].name;
        }
        ret->row_len = batch_size;
        copy(ret_rows_vec.begin(), ret_rows_vec.end(), ret->payload_arr);
    }

    return ret;
}

static parquet_data_ret *
parquet_read_span_by_column(conf_parquet *conf, const char *filename, uint64_t keys[2],
    const char **schema, uint16_t schema_len, bool someip_only = false)
{
	parquet_data_ret         *ret  = NULL;
	parquet::ReaderProperties reader_properties =
	    parquet::default_reader_properties();

	string exception_msg = "";
	bool is_compat_mode = false;
	bool is_encrypted = false;
	bool decryption_ready = false;

	if (0 != parquet_check_is_compat_and_decrypt(
				(char *)filename, is_compat_mode, is_encrypted)) {
		/* An encrypted footer cannot expose the mode before decryption.
		 * Resolve the configured footer key and let OpenFile validate it. */
		if (!parquet_resolve_and_set_decryption_properties(
		        reader_properties, conf, filename)) return NULL;
		is_compat_mode = false;
		is_encrypted = true;
		decryption_ready = true;
	}

	if (is_compat_mode == false && is_encrypted == true) {
		log_info("parquet mode [v1] [encrypted]: ***");
		log_debug("parquet mode [v1] [encrypted]: %s", filename);
		if (!decryption_ready && false == parquet_resolve_and_set_decryption_properties(
						reader_properties, conf, filename)) {
			log_error("Can't read encrypted parquet due to no encryption config");
			return NULL;
		}
	} else if (is_compat_mode == false && is_encrypted == false) {
		log_info("parquet mode [v1]: ***");
		log_debug("parquet mode [v1]: %s", filename);
	} else {
		log_info("parquet mode [compat]: ***");
		log_debug("parquet mode [compat]: %s", filename);
	}

	vector<int> index_vector(2);

	try {
		unique_ptr<parquet::ParquetFileReader> parquet_reader =
		    parquet::ParquetFileReader::OpenFile(
		        filename, false, reader_properties);

		// Get the File MetaData
		shared_ptr<parquet::FileMetaData> file_metadata =
		    parquet_reader->metadata();
		if (someip_archive::marked(*file_metadata)) {
			if (someip_only) return nullptr;
			return someip_archive::span(
			    *parquet_reader, keys, schema, schema_len);
		}
		if (someip_parquet_is_file(*file_metadata)) {
			/* A plaintext footer can describe encrypted columns without a
			 * wrapped key. Use Parquet's encryption flag for this layout. */
			if (file_metadata->is_encryption_algorithm_set() &&
			    reader_properties.file_decryption_properties() == nullptr) {
				if (!parquet_resolve_and_set_decryption_properties(
				        reader_properties, conf, filename)) return nullptr;
				parquet_reader = parquet::ParquetFileReader::OpenFile(
				    filename, false, reader_properties);
			}
			std::unique_ptr<someip_batch, decltype(&someip_batch_free)> batch(
			    someip_parquet_read_batch(*parquet_reader, keys[0], keys[1],
			        schema, schema_len), someip_batch_free);
			ret = static_cast<parquet_data_ret *>(nng_zalloc(sizeof(*ret)));
			if (ret == nullptr) return nullptr;
			ret->col_len = 5;
			ret->row_len = batch->rows;
			ret->someip_data = batch.release();
			return ret;
		}
		if (someip_only) return nullptr;
		/* The legacy reader casts ts to Int64Reader and every payload to
		 * ByteArrayReader. Unrecognized typed schemas must not reach those
		 * casts merely because they are not a SOME/IP file. */
		if (file_metadata->num_columns() < 2 ||
		    file_metadata->schema()->Column(0)->physical_type() != Type::INT64) {
			return nullptr;
		}
		for (int c = 1; c < file_metadata->num_columns(); ++c) {
			if (file_metadata->schema()->Column(c)->physical_type() != Type::BYTE_ARRAY) {
				return nullptr;
			}
		}

		int num_row_groups =
		    file_metadata
		        ->num_row_groups(); // Get the number of RowGroups
		assert(num_row_groups == 1);

		for (int r = 0; r < num_row_groups; ++r) {

			vector<char *>                 schema_vec;
			vector<parquet_data_packet **> ret_rows_vec;
			vector<uint64_t>                ts;

			shared_ptr<parquet::RowGroupReader>
			    row_group_reader = parquet_reader->RowGroup(
			        r); // Get the RowGroup Reader
			shared_ptr<parquet::ColumnReader> column_reader;

			column_reader = row_group_reader->Column(0);

			parquet::Int64Reader *int64_reader =
			    static_cast<parquet::Int64Reader *>(
			        column_reader.get());

			index_vector = get_keys_indexes_fuzing(
			    int64_reader, ts, keys[0], keys[1]);
			if (-1 == index_vector[0] || -1 == index_vector[1]) {
				log_error("Not found data in key");
				return ret;
			}

			log_debug("start index: %lu, end index: %lu",
			    index_vector[0], index_vector[1]);
			ret = parquet_read_payload(row_group_reader,
			    file_metadata, schema, schema_len, index_vector);
			if (ret == NULL) {
				continue;
			}
			ret->ts =
			    (uint64_t *) malloc(sizeof(uint64_t) * ts.size());
			copy(ts.begin(), ts.end(), ret->ts);
		}

	} catch (const exception &e) {
		exception_msg = e.what();
		log_error("exception_msg=[***]");
		log_debug("exception_msg=[%s]", exception_msg.c_str());
	}

	return ret;
}

typedef enum { START_KEY, END_KEY } key_type;

static uint64_t
get_key(const char *filename, key_type type)
{
	uint64_t range[2] = { 0 };
	uint64_t res      = 0;
	get_range(filename, range);
	switch (type) {
	case START_KEY:
		res = range[0];
		break;
	case END_KEY:
		res = range[1];
		break;
	default:
		break;
	}
	return res;
}

parquet_filename_range **
parquet_get_file_ranges(uint64_t start_key, uint64_t end_key, char *topic)
{
	uint32_t len = 0;
	// Find filenames
	log_debug("topic: %s, start_key: %lu, end_key: %lu", topic, start_key, end_key);
	log_info("topic: ***, start_key: %lu, end_key: %lu", start_key, end_key);
	conf_parquet *conf = file_manager.fetch_conf(topic);
	if (conf == NULL || !conf->enable) {
		log_debug("Parquet %s is not ready or not launch!", topic);
		log_error("Parquet *** is not ready or not launch!");
		return NULL;
	}

	const char **filenames = parquet_find_span(topic, start_key, end_key, &len);
	vector<parquet_filename_range *> range_vec;

	// Get all keys
	for (uint32_t i = 0; i < len; i++) {
		log_debug("filename: %s", filenames[i]);
		log_info("filename: ***");

		parquet_filename_range *range =
		    (parquet_filename_range *) nng_alloc(
		        sizeof(parquet_filename_range));
		range->keys[0] = start_key;
		range->keys[1] = end_key;
		if (len > 1) {
			range->keys[0] = i == 0
			    ? start_key
			    : get_key(filenames[i], START_KEY);
			range->keys[1] = i == (len - 1)
			    ? end_key
			    : get_key(filenames[i], END_KEY);
		}

		range->filename = filenames[i];

		log_debug("file start_key: %lu, file end_key: %lu",
		    range->keys[0], range->keys[1]);

		range_vec.push_back(range);
	}

	if (!range_vec.empty()) {
		// Push NULL as terminate
		range_vec.push_back(NULL);
		parquet_filename_range **ranges =
		    (parquet_filename_range **) nng_alloc(
		        sizeof(parquet_filename_range) * range_vec.size());
		copy(range_vec.begin(), range_vec.end(), ranges);

		nng_free(filenames, len);
		return ranges;
	}

	nng_free(filenames, len);
	return NULL;
}

bool
parquet_get_key_span(
    const char **topicl, uint32_t sz, uint64_t **key_span, uint64_t **sums)
{
	*key_span = (uint64_t *) nng_alloc(sz * 2 * sizeof(uint64_t));
	*sums     = (uint64_t *) nng_alloc(sz * sizeof(uint64_t));
	if (!*key_span || !*sums) {
		if (*key_span)
			nng_free(*key_span, sz * 2 * sizeof(uint64_t));
		if (*sums)
			nng_free(*sums, sz * sizeof(uint64_t));
		log_error("malloc memory failed!");
		return false; // allocation failed
	}
	void *elem = NULL;
	memset(*key_span, 0, sz * 2 * sizeof(uint64_t));
	memset(*sums, 0, sz * sizeof(uint64_t));

	pthread_mutex_lock(&parquet_queue_mutex);

	for (int idx = 0; idx < (int) sz; ++idx) {
		char    *first_file       = NULL;
		char    *last_file        = NULL;
		uint64_t file_key_span[2] = { 0 };
		auto     queue = file_manager.fetch_queue(topicl[idx]);

		if (NULL != queue) {

			FOREACH_QUEUE(*queue, elem)
			{
				if (elem) {
					if (!first_file) // Only set at the
					                 // first time
						first_file = (char *) elem;
					last_file = (char *) elem;
				}
			}
			if (first_file) {
				get_range(first_file, (*key_span) + 2 * idx);
			}
			if (last_file) {
				get_range(last_file, file_key_span);
			}
			(*key_span)[2 * idx + 1] = file_key_span[1];
			(*sums)[idx] = file_manager.get_queue_sum(topicl[idx]);
		}
	}

	pthread_mutex_unlock(&parquet_queue_mutex);
	return true;
}

void
parquet_free_key_span(uint64_t *key_span, uint64_t *sums, uint32_t sz)
{
	if (key_span) {
		nng_free(key_span, sz * 2 * sizeof(uint64_t));
	}
	if (sums) {
		nng_free(sums, sz * sizeof(uint64_t));
	}
}

parquet_data_ret *
someip_parquet_read_file(conf_parquet *conf, const char *filename,
    uint64_t start_key, uint64_t end_key)
{
	if (conf == nullptr || filename == nullptr || start_key > end_key) return nullptr;
	uint64_t keys[] = { start_key, end_key };
	parquet_data_ret *ret = parquet_read_span_by_column(
	    conf, filename, keys, nullptr, 0, true);
	return ret;
}

void
someip_parquet_ret_free(parquet_data_ret *data)
{
	if (data != nullptr) {
		someip_batch_free(data->someip_data);
		nng_free(data, sizeof(*data));
	}
}

parquet_data_ret **
parquet_get_data_packets_in_range_by_column(parquet_filename_range *range,
    const char *topic, const char **schema, uint16_t schema_len,
    uint32_t *size)
{

	conf_parquet *conf = file_manager.fetch_conf(topic);
	if (conf == NULL || !conf->enable) {
		log_debug("Parquet %s is not ready or not launch!", topic);
		log_error("Parquet *** is not ready or not launch!");
		return NULL;
	}

	if (!range || !size) {
		log_error("range && size should not be NULL");
		return NULL;
	}

	parquet_data_ret **rets = NULL;

	if (range->filename) {
		// Search only one file
		parquet_data_ret *ret = parquet_read_span_by_column(conf, 
		    range->filename, range->keys, schema, schema_len);
		if (ret) {
			rets = (parquet_data_ret **) nng_alloc(
			    sizeof(parquet_data_ret *) * 1);
			log_debug("read span size: 1");
			*size = 1;
			*rets = ret;
		} else {
			return NULL;
		}

	} else {
		// Search multiple files
		vector<parquet_data_ret *> ret_vec;
		uint32_t                   len       = 0;
		uint64_t                   start_key = range->keys[0];
		uint64_t                   end_key   = range->keys[1];

		log_debug("topic: %s, start_key: %lu, end_key: %lu", topic, start_key, end_key);

		log_info("topic: ***, start_key: %lu, end_key: %lu", start_key, end_key);
		const char **filenames =
		    parquet_find_span(topic, start_key, end_key, &len);

		for (uint32_t i = 0; i < len; i++) {
			log_debug("filename: %s", filenames[i]);

			uint64_t keys[2];
			keys[0] = start_key;
			keys[1] = end_key;
			if (len > 1) {
				keys[0] = i == 0
				    ? start_key
				    : get_key(filenames[i], START_KEY);
				keys[1] = i == (len - 1)
				    ? end_key
				    : get_key(filenames[i], END_KEY);
			}

			log_debug("file start_key: %lu, file end_key: %lu",
			    keys[0], keys[1]);

			auto ret = parquet_read_span_by_column(conf,
			    filenames[i], keys, schema, schema_len);

			ret_vec.push_back(ret);
			nng_strfree((char *) filenames[i]);
		}
		nng_free(filenames, len);

		if (!ret_vec.empty()) {
			rets = (parquet_data_ret **) nng_alloc(
			    sizeof(parquet_data_ret *) * ret_vec.size());
			copy(ret_vec.begin(), ret_vec.end(), rets);
			*size = ret_vec.size();
		}
	}

	return rets;
}
