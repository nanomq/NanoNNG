#include "core/nng_impl.h"

#include "nng/supplemental/nanolib/nanolib.h"
#include "nng/exchange/exchange.h"
#include "nng/nng.h"
#include "nng/supplemental/nanolib/acl_conf.h"
#include "nng/supplemental/nanolib/cJSON.h"
#include "nng/supplemental/nanolib/conf.h"
#include "nng/supplemental/nanolib/cvector.h"
#include "nng/supplemental/nanolib/file.h"
#include "nng/supplemental/nanolib/hocon.h"
#include "nng/supplemental/nanolib/log.h"
#include "nng/supplemental/nanolib/topics.h"
#include "nng/supplemental/nanolib/ringbuffer.h"
#include "supplemental/base64/base64.h"
#include <ctype.h>
#include <limits.h>
#include <string.h>


#if defined(SUPP_LICENSE_STD) || defined(SUPP_PARQUET)
#include "supplemental/aes/aes.h"
#endif

static const char *gvin = NULL;
static void conf_tls_parse_ver2_base(conf_tls *tls, cJSON *jso_tls);

/* Validate before converting a JSON double to the unsigned bridge count. */
static void
conf_bridge_parallel_parse(conf_bridge_node *node, cJSON *object)
{
	cJSON *value = cJSON_GetObjectItem(object, "max_parallel_processes");
	if (value == NULL) return;
	if (!cJSON_IsNumber(value) || !(value->valuedouble >= 0 &&
	    value->valuedouble <= INT_MAX) ||
	    value->valuedouble != (double) (uint64_t) value->valuedouble) {
		log_error("bridge max_parallel_processes must be a non-negative integer within range");
		node->parallel = UINT64_MAX; /* broker startup rejects this sentinel */
		return;
	}
	/* Historically zero leaves the default in place for HOCON. */
	if (value->valuedouble > 0) node->parallel = (uint64_t) value->valuedouble;
}

int
conf_stream_codec_id_from_number(double v, uint8_t *out)
{
	if (out == NULL) {
		return -1;
	}
	if (!(v >= 0x10 && v <= 0x7F) || v != (double) (uint8_t) v) {
		return -1;
	}
	*out = (uint8_t) v;
	return 0;
}

#ifdef SUPP_PARQUET
static char   *g_parquet_runtime_commonkey = NULL;
static nni_mtx g_parquet_commonkey_mutex   = NNI_MTX_INITIALIZER;

static void
conf_parquet_set_runtime_commonkey(const char *commonkey)
{
	nni_mtx_lock(&g_parquet_commonkey_mutex);
	FREE_NONULL(g_parquet_runtime_commonkey);
	if (commonkey != NULL && strlen(commonkey) > 0) {
		g_parquet_runtime_commonkey = nng_strdup(commonkey);
	}
	nni_mtx_unlock(&g_parquet_commonkey_mutex);
}
#endif

typedef struct {
	uint8_t enumerate;
	char   *desc;
} enum_map;
#ifdef ACL_SUPP
static enum_map auth_acl_permit[] = {
	{ ACL_ALLOW, "allow" },
	{ ACL_DENY, "deny" },
	{ -1, NULL },
};

static enum_map auth_deny_action[] = {
	{ ACL_IGNORE, "ignore" },
	{ ACL_DISCONNECT, "disconnect" },
	{ -1, NULL },
};
#endif
static enum_map webhook_encoding[] = {
	{ plain, "plain" },
	{ base64, "base64" },
	{ base62, "base62" },
	{ -1, NULL },
};

static enum_map http_server_auth_type[] = {
	{ BASIC, "basic" },
	{ JWT, "jwt" },
	{ NONE_AUTH, "no_auth" },
	{ -1, NULL },
};

static enum_map compress_type[] = {
	{ UNCOMPRESSED, "uncompressed" },
	{ SNAPPY, "snappy" },
	{ GZIP, "gzip" },
	{ BROTLI, "brotli" },
	{ ZSTD, "zstd" },
	{ LZ4, "lz4" },
	{ -1, NULL },
};

static enum_map encryption_type[] = { { AES_GCM_V1, "aes_gcm_v1" },
	{ AES_GCM_CTR_V1, "aes_gcm_ctr_v1" } };

cJSON *hocon_get_obj(char *key, cJSON *jso);

// Read json value into struct
// use same struct fields and json keys
#define hocon_read_str_base(structure, field, key, jso)                       \
	do {                                                                  \
		cJSON *jso_key = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_key) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		if (cJSON_IsString(jso_key)) {                                \
			if (NULL != jso_key->valuestring) {                   \
				FREE_NONULL((structure)->field);              \
				(structure)->field =                          \
				    nng_strdup(jso_key->valuestring);         \
			}                                                     \
		}                                                             \
	} while (0);

char *
compose_url(char *head, char *address)
{
	size_t url_len = strlen(head) + strlen(address) + 1;
	char  *url     = nng_alloc(url_len + 1);
	snprintf(url, url_len, "%s%s", head, address);
	return url;
}

#define hocon_read_address_base(structure, field, key, head, jso)             \
	do {                                                                  \
		cJSON *jso_key = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_key) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		if (cJSON_IsString(jso_key)) {                                \
			if (NULL != jso_key->valuestring) {                   \
				FREE_NONULL((structure)->field);              \
				(structure)->field =                          \
				    compose_url(head, jso_key->valuestring);  \
			}                                                     \
		}                                                             \
	} while (0);

#define hocon_read_time_base(structure, field, key, jso)                      \
	do {                                                                  \
		cJSON *jso_key = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_key) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		if (cJSON_IsString(jso_key)) {                                \
			if (NULL != jso_key->valuestring) {                   \
				uint64_t seconds = 0;                         \
				get_time(jso_key->valuestring, &seconds);     \
				(structure)->field = seconds;                 \
			}                                                     \
		}                                                             \
	} while (0);

#define hocon_read_time_ms(structure, field, key, jso)                      \
	do {                                                                  \
		cJSON *jso_key = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_key) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		if (cJSON_IsString(jso_key)) {                                \
			if (NULL != jso_key->valuestring) {                   \
				uint64_t msec = 0;                         \
				get_time_ms(jso_key->valuestring, &msec);     \
				(structure)->field = msec;                 \
			}                                                     \
		}                                                             \
	} while (0);

#define hocon_read_size_base(structure, field, key, jso)                      \
	do {                                                                  \
		cJSON *jso_key = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_key) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		if (cJSON_IsString(jso_key)) {                                \
			if (NULL != jso_key->valuestring) {                   \
				get_size(jso_key->valuestring,                \
				    (uint64_t *) (&(structure)->field));      \
			}                                                     \
		} else if (cJSON_IsNumber(jso_key) && jso_key->valuedouble) { \
			(structure)->field = (uint64_t) jso_key->valuedouble; \
		}                                                             \
	} while (0);

#define hocon_read_hex_str_base(structure, field, key, jso)                   \
	do {                                                                  \
		cJSON *jso_key = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_key) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		if (cJSON_IsString(jso_key)) {                                \
			if (NULL != jso_key->valuestring) {                   \
				uint32_t hex = 0;                             \
				sscanf(jso_key->valuestring, "%x", &hex);     \
				(structure)->field = hex;                     \
			}                                                     \
		}                                                             \
	} while (0);

#define hocon_read_bool_base(structure, field, key, jso)                      \
	do {                                                                  \
		cJSON *jso_key = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_key) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		if (cJSON_IsBool(jso_key)) {                                  \
			(structure)->field = cJSON_IsTrue(jso_key);           \
		}                                                             \
	} while (0);

#define hocon_read_num_base(structure, field, key, jso)                       \
	do {                                                                  \
		cJSON *jso_key = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_key) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		if (cJSON_IsNumber(jso_key)) {                                \
			if (jso_key->valuedouble > 0)                         \
				(structure)->field = jso_key->valuedouble;    \
		}                                                             \
	} while (0);

#define hocon_read_enum_base(structure, field, key, jso, map)             \
	{                                                                 \
		do {                                                      \
			cJSON *jso_key = hocon_get_obj(key, jso);         \
			char  *str     = cJSON_GetStringValue(jso_key);   \
			int    index   = 0;                               \
			if (NULL != str) {                                \
				while (NULL != map[index].desc) {         \
					if (0 ==                          \
					    nni_strcasecmp(               \
					        str, map[index].desc)) {  \
						(structure)->field =      \
						    map[index].enumerate; \
						break;                    \
					}                                 \
					index++;                          \
				}                                         \
			}                                                 \
		} while (0);                                              \
	}

#define hocon_read_str_arr_base(structure, field, key, jso)                   \
	do {                                                                  \
		cJSON *jso_arr = cJSON_GetObjectItem(jso, key);               \
		if (NULL == jso_arr) {                                        \
			log_debug("Config %s is not set, use default!", key); \
			break;                                                \
		}                                                             \
		cJSON *elem = NULL;                                           \
		cJSON_ArrayForEach(elem, jso_arr)                             \
		{                                                             \
			if (cJSON_IsString(elem)) {                           \
				cvector_push_back((structure)->field,         \
				    nng_strdup(cJSON_GetStringValue(elem)));  \
			}                                                     \
		}                                                             \
	} while (0);

// Add easier interface
// if struct fields and json key
// are the same use this interface
#define hocon_read_str(structure, key, jso) \
	hocon_read_str_base(structure, key, #key, jso)
#define hocon_read_time(structure, key, jso) \
	hocon_read_time_base(structure, key, #key, jso)
#define hocon_read_size(structure, key, jso) \
	hocon_read_size_base(structure, key, #key, jso)
#define hocon_read_address(structure, key, head, jso) \
	hocon_read_address_base(structure, key, #key, head, jso)
#define hocon_read_num(structure, key, jso) \
	hocon_read_num_base(structure, key, #key, jso)
#define hocon_read_bool(structure, key, jso) \
	hocon_read_bool_base(structure, key, #key, jso)
#define hocon_read_str_arr(structure, key, jso) \
	hocon_read_str_arr_base(structure, key, #key, jso)
#define hocon_read_enum(structure, key, jso, map) \
	hocon_read_enum_base(structure, key, #key, jso, map)
#define hocon_read_hex_str(structure, key, jso) \
	hocon_read_hex_str_base(structure, key, #key, jso)

static char **
string_split(char *str, char sp)
{
	char **ret = NULL;
	char  *p   = str;
	char  *p_b = p;
	while (NULL != (p = strchr(p, sp))) {
		// abc.def.jkl
		cvector_push_back(ret, nng_strndup(p_b, p - p_b));
		p_b = ++p;
	}
	cvector_push_back(ret, nng_strdup(p_b));
	return ret;
}

cJSON *
hocon_get_obj(char *key, cJSON *jso)
{
	cJSON *ret     = jso;
	char **str_vec = string_split(key, '.');

	for (size_t i = 0; i < cvector_size(str_vec); i++) {
		ret = cJSON_GetObjectItem(ret, str_vec[i]);
		nng_strfree(str_vec[i]);
	}

	cvector_free(str_vec);

	return ret;
}

static void
conf_http_server_parse_ver2(conf_http_server *http_server, cJSON *json)
{
	// http server
	cJSON *jso_http_server = cJSON_GetObjectItem(json, "http_server");
	if (jso_http_server) {
		http_server->enable = true;
		if (cJSON_GetObjectItem(jso_http_server, "usernames") != NULL ||
		    cJSON_GetObjectItem(jso_http_server, "passwords") != NULL) {
			log_warn("http_server.usernames/passwords are deprecated "
			         "and ignored; migrate to http_server.users = "
			         "[{ username = \"...\", password = \"...\" }]");
		}
		hocon_read_num(http_server, port, jso_http_server);
		hocon_read_num_base(
		    http_server, parallel, "limit_conn", jso_http_server);
		hocon_read_num_base(
		    http_server, max_body, "max_body", jso_http_server);
		hocon_read_str(http_server, ip_addr, jso_http_server);
		hocon_read_enum(http_server, auth_type, jso_http_server,
		    http_server_auth_type);

		// Credentials are replaced as a whole here: this parse may run on a
		// configuration that already holds credentials, and the file is the
		// only source of truth. Both updates take cred_mtx.
		cJSON *jso_username =
		    cJSON_GetObjectItem(jso_http_server, "username");
		if (jso_username != NULL && !cJSON_IsString(jso_username)) {
			log_warn("http_server.username is not a string, ignored");
			jso_username = NULL;
		}
		cJSON *jso_password =
		    cJSON_GetObjectItem(jso_http_server, "password");
		if (jso_password != NULL && !cJSON_IsString(jso_password)) {
			log_warn("http_server.password is not a string, ignored");
			jso_password = NULL;
		}
		conf_http_server_replace_legacy(http_server,
		    jso_username != NULL ? jso_username->valuestring : NULL,
		    jso_password != NULL ? jso_password->valuestring : NULL);

		cJSON *jso_users =
		    cJSON_GetObjectItem(jso_http_server, "users");
		if (jso_users != NULL) {
			size_t           count = 0;
			conf_http_user **users =
			    conf_http_users_parse(jso_users, &count);
			conf_http_server_set_users(
			    http_server, users, count);
		} else {
			// No `users` key: drop any table left over from an earlier
			// parse of the same configuration.
			conf_http_server_clear_users(http_server);
		}

		conf_jwt *jwt = &(http_server->jwt);
		cJSON *jso_pub_key_file =
		    hocon_get_obj("jwt.public", jso_http_server);

		if (cJSON_IsObject(jso_pub_key_file)) {
			hocon_read_str_base(
			    jwt, public_keyfile, "keyfile", jso_pub_key_file);
			if (file_load_data(jwt->public_keyfile,
			        (void **) &jwt->public_key) > 0) {
				jwt->iss = (char *) nni_plat_file_basename(
				    jwt->public_keyfile);
				jwt->public_key_len = strlen(jwt->public_key);
			}
		}

		cJSON    *jso_tls         = hocon_get_obj("ssl", jso_http_server);
		conf_tls *http_server_tls = &(http_server->tls);
		conf_tls_parse_ver2_base(http_server_tls, jso_tls);
	}
}

static void
conf_basic_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_sys = cJSON_GetObjectItem(jso, "system");
	if (jso_sys) {
		hocon_read_bool(config, daemon, jso_sys);
		hocon_read_num(config, num_taskq_thread, jso_sys);
		hocon_read_num(config, max_taskq_thread, jso_sys);
		cJSON *parallel = cJSON_GetObjectItem(jso_sys, "parallel");
		if (parallel != NULL) {
			double value = parallel->valuedouble;
			if (!cJSON_IsNumber(parallel) || !(value >= 0 && value <= INT_MAX) ||
			    value != (double) (uint32_t) value) {
				log_error("system parallel must be a non-negative integer within range");
				config->parallel = UINT32_MAX; /* rejected by broker startup */
			} else if (value > 0) {
				config->parallel = (uint32_t) value;
			}
		}
		hocon_read_bool_base(
		    config, ipc_internal, "enable_ipc_internal", jso_sys);
		hocon_read_str(config, hook_ipc_url, jso_sys);
		hocon_read_str(config, exchange_ipc_url, jso_sys);
		hocon_read_str(config, cmd_ipc_url, jso_sys);
	}

#ifdef ACL_SUPP
	cJSON *jso_auth = cJSON_GetObjectItem(jso, "auth");
	hocon_read_enum_base(
	    config, acl_nomatch, "no_match", jso_auth, auth_acl_permit);
	hocon_read_enum_base(config, acl_deny_action, "deny_action", jso_auth,
	    auth_deny_action);
	hocon_read_bool(config, allow_anonymous, jso_auth);
	conf_auth *auth = &(config->auths);
	hocon_read_bool(auth, enable, jso_auth);
#endif
	cJSON *jso_mqtt = hocon_get_obj("mqtt", jso);
	if (jso_mqtt) {
		hocon_read_num(config, property_size, jso_mqtt);
		hocon_read_size(config, max_packet_size, jso_mqtt);
		config->client_max_packet_size = config->max_packet_size;
		hocon_read_size(config, client_max_packet_size, jso_mqtt);
		hocon_read_num_base(
		    config, msq_len, "max_mqueue_len", jso_mqtt);
		hocon_read_num_base(
		    config, max_topic_alias, "max_topic_alias", jso_mqtt);
		hocon_read_time_base(
		    config, qos_duration, "retry_interval", jso_mqtt);
		hocon_read_num_base(
		    config, backoff, "keepalive_multiplier", jso_mqtt);

		hocon_read_num(config, max_inflight_window, jso_mqtt);
		hocon_read_time(config, max_awaiting_rel, jso_mqtt);
		hocon_read_time(config, await_rel_timeout, jso_mqtt);
		hocon_read_bool(config, batch_resend, jso_mqtt);
	}
	config->ext_qos_db = nni_zalloc(sizeof(nni_id_map));
	nni_id_map_init((nni_id_map *)config->ext_qos_db, 0, 0, false);

	cJSON *jso_listeners = cJSON_GetObjectItem(jso, "listeners");
	if (jso_listeners) {
		cJSON *jso_tcp = cJSON_GetObjectItem(jso_listeners, "tcp");
		cJSON *tcp_array = hocon_get_obj("tcp", jso_listeners);
		cJSON *tcp_node  = NULL;
		config->enable   = false;

		// parsing for single listener
		if (jso_tcp) {
			hocon_read_address_base(
			    config, url, "bind", "nmq-tcp://", jso_tcp);
			hocon_read_bool_base(
			    config, enable, "enable", jso_tcp);

			config->enable = true;
		}

		// parsing for multiple listener
		cJSON_ArrayForEach(tcp_node, tcp_array)
		{
			conf_tcp *node = NNI_ALLOC_STRUCT(node);

			hocon_read_address_base(
			    node, url, "bind", "nmq-tcp://", tcp_node);
			hocon_read_bool_base(node, enable, "enable", tcp_node);
			if (node->url) {
				cvector_push_back(
				    config->tcp_list.nodes, node);
			} else {
				nng_free(node, sizeof(node));
			}
		}
		config->tcp_list.count = cvector_size(config->tcp_list.nodes);

		cJSON *jso_websocket      = hocon_get_obj("listeners.ws", jso);
		conf_websocket *websocket = &(config->websocket);
		if (NULL == jso_websocket) {
			log_info("Read websocket config failed!");
			websocket->enable = false;
		} else {
			hocon_read_address_base(websocket, url, "bind",
			    "nmq-ws://", jso_websocket);
			websocket->enable = true;
			hocon_read_bool_base(websocket, enable, "enable", jso_websocket);
		}

		conf_tls *tls = &(config->tls);
		if (tls != NULL) {
			cJSON *jso_websocket_tls =
			    hocon_get_obj("listeners.wss", jso);
			if (jso_websocket_tls != NULL) {
				hocon_read_address_base(websocket, tls_url,
				    "bind", "nmq-wss://", jso_websocket_tls);
				websocket->tls_enable = true;
				hocon_read_bool_base(websocket, tls_enable, "enable", jso_websocket_tls);
			} else {
				websocket->tls_enable = false;
			}
			//log_info("websocket tls: %d", websocket->tls_enable);
		}
	}

	conf_http_server_parse_ver2(&(config->http_server), jso);

	return;
}

void
conf_tls_parse_encrypted_key(conf_tls *tls)
{
	if (tls->encrypted_key_b64 != NULL &&
	    strlen(tls->encrypted_key_b64) > 0) {

		if (tls->encrypted_key.buf) {
			nni_free(
			    tls->encrypted_key.buf, tls->encrypted_key.length);
			tls->encrypted_key.buf    = NULL;
			tls->encrypted_key.length = 0;
		}

		size_t   cipher_len = strlen(tls->encrypted_key_b64);
		uint8_t *cipher     = nni_zalloc(cipher_len);
		if (cipher == NULL) {
			log_error("Failed to alloc encrypted_key "
			          "decode buffer");
			return;
		}

		size_t decoded_len =
		    nni_base64_decode((const char *) tls->encrypted_key_b64,
		        cipher_len, cipher, cipher_len);
		if (decoded_len <= 32) {
			log_error(
			    "failed to base64 decode "
			    "tls.encrypted_key, decoded length is too short");
			nni_free(cipher, cipher_len);
			return;
		}

		tls->encrypted_key.buf    = cipher;
		tls->encrypted_key.length = decoded_len;
	} else {
		if (tls->encrypted_key.buf) {
			nni_free(
			    tls->encrypted_key.buf, tls->encrypted_key.length);
			tls->encrypted_key.buf    = NULL;
			tls->encrypted_key.length = 0;
		}
	}
}

static void
conf_tls_parse_ver2_base(conf_tls *tls, cJSON *jso_tls)
{
	size_t len;
	if (jso_tls) {
		tls->enable = true;
		hocon_read_bool(tls, enable, jso_tls);
		hocon_read_str(tls, keyfile, jso_tls);
		hocon_read_str(tls, certfile, jso_tls);
		hocon_read_str_base(tls, cafile, "cacertfile", jso_tls);
		hocon_read_str(tls, key_password, jso_tls);
		hocon_read_bool(tls, verify_peer, jso_tls);
		hocon_read_bool_base(tls, set_fail, "fail_if_no_peer_cert", jso_tls);
		hocon_read_bool(tls, cert_encrypted, jso_tls);
		hocon_read_str(tls, sni, jso_tls);

		hocon_read_str(tls, encrypt_method, jso_tls);
		hocon_read_str_base(
		    tls, encrypted_key_b64, "encrypted_key", jso_tls);

		conf_tls_parse_encrypted_key(tls);

		if (tls->keyfile) {
			if (tls->cert_encrypted == false) {
				len = file_load_data(tls->keyfile, (void **) &tls->key);
				if (len == 0 && tls->enable == true)
					log_warn("Failed to read keyfile %s! tls service may not start", tls->keyfile);
			}
			// if cert_encrypted is true. conf_bridge_parse_cipher will decrypt it.
		} else {
			if (tls->enable)
				log_warn("keyfile %s in config is null!", tls->keyfile);
		}
		if (tls->certfile) {
			if (tls->cert_encrypted == false) {
				len = file_load_data(tls->certfile, (void **) &tls->cert);
				if (len == 0 && tls->enable == true)
					log_warn("Failed to read certfile %s! tls service may not start", tls->certfile);
			}
			// if cert_encrypted is true. conf_bridge_parse_cipher will decrypt it.
		} else {
			if (tls->enable)
				log_warn("certfile %s in config is null!", tls->certfile);
		}

		if (tls->cafile) {
			if (tls->cert_encrypted == false) {
				len = file_load_data(tls->cafile, (void **) &tls->ca);
				if (len == 0 && tls->enable == true)
					log_warn("Failed to read cafile %s! tls service may not start", tls->cafile);
			}
			// if cert_encrypted is true. conf_bridge_parse_cipher will decrypt it.
		} else {
			if (tls->enable)
				log_warn("cafile %s in config is null!", tls->cafile);
		}
	}

	return;
}

static void
conf_tcp_parse_ver2_base(conf_tcp *tcp, cJSON *jso_tcp)
{
	if (jso_tcp) {
		tcp->enable = true;
		hocon_read_bool(tcp, nodelay, jso_tcp);
		hocon_read_bool(tcp, keepalive, jso_tcp);
		hocon_read_bool(tcp, quickack, jso_tcp);
		hocon_read_time(tcp, keepidle, jso_tcp);
		hocon_read_time(tcp, keepintvl, jso_tcp);
		// keepcnt is a packet count (TCP_KEEPCNT), not a duration, so a plain
		// number is the correct form. It was historically parsed as a
		// duration, so a value such as "1000s" is still accepted as a
		// fallback rather than being silently dropped.
		cJSON *jso_keepcnt = cJSON_GetObjectItem(jso_tcp, "keepcnt");
		if (jso_keepcnt != NULL && !cJSON_IsNumber(jso_keepcnt)) {
			log_warn("Config \"keepcnt\" is a packet count, write it as a "
			         "number (e.g. keepcnt = 3), not a duration");
			hocon_read_time(tcp, keepcnt, jso_tcp);
		} else {
			hocon_read_num(tcp, keepcnt, jso_tcp);
		}
		hocon_read_time(tcp, sendtimeo, jso_tcp);
		hocon_read_time(tcp, recvtimeo, jso_tcp);
		hocon_read_str(tcp, bind_interface, jso_tcp);
	}

	return;
}

static void
conf_tls_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_tls = hocon_get_obj("listeners.ssl", jso);
	cJSON *node_array = hocon_get_obj("listeners.ssl", jso);
	cJSON *node_item  = NULL;

	// parsing single listener
	if (jso_tls) {
		conf_tls *tls = &(config->tls);
		hocon_read_address_base(
		    tls, url, "bind", "tls+nmq-tcp://", jso_tls);
		if (tls->url) {
			conf_tls_parse_ver2_base(tls, jso_tls);
			hocon_read_bool(tls, verify_peer, jso_tls);
			hocon_read_bool_base(
			    tls, set_fail, "fail_if_no_peer_cert", jso_tls);
		}
	}

	// parsing for multiple listener
	config->tls_list.nodes = NULL;
	cJSON_ArrayForEach(node_item, node_array)
	{
		conf_tls *node = NNI_ALLOC_STRUCT(node);

		hocon_read_address_base(
		    node, url, "bind", "tls+nmq-tcp://", node_item);
		if (node->url) {
			conf_tls_parse_ver2_base(node, node_item);
			hocon_read_bool(node, verify_peer, node_item);
			hocon_read_bool_base(
			    node, set_fail, "fail_if_no_peer_cert", node_item);
			cvector_push_back(config->tls_list.nodes, node);
		} else {
			nng_free(node, sizeof(node));
		}
	}
	config->tls_list.count = cvector_size(config->tls_list.nodes);

	return;
}

static void
conf_sqlite_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_sqlite = cJSON_GetObjectItem(jso, "sqlite");
	if (jso_sqlite) {
		conf_sqlite *sqlite = &(config->sqlite);
		sqlite->enable      = true;
		hocon_read_num(sqlite, disk_cache_size, jso_sqlite);
		hocon_read_str(sqlite, mounted_file_path, jso_sqlite);
		hocon_read_num(sqlite, flush_mem_threshold, jso_sqlite);
	}

	return;
}

#if defined(ENABLE_LOG)
static void
conf_log_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_log = cJSON_GetObjectItem(jso, "log");

	if (jso_log) {
		conf_log *log            = &(config->log);
		cJSON    *jso_log_to     = hocon_get_obj("to", jso_log);
		cJSON    *jso_log_to_ele = NULL;
		cJSON_ArrayForEach(jso_log_to_ele, jso_log_to)
		{
			if (!strcmp("file",
			        cJSON_GetStringValue(jso_log_to_ele))) {
				log->type |= LOG_TO_FILE;
			} else if (!strcmp("console",
			               cJSON_GetStringValue(jso_log_to_ele))) {
				log->type |= LOG_TO_CONSOLE;
			} else if (!strcmp("syslog",
			               cJSON_GetStringValue(jso_log_to_ele))) {
				log->type |= LOG_TO_SYSLOG;
			} else if (!strcmp("uds",
			               cJSON_GetStringValue(jso_log_to_ele))) {
				log->type |= LOG_TO_UDS;
			} else {
				log_error("Unsupport log to");
			}
		}

		cJSON *jso_log_level = hocon_get_obj("level", jso_log);
		int    rv = log_level_num(cJSON_GetStringValue(jso_log_level));
		if (-1 != rv) {
			log->level = rv;
		} else {
			log->level = NNG_LOG_ERROR;
		}

		hocon_read_str(log, uds_addr, jso_log);
		if (0 != (log->type & LOG_TO_UDS)) {
			if (!log->uds_addr) {
				log_error("uds is enable but uds_addr is NULL!");
			}
		}

		hocon_read_str(log, dir, jso_log);
		hocon_read_str(log, file, jso_log);
		cJSON *jso_log_rotation = hocon_get_obj("rotation", jso_log);
		hocon_read_size_base(
		    log, rotation_sz, "size", jso_log_rotation);
		hocon_read_num_base(
		    log, rotation_count, "count", jso_log_rotation);
	}
	return;
}
#endif

webhook_event
get_webhook_event_ver2(const char *hook_event)
{
	if (nni_strcasecmp("on_client_connect", hook_event) == 0) {
		return CLIENT_CONNECT;
	} else if (nni_strcasecmp("on_client_connack", hook_event) == 0) {
		return CLIENT_CONNACK;
	} else if (nni_strcasecmp("on_client_connected", hook_event) == 0) {
		return CLIENT_CONNECTED;
	} else if (nni_strcasecmp("on_client_disconnected", hook_event) == 0) {
		return CLIENT_DISCONNECTED;
	} else if (nni_strcasecmp("on_client_subscribe", hook_event) == 0) {
		return CLIENT_SUBSCRIBE;
	} else if (nni_strcasecmp("on_client_unsubscribe", hook_event) == 0) {
		return CLIENT_UNSUBSCRIBE;
	} else if (nni_strcasecmp("on_session_subscribed", hook_event) == 0) {
		return SESSION_SUBSCRIBED;
	} else if (nni_strcasecmp("on_session_unsubscribed", hook_event) ==
	    0) {
		return SESSION_UNSUBSCRIBED;
	} else if (nni_strcasecmp("on_session_terminated", hook_event) == 0) {
		return SESSION_TERMINATED;
	} else if (nni_strcasecmp("on_message_publish", hook_event) == 0) {
		return MESSAGE_PUBLISH;
	} else if (nni_strcasecmp("on_message_delivered", hook_event) == 0) {
		return MESSAGE_DELIVERED;
	} else if (nni_strcasecmp("on_message_acked", hook_event) == 0) {
		return MESSAGE_ACKED;
	}
	return UNKNOWN_EVENT;
}

static void
webhook_action_parse_ver2(cJSON *object, conf_web_hook_rule *hook_rule)
{
	cJSON *action = cJSON_GetObjectItem(object, "event");
	if (cJSON_IsString(action)) {
		const char *act_val = cJSON_GetStringValue(action);
		hook_rule->action   = nng_strdup(act_val);
		hook_rule->event    = get_webhook_event_ver2(act_val);
	} else {
		hook_rule->action = NULL;
	}
	cJSON *topic = cJSON_GetObjectItem(object, "topic");
	if (cJSON_IsString(topic)) {
		const char *topic_str = cJSON_GetStringValue(topic);
		hook_rule->topic      = nng_strdup(topic_str);
	} else {
		hook_rule->topic = NULL;
	}
}

static void
conf_web_hook_parse_rules_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_webhook_rules = hocon_get_obj("webhook.events", jso);
	cJSON *jso_webhook_rule  = NULL;

	conf_web_hook *webhook = &(config->web_hook);
	webhook->rules         = NULL;

	cJSON_ArrayForEach(jso_webhook_rule, jso_webhook_rules)
	{
		conf_web_hook_rule *hook_rule = NNI_ALLOC_STRUCT(hook_rule);
		webhook_action_parse_ver2(jso_webhook_rule, hook_rule);
		cvector_push_back(webhook->rules, hook_rule);
		webhook->rule_count = cvector_size(webhook->rules);
	}

	return;
}

static void
conf_pre_session_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *node_array = hocon_get_obj("preset.session", jso);
	cJSON *node_item  = NULL;

	config->bridge.nodes       = NULL;
	cJSON_ArrayForEach(node_item, node_array)
	{
		if (nng_strcasecmp(node_item->string, "cache") == 0) {
		} else {
			conf_session_node *node = NNI_ALLOC_STRUCT(node);
			conf_session_node_init(node);
			conf_session_node_parse(node, node_item);
			cvector_push_back(config->pre_sessions.nodes, node);
		}
	}

	config->pre_sessions.count = cvector_size(config->pre_sessions.nodes);

	return;
}

static void
conf_webhook_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_webhook = cJSON_GetObjectItem(jso, "webhook");
	if (jso_webhook) {
		conf_web_hook *webhook = &(config->web_hook);
		webhook->enable        = true;
		hocon_read_bool(webhook, enable, jso_webhook);
		hocon_read_str(webhook, url, jso_webhook);
		cJSON *webhook_headers = hocon_get_obj("headers", jso_webhook);
		cJSON *webhook_header  = NULL;
		cJSON_ArrayForEach(webhook_header, webhook_headers)
		{
			conf_http_header *config_header =
			    NNI_ALLOC_STRUCT(config_header);
			config_header->key =
			    nng_strdup(webhook_header->string);
			config_header->value =
			    nng_strdup(webhook_header->valuestring);
			cvector_push_back(webhook->headers, config_header);
		}
		webhook->header_count = cvector_size(webhook->headers);

		hocon_read_enum_base(webhook, encode_payload, "body.encoding",
		    jso_webhook, webhook_encoding);
		hocon_read_num_base(
		    webhook, pool_size, "pool_size", jso_webhook);
		hocon_read_num_base(
		    webhook, cancel_timeout, "cancel_timeout", jso_webhook);
		hocon_read_num(webhook, ex_lmq_size, jso_webhook);
#if defined(SUPP_STREAM_PLUGIN)
		webhook->ex_lmq_size_configured =
		    cJSON_GetObjectItem(jso_webhook, "ex_lmq_size") != NULL;
#endif
		cJSON    *jso_webhook_tls = hocon_get_obj("ssl", jso_webhook);
		conf_tls *webhook_tls     = &(webhook->tls);
		conf_tls_parse_ver2_base(webhook_tls, jso_webhook_tls);
		conf_web_hook_parse_rules_ver2(config, jso);
	}

	return;
}

#ifdef SUPP_LICENSE_STD
static void
conf_auth_parse_cipher(conf_auth *auth, const char *key)
{
	if (!auth->enable) {
		return;
	}
	for (int i = 0; i<(int)auth->count; ++i) {
		char *password = auth->passwords[i];
		if (!password)
			continue;
		char * cipher = nng_alloc(sizeof(char) * strlen(password));
		size_t cipher_sz;
		cipher_sz = nni_base64_decode((const char*)password,
				strlen(password), (uint8_t *)cipher, strlen(password));
		if (cipher_sz <= 32) {
			nng_free(cipher, cipher_sz);
			log_error("failed to base64 decode auth.password");
		} else {
			int   plain_sz;
			const char *method =
			    aes_gcm_get_method_by_key_len(strlen(key));
			uint8_t *plain = nni_aes_gcm_decrypt(
			    (uint8_t *) cipher, cipher_sz, (uint8_t *) key,
			    strlen(key), &plain_sz, method);
			nng_free(cipher, cipher_sz);
			if (plain == NULL || plain_sz == 0) {
				log_error("failed to decrypt auth.password");
			} else {
				nng_free(password, strlen(password));
				auth->passwords[i] = plain;
				log_trace("auth.password: %s", plain);
			}
		}
	}
}

static void
conf_http_server_parse_password_cipher(
    char **password, const char *key, const char *name)
{
	char       *cipher;
	char       *plain;
	const char *method;
	size_t      password_len;
	size_t      cipher_sz;
	int         plain_sz = 0;

	if (password == NULL || *password == NULL || (*password)[0] == '\0') {
		return;
	}
	if (key == NULL) {
		log_error("failed to decrypt %s: AES key is NULL", name);
		return;
	}

	password_len = strlen(*password);
	cipher       = nng_alloc(password_len + 1);
	if (cipher == NULL) {
		log_error("failed to alloc cipher for %s sz%zu", name,
		    password_len);
		return;
	}
	cipher_sz = nni_base64_decode(*password, password_len,
	    (uint8_t *) cipher, password_len);
	if (cipher_sz == (size_t) -1 || cipher_sz <= 32) {
		log_error("failed to base64 decode %s sz%zu", name, cipher_sz);
		nng_free(cipher, password_len + 1);
		return;
	}

	method = aes_gcm_get_method_by_key_len(strlen(key));
	plain  = (char *) nni_aes_gcm_decrypt((uint8_t *) cipher,
	     (int) cipher_sz, (uint8_t *) key, strlen(key), &plain_sz, method);
	nng_free(cipher, password_len + 1);
	if (plain == NULL || plain_sz <= 0) {
		log_error("failed to decrypt %s", name);
		return;
	}

	nng_free(*password, password_len);
	*password = plain;
	log_trace("%s decrypted", name);
}

void
conf_http_server_decrypt_password(char **password, const char *key)
{
	conf_http_server_parse_password_cipher(
	    password, key, "http_server.password");
}

void
conf_http_server_decrypt_users(
    conf_http_user **users, size_t count, const char *key)
{
	if (users == NULL) {
		return;
	}
	for (size_t i = 0; i < count; i++) {
		char name[64];

		if (users[i] == NULL) {
			continue;
		}
		snprintf(name, sizeof(name),
		    "http_server.users[%zu].password", i);
		conf_http_server_parse_password_cipher(
		    &users[i]->password, key, name);
	}
}

char *
conf_http_server_encrypt_password(const char *password, const char *key)
{
	uint8_t *cipher;
	char    *encoded;
	size_t   password_len;
	size_t   encoded_len;
	int      cipher_len = 0;

	if (password == NULL || key == NULL) {
		return NULL;
	}
	password_len = strlen(password);
	if (password_len > INT_MAX) {
		log_error("http_server password is too long: %zu", password_len);
		return NULL;
	}

	cipher = nni_aes_gcm_encrypt((uint8_t *) password,
	    (int) password_len, (char *) key, strlen(key), &cipher_len,
	    aes_gcm_get_method_by_key_len(strlen(key)));
	if (cipher == NULL || cipher_len <= 0) {
		log_error("failed to encrypt http_server password");
		return NULL;
	}

	encoded_len = ((size_t) cipher_len + 2) / 3 * 4 + 1;
	encoded     = nng_alloc(encoded_len);
	if (encoded == NULL) {
		nng_free(cipher, cipher_len);
		return NULL;
	}
	if (nni_base64_encode(cipher, cipher_len, encoded, encoded_len) ==
	    (size_t) -1) {
		log_error("failed to base64 encode http_server password");
		nng_free(encoded, encoded_len);
		encoded = NULL;
	}
	nng_free(cipher, cipher_len);
	return encoded;
}

static void
conf_http_server_parse_cipher(conf_http_server *http, const char *key)
{
	if (!http->enable) {
		return;
	}

	conf_http_server_decrypt_password(&http->password, key);
	conf_http_server_decrypt_users(
	    http->users, http->users_count, key);
}
#endif

static void
conf_auth_parse_ver2(conf *config, cJSON *jso)
{
	conf_auth *auth = &(config->auths);
	cJSON     *ele  = NULL;
	auth->enable    = true;

	hocon_read_bool(auth, enable, jso);
	cJSON_ArrayForEach(ele, jso)
	{
		if (cJSON_IsString(ele)) {
			cvector_push_back(
			    auth->usernames, nng_strdup(ele->string));
			cvector_push_back(auth->passwords, nng_strdup(ele->valuestring));
		}
	}
	auth->count = cvector_size(auth->usernames);

	return;
}

static void
conf_auth_http_req_parse_ver2(conf_auth_http_req *config, cJSON *jso)
{
	if (jso == NULL)
		return;
	hocon_read_bool(config, enable, jso);
	hocon_read_str(config, url, jso);
	hocon_read_str(config, method, jso);
	nng_mtx_alloc(&config->mtx);
	if (nni_strcasecmp(config->method, "POST") != 0 &&
	    nni_strcasecmp(config->method, "GET") != 0) {
		nng_strfree(config->method);
		config->method = nng_strdup("POST");
	}
	cJSON *jso_headers = hocon_get_obj("headers", jso);
	cJSON *jso_header  = NULL;
	cJSON_ArrayForEach(jso_header, jso_headers)
	{
		conf_http_header *config_header =
		    NNI_ALLOC_STRUCT(config_header);
		config_header->key   = nng_strdup(jso_header->string);
		config_header->value = nng_strdup(jso_header->valuestring);
		cvector_push_back(config->headers, config_header);
	}
	config->header_count = cvector_size(config->headers);

	cJSON *jso_params = hocon_get_obj("params", jso);
	cJSON *jso_param  = NULL;
	cJSON_ArrayForEach(jso_param, jso_params)
	{
		conf_http_param *param = NNI_ALLOC_STRUCT(param);
		param->name            = nng_strdup(jso_param->string);
		char c                 = 0;
		if (1 == sscanf(jso_param->valuestring, "%%%c", &c)) {
			switch (c) {
			case 'A':
				param->type = ACCESS;
				break;
			case 'u':
				param->type = USERNAME;
				break;
			case 'c':
				param->type = CLIENTID;
				break;
			case 'a':
				param->type = IPADDRESS;
				break;
			case 'P':
				param->type = PASSWORD;
				break;
			case 'p':
				param->type = SOCKPORT;
				break;
			case 'C':
				param->type = COMMON_NAME;
				break;
			case 'd':
				param->type = SUBJECT;
				break;
			case 't':
				param->type = TOPIC;
				break;
			case 'm':
				param->type = MOUNTPOINT;
				break;
			case 'r':
				param->type = PROTOCOL;
				break;
			default:
				break;
			}
			cvector_push_back(config->params, param);
		} else {
			nng_strfree(param->name);
			NNI_FREE_STRUCT(param);
		}
	}
	config->param_count = cvector_size(config->params);

	cJSON    *jso_http_req_tls = hocon_get_obj("ssl", jso);
	conf_tls *http_req_tls     = &(config->tls);
	conf_tls_parse_ver2_base(http_req_tls, jso_http_req_tls);
}

static void
conf_auth_http_parse_ver2(conf *config, cJSON *jso)
{
	conf_auth_http *auth_http = &(config->auth_http);

	if (jso) {
		auth_http->enable = true;
		hocon_read_bool(auth_http, enable, jso);
		char *timeout =
		    cJSON_GetStringValue(hocon_get_obj("timeout", jso));
		if (timeout)
			get_time(timeout, &auth_http->timeout);

		char *connect_timeout = cJSON_GetStringValue(
		    hocon_get_obj("connect_timeout", jso));
		if (connect_timeout)
			get_time(connect_timeout, &auth_http->connect_timeout);

		hocon_read_num(auth_http, pool_size, jso);

		char *cache_ttl = cJSON_GetStringValue(
		    hocon_get_obj("cache_ttl", jso));
		if (cache_ttl)
			get_time(cache_ttl, &auth_http->cache_ttl);

		conf_auth_http_req *auth_http_req = &(auth_http->auth_req);
		cJSON *jso_auth_http_req = hocon_get_obj("auth_req", jso);
		conf_auth_http_req_parse_ver2(
		    auth_http_req, jso_auth_http_req);

		conf_auth_http_req *auth_http_super_req =
		    &(auth_http->super_req);
		cJSON *jso_auth_http_super_req =
		    hocon_get_obj("super_req", jso);
		conf_auth_http_req_parse_ver2(
		    auth_http_super_req, jso_auth_http_super_req);
#ifdef ACL_SUPP
		conf_auth_http_req *auth_http_acl_req = &(auth_http->acl_req);
		cJSON *jso_auth_http_acl_req = hocon_get_obj("acl_req", jso);
		conf_auth_http_req_parse_ver2(
		    auth_http_acl_req, jso_auth_http_acl_req);
#endif
	}
	return;
}

static conf_user_property **
conf_bridge_user_property_parse_ver2(cJSON *jso_prop, size_t *sz)
{
	conf_user_property **ups = NULL;
	conf_user_property  *up  = NULL;

	*sz = 0;

	cJSON *jso_up = hocon_get_obj("user_property", jso_prop);

	cJSON *jso_item = NULL;
	cJSON_ArrayForEach(jso_item, jso_up)
	{
		up        = NNI_ALLOC_STRUCT(up);
		up->key   = nni_strdup(jso_item->string);
		up->value = nni_strdup(jso_item->valuestring);
		cvector_push_back(ups, up);
	}

	*sz = cvector_size(ups);
	return ups;
}

static void
conf_bridge_sub_properties_parse_ver2(conf_bridge_node *node, cJSON *jso_prop)
{
	conf_bridge_sub_properties *prop = node->sub_properties =
	    NNI_ALLOC_STRUCT(node->sub_properties);

	conf_bridge_sub_properties_init(prop);
	hocon_read_num(prop, identifier, jso_prop);

	prop->user_property = conf_bridge_user_property_parse_ver2(
	    jso_prop, &prop->user_property_size);
}

static void
conf_bridge_conn_properties_parse_ver2(conf_bridge_node *node, cJSON *jso_prop)
{
	conf_bridge_conn_properties *prop = node->conn_properties =
	    NNI_ALLOC_STRUCT(node->conn_properties);

	conf_bridge_conn_properties_init(prop);

	hocon_read_num(prop, session_expiry_interval, jso_prop);

	// The correct spellings are read first. The historical misspelling
	// ("infomation") is still honoured as a fallback, with a warning, so that
	// configs written against it do not silently stop applying: an unmatched
	// HOCON key is ignored with no diagnostic at all, so a hard rename would
	// fail invisibly. See docs/adr/0003-backward-compatible-config-changes.md.
	if (cJSON_GetObjectItem(jso_prop, "request_problem_information") != NULL) {
		hocon_read_num_base(prop, request_problem_info,
		    "request_problem_information", jso_prop);
	} else if (cJSON_GetObjectItem(
	               jso_prop, "request_problem_infomation") != NULL) {
		log_warn("Config \"request_problem_infomation\" is misspelled and "
		         "deprecated, use \"request_problem_information\"");
		hocon_read_num_base(prop, request_problem_info,
		    "request_problem_infomation", jso_prop);
	}

	if (cJSON_GetObjectItem(jso_prop, "request_response_information") != NULL) {
		hocon_read_num_base(prop, request_response_info,
		    "request_response_information", jso_prop);
	} else if (cJSON_GetObjectItem(
	               jso_prop, "request_response_infomation") != NULL) {
		log_warn("Config \"request_response_infomation\" is misspelled and "
		         "deprecated, use \"request_response_information\"");
		hocon_read_num_base(prop, request_response_info,
		    "request_response_infomation", jso_prop);
	}
	hocon_read_num(prop, receive_maximum, jso_prop);
	hocon_read_num(prop, topic_alias_maximum, jso_prop);
	hocon_read_num(prop, maximum_packet_size, jso_prop);

	prop->user_property = conf_bridge_user_property_parse_ver2(
	    jso_prop, &prop->user_property_size);
}

static void
conf_bridge_conn_will_properties_parse_ver2(
    conf_bridge_node *node, cJSON *jso_prop)
{
	conf_bridge_conn_will_properties *prop = node->will_properties =
	    NNI_ALLOC_STRUCT(node->will_properties);

	conf_bridge_conn_will_properties_init(prop);

	hocon_read_num(prop, payload_format_indicator, jso_prop);
	hocon_read_num(prop, message_expiry_interval, jso_prop);
	hocon_read_num(prop, will_delay_interval, jso_prop);

	hocon_read_str(prop, content_type, jso_prop);
	hocon_read_str(prop, response_topic, jso_prop);
	hocon_read_str(prop, correlation_data, jso_prop);

	prop->user_property = conf_bridge_user_property_parse_ver2(
	    jso_prop, &prop->user_property_size);
}

static char *
split_vin(char *str)
{
	char *after = strstr(str, "${VIN}");
	if (after) {
		*after = '\0';
		after += strlen("${VIN}");
	}
	return after;
}

static char *
concat_str(char *b, const char *m, char *a)
{
	size_t new_len = strlen(b) + strlen(m) + strlen(a) + 1;
	char *new      = nng_alloc(new_len);
	snprintf(new, new_len, "%s%s%s%c", b, m, a, '\0');
	return new;
}

static char *
check_and_replace_vin(char *origin, const char *replace)
{
	char *new        = origin;
	char *vin_before = origin;
	char *vin_after  = NULL;

	if ((vin_after = split_vin(origin)) != NULL) {
		new = concat_str(vin_before, replace, vin_after);
		nng_strfree(origin);
	}

	return new;
}

static void
update_clientid_vin(conf_bridge_node *node, const char *vin)
{
	if (node->clientid) {
		size_t cid_len  = strlen(vin) + strlen(node->clientid) + 1;
		char  *clientid = nng_alloc(cid_len);
		snprintf(
		    clientid, cid_len, "%s%s%c", node->clientid, vin, '\0');
		nng_strfree(node->clientid);
		node->clientid = clientid;
	} else {
		node->clientid = nng_strdup(vin);
	}
}

static void
update_forward_vin(conf_bridge_node *node, const char *vin)
{
	if (node->forwards_list) {
		for (size_t i = 0; i < node->forwards_count; i++) {
			node->forwards_list[i]->remote_topic =
			    check_and_replace_vin(
			        node->forwards_list[i]->remote_topic, vin);
			node->forwards_list[i]->remote_topic_len =
			    strlen(node->forwards_list[i]->remote_topic);
			node->forwards_list[i]->local_topic =
			    check_and_replace_vin(
			        node->forwards_list[i]->local_topic, vin);
			node->forwards_list[i]->local_topic_len =
			    strlen(node->forwards_list[i]->local_topic);
		}
	}
}

static void
update_subscription_vin(conf_bridge_node *node, const char *vin)
{
	if (node->sub_list) {
		for (size_t i = 0; i < node->sub_count; i++) {
			node->sub_list[i]->remote_topic =
			    check_and_replace_vin(
			        node->sub_list[i]->remote_topic, vin);
			node->sub_list[i]->remote_topic_len =
			    strlen(node->sub_list[i]->remote_topic);
		}
	}
}

static void
update_parquet_vin(conf_parquet *parquet)
{
	if (gvin != NULL) {
		if (parquet->file_name_prefix &&
		    0 == nng_strcasecmp(parquet->file_name_prefix, "${VIN}")) {
			nng_strfree(parquet->file_name_prefix);
			parquet->file_name_prefix = nng_strdup(gvin);
		}
	}
}

#define CONF_NODE_CLIENTID 0
#define CONF_NODE_SUBSCRIPTION 1
#define CONF_NODE_FORWARD 2

static void
update_bridge_node_vin(conf_bridge_node *node, int type)
{
	if (gvin != NULL) {

		switch (type) {
		case CONF_NODE_CLIENTID:
			update_clientid_vin(node, gvin);
			break;
		case CONF_NODE_SUBSCRIPTION:
			update_subscription_vin(node, gvin);
			break;
		case CONF_NODE_FORWARD:
			update_forward_vin(node, gvin);
		default:
			break;
		}
	}
}

const char *
conf_get_vin(void)
{
	return gvin;
}

void
conf_free_vin()
{
	nng_strfree((char *) gvin);
}

static void
conf_bridge_connector_parse_ver2(conf_bridge_node *node, cJSON *jso_connector)
{
	if (!jso_connector) {
		log_error("bridge connecter should not be null");
	}
	hocon_read_str_base(node, address, "server", jso_connector);
	hocon_read_num(node, proto_ver, jso_connector);
	hocon_read_str(node, clientid, jso_connector);
	hocon_read_time(node, keepalive, jso_connector);
	hocon_read_time(node, backoff_max, jso_connector);
	hocon_read_bool(node, clean_start, jso_connector);
	hocon_read_bool(node, retry_qos_0, jso_connector);
	hocon_read_bool(node, no_local_v4, jso_connector);
	hocon_read_bool(node, transparent, jso_connector);
	hocon_read_bool(node, enable, jso_connector);
	hocon_read_str(node, username, jso_connector);
	hocon_read_str(node, password, jso_connector);
	hocon_read_bool(node, password_encrypted, jso_connector);
	// if password_encrypted is true. conf_bridge_parse_cipher will decrypt it.

	cJSON    *jso_tls         = hocon_get_obj("ssl", jso_connector);
	conf_tls *bridge_node_tls = &(node->tls);

	conf_tls_parse_ver2_base(bridge_node_tls, jso_tls);
#if defined(SUPP_QUIC)
	if (node->address && strlen(node->address) > 9) {
		if (0 == strncmp("mqtt-quic", node->address, 9))
			bridge_node_tls->enable = true;
	}
#endif

	cJSON    *jso_tcp         = hocon_get_obj("tcp", jso_connector);
	conf_tcp *bridge_node_tcp = &(node->tcp);
	conf_tcp_parse_ver2_base(bridge_node_tcp, jso_tcp);

	cJSON *jso_prop = hocon_get_obj("conn_properties", jso_connector);
	if (jso_prop != NULL) {
		conf_bridge_conn_properties_parse_ver2(node, jso_prop);
	}

	cJSON *jso_will = hocon_get_obj("will", jso_connector);
	hocon_read_str_base(node, will_payload, "payload", jso_will);
	hocon_read_str_base(node, will_topic, "topic", jso_will);
	hocon_read_bool_base(node, will_retain, "retain", jso_will);
	hocon_read_num_base(node, will_qos, "qos", jso_will);

	if (node->will_payload != NULL && node->will_topic != NULL) {
		node->will_flag = true;

		jso_prop = hocon_get_obj("properties", jso_will);
		if (jso_prop != NULL) {
			conf_bridge_conn_will_properties_parse_ver2(
			    node, jso_prop);
		}
	} else {
		node->will_flag = false;
	}
}

#if defined(SUPP_QUIC)
static void
conf_bridge_quic_parse_ver2(conf_bridge_node *node, cJSON *jso_bridge_node)
{
	hocon_read_time_base(
	    node, qkeepalive, "quic_keepalive", jso_bridge_node);
	hocon_read_time_base(
	    node, qidle_timeout, "quic_idle_timeout", jso_bridge_node);
	hocon_read_time_base(
	    node, qdiscon_timeout, "quic_discon_timeout", jso_bridge_node);
	hocon_read_time_base(node, qsend_idle_timeout,
	    "quic_send_idle_timeout", jso_bridge_node);
	hocon_read_time_ms(
	    node, qinitial_rtt_ms, "quic_initial_rtt_ms", jso_bridge_node);
	hocon_read_time_ms(
	    node, qmax_ack_delay_ms, "quic_max_ack_delay_ms", jso_bridge_node);
	if (node->qmax_ack_delay_ms > 16000) {
		node->qmax_ack_delay_ms = 16000;
		log_warn("max ack delay ms is too large, reset to 16000ms");
	}
	hocon_read_time_base(
	    node, qconnect_timeout, "quic_handshake_timeout", jso_bridge_node);
	hocon_read_bool_base(node, quic_0rtt, "quic_0rtt", jso_bridge_node);
	hocon_read_bool_base(
	    node, multi_stream, "quic_multi_stream", jso_bridge_node);
	hocon_read_bool_base(
	    node, qos_first, "quic_qos_priority", jso_bridge_node);
	node->qcongestion_control = 0; // only support cubic
	                               // char *cc = cJSON_GetStringValue(
	//     cJSON_GetObjectItem(jso_bridge_node, "congestion_control"));
	// if (NULL != cc) {
	// 	if (0 == nng_strcasecmp(cc, "bbr")) {
	// 		node->qcongestion_control = 1;
	// 	} else if (0 == nng_strcasecmp(cc, "cubic")) {
	// 		node->qcongestion_control = 0;
	// 	} else {
	// 		node->qcongestion_control = 1;
	// 		log_error("unsupport congestion control "
	// 		         "algorithm, use "
	// 		         "default bbr!");
	// 	}
	// } else {
	// 	node->qcongestion_control = 1;
	// 	log_error("Unsupport congestion control algorithm, use "
	// 	         "default bbr!");
	// }
}
#endif

void
conf_session_node_parse(conf_session_node *node, cJSON *obj)
{
	node->name = nng_strdup(obj->string);
	hocon_read_str(node, clientid, obj);
	cJSON *subscriptions = hocon_get_obj("topic", obj);

	cJSON *subscription = NULL;
	cJSON_ArrayForEach(subscription, subscriptions)
	{
		topics *s = NNI_ALLOC_STRUCT(s);
		s->retain = NO_RETAIN;
		s->nolocal = true;
		hocon_read_str(s, remote_topic, subscription);
		hocon_read_num(s, qos, subscription);
		cJSON *jso_key = cJSON_GetObjectItem(subscription, "retain");
		if (cJSON_IsNumber(jso_key) &&
		    (jso_key->valuedouble == 0 || jso_key->valuedouble == 1)) {
			s->retain = jso_key->valuedouble;
		}
		hocon_read_num(s, retain_as_published, subscription);
		hocon_read_num(s, retain_handling, subscription);
		s->remote_topic_len = strlen(s->remote_topic);
		s->stream_id = 0;
		hocon_read_num(s, stream_id, subscription);
		cvector_push_back(node->sub_list, s);
	}
	node->sub_count = cvector_size(node->sub_list);
}

void
conf_nng_pnode_parse(
    conf_nng_pub_node *node, cJSON *obj)
{
	node->name = nng_strdup(obj->string);
	hocon_read_bool(node, enable, obj);
	hocon_read_str(node, clientid, obj);
	hocon_read_str(node, pub_url, obj);
	cJSON *forward = NULL;
	cJSON *forwards = hocon_get_obj("forwards", obj);
	cJSON_ArrayForEach(forward, forwards)
	{
		topics *s = NNI_ALLOC_STRUCT(s);
		s->retain = NO_RETAIN;
		s->qos    = NO_QOS;
		hocon_read_str(s, remote_topic, forward);
		hocon_read_str(s, local_topic, forward);
		hocon_read_str(s, nng_delimiter, forward);
	
		cJSON *jso_key2 = cJSON_GetObjectItem(forward, "qos");
		if (cJSON_IsNumber(jso_key2) &&
		    (jso_key2->valuedouble == 0 || jso_key2->valuedouble == 1 ||
			 jso_key2->valuedouble == 2)) {
			s->qos = jso_key2->valuedouble;
		} else {
			if (jso_key2 != NULL)
				log_warn("invalid qos level detected in pub list");
		}
		if (s->remote_topic)
			s->remote_topic_len = strlen(s->remote_topic);
		if (s->local_topic)
			s->local_topic_len  = strlen(s->local_topic);
		if (s->nng_delimiter)
			s->nng_delimiter_len = strlen(s->nng_delimiter);
		cvector_push_back(node->pub_list, s);
	}
	node->forwards_count = cvector_size(node->pub_list);
}

void
conf_nng_snode_parse(
    conf_nng_sub_node *node, cJSON *obj)
{
	node->name = nng_strdup(obj->string);
	hocon_read_bool(node, enable, obj);
	hocon_read_str(node, clientid, obj);
	hocon_read_str(node, sub_url, obj);
	cJSON *subscriptions = hocon_get_obj("subscription", obj);
	cJSON *subscription = NULL;
	cJSON_ArrayForEach(subscription, subscriptions)
	{
		topics *s = NNI_ALLOC_STRUCT(s);
		s->retain = NO_RETAIN;
		s->qos    = NO_QOS;
		hocon_read_str(s, remote_topic, subscription);
		hocon_read_str(s, local_topic, subscription);
		hocon_read_str(s, nng_delimiter, subscription);

		cJSON *jso_key2 = cJSON_GetObjectItem(subscription, "qos");
		if (cJSON_IsNumber(jso_key2) &&
		    (jso_key2->valuedouble == 0 || jso_key2->valuedouble == 1 ||
			 jso_key2->valuedouble == 2)) {
			s->qos = jso_key2->valuedouble;
		} else {
			if (jso_key2 != NULL)
				log_warn("invalid qos level detected in sub list");
		}
		if (s->remote_topic)
			s->remote_topic_len = strlen(s->remote_topic);
		if (s->local_topic)
			s->local_topic_len  = strlen(s->local_topic);
		if (s->nng_delimiter)
			s->nng_delimiter_len = strlen(s->nng_delimiter);
		cvector_push_back(node->sub_list, s);
	}
	node->inwards_count = cvector_size(node->sub_list);
}

void
conf_bridge_node_parse(
    conf_bridge_node *node, conf_sqlite *bridge_sqlite, cJSON *obj)
{
	// sock name max at 64 bytes
	node->name = nng_strndup(obj->string, 64);
	node->enable = true;	// from 0.23.3, enable option returned.
	conf_bridge_connector_parse_ver2(node, obj);
	node->sqlite = bridge_sqlite;
#if defined(SUPP_QUIC)
	conf_bridge_quic_parse_ver2(node, obj);
#endif

	cJSON *forwards = hocon_get_obj("forwards", obj);

	cJSON *forward = NULL;
	cJSON_ArrayForEach(forward, forwards)
	{
		topics *s             = NNI_ALLOC_STRUCT(s);
		s->retain             = NO_RETAIN;
		s->qos                = NO_QOS;
		s->max_send_queue_len = 0;
		s->topic_lmq          = NULL;
		hocon_read_str(s, remote_topic, forward);
		hocon_read_str(s, local_topic, forward);
		hocon_read_str(s, prefix, forward);
		hocon_read_str(s, suffix, forward);
		hocon_read_num(s, max_send_queue_len, forward);
		// only forwards has a unique lmq for each topic
		if (s->max_send_queue_len > 0) {
			if (nng_lmq_alloc(&s->topic_lmq, s->max_send_queue_len) != 0) {
				log_error("Failed to allocate topic_lmq for forward topic");
				s->max_send_queue_len = 0;
				s->topic_lmq = NULL;
			}
		}
		if (s->suffix != NULL) {
			s->suffix_len = strlen(s->suffix);
			if (strstr(s->suffix, "+") != NULL ||
			    strstr(s->suffix, "#") != NULL) {
				log_error(
				    "No wildcard +/# should be contained in "
				    "prefix/suffix in forward rules.");
				break;
			}
		}

		if (s->prefix != NULL) {
			if (strstr(s->prefix, "+") != NULL ||
			    strstr(s->prefix, "#") != NULL) {
				log_error(
				    "No wildcard +/# should be contained in "
				    "prefix/suffix in forward rules.");
				break;
			}
			s->prefix_len = strlen(s->prefix);
		}

		cJSON *jso_key = cJSON_GetObjectItem(forward, "retain");
		if (cJSON_IsNumber(jso_key) &&
		    (jso_key->valuedouble == 0 || jso_key->valuedouble == 1)) {
			s->retain = jso_key->valuedouble;
		}
		cJSON *jso_key2 = cJSON_GetObjectItem(forward, "qos");
		if (cJSON_IsNumber(jso_key2) &&
		    (jso_key2->valuedouble == 0 || jso_key2->valuedouble == 1 ||
			 jso_key2->valuedouble == 2)) {
			s->qos = jso_key2->valuedouble;
		} else {
			if (jso_key2 != NULL)
				log_warn("invalid qos level detected in forwarding list");
		}
		if (!s->remote_topic || !s->local_topic) {
			log_warn("remote_topic/local_topic not found");
			if (s->remote_topic) {
				nng_strfree(s->remote_topic);
			} else if (s->local_topic) {
				nng_strfree(s->local_topic);
			}
			NNI_FREE_STRUCT(s);
			continue;
		}
		if (s->remote_topic)
			s->remote_topic_len = strlen(s->remote_topic);
		if (s->local_topic)
			s->local_topic_len  = strlen(s->local_topic);
		preprocess_topics(s, false);
		cvector_push_back(node->forwards_list, s);
	}
	node->forwards_count = cvector_size(node->forwards_list);

	cJSON *subscriptions = hocon_get_obj("subscription", obj);

	cJSON *subscription = NULL;
	cJSON_ArrayForEach(subscription, subscriptions)
	{
		topics *s  = NNI_ALLOC_STRUCT(s);
		s->retain  = NO_RETAIN;
		s->nolocal = true;
		hocon_read_str(s, remote_topic, subscription);
		hocon_read_str(s, local_topic, subscription);
		hocon_read_num(s, qos, subscription);
		hocon_read_str(s, prefix, subscription);
		hocon_read_str(s, suffix, subscription);
		 if (s->suffix != NULL) {
			 s->suffix_len = strlen(s->suffix);
			 if (strstr(s->suffix, "+") != NULL ||
			     strstr(s->suffix, "#") != NULL) {
				 log_error(
				     "No wildcard +/# should be contained in "
				     "prefix/suffix in forward rules.");
				 break;
			 }
		 }

		 if (s->prefix != NULL) {
			 if (strstr(s->prefix, "+") != NULL ||
			     strstr(s->prefix, "#") != NULL) {
				 log_error(
				     "No wildcard +/# should be contained in "
				     "prefix/suffix in forward rules.");
				 break;
			 }
			 s->prefix_len = strlen(s->prefix);
		 }
		cJSON *jso_key = cJSON_GetObjectItem(subscription, "retain");
		if (cJSON_IsNumber(jso_key) &&
		    (jso_key->valuedouble == 0 || jso_key->valuedouble == 1)) {
			s->retain = jso_key->valuedouble;
		}
		hocon_read_num(s, retain_as_published, subscription);
		hocon_read_num(s, retain_handling, subscription);
		hocon_read_bool(s, nolocal, subscription);
		if (!s->remote_topic || !s->local_topic) {
			log_warn("remote_topic/local_topic not found");
			if (s->remote_topic) {
				nng_strfree(s->remote_topic);
			} else if (s->local_topic) {
				nng_strfree(s->local_topic);
			}
			NNI_FREE_STRUCT(s);
			continue;
		}
		if (s->remote_topic)
			s->remote_topic_len = strlen(s->remote_topic);
		if (s->local_topic)
			s->local_topic_len  = strlen(s->local_topic);

		s->stream_id = 0;
		hocon_read_num(s, stream_id, subscription);
		preprocess_topics(s, true);
		cvector_push_back(node->sub_list, s);
	}
	node->sub_count = cvector_size(node->sub_list);

	cJSON *jso_prop = hocon_get_obj("sub_properties", obj);
	if (jso_prop != NULL) {
		conf_bridge_sub_properties_parse_ver2(node, jso_prop);
	}

	hocon_read_bool_base(node, hybrid, "hybrid_bridging", obj);
	cJSON *hybrid_servers = hocon_get_obj("hybrid_servers", obj);
	cJSON *hybrid_server = NULL;
	cJSON_ArrayForEach(hybrid_server, hybrid_servers)
	{
		cvector_push_back(node->hybrid_servers, strdup(hybrid_server->valuestring));
	}

	conf_bridge_parallel_parse(node, obj);
	update_bridge_node_vin(node, CONF_NODE_SUBSCRIPTION);
	update_bridge_node_vin(node, CONF_NODE_FORWARD);
	hocon_read_num(node, max_recv_queue_len, obj);
	hocon_read_num(node, max_send_queue_len, obj);
	if (node->ctx_msgs == NULL)
		nng_lmq_alloc(&node->ctx_msgs, node->max_send_queue_len);
	hocon_read_num(node, resend_interval, obj);
	hocon_read_num(node, resend_wait, obj);
	hocon_read_num(node, cancel_timeout, obj);
}

#ifdef SUPP_PARQUET
void
conf_bridge_node_parse_cipher_certs(conf_bridge_node *node)
{
	// --- bridge tls certs ---
	size_t len;
	conf_tls *tls = &node->tls;
	if (tls->keyfile) {
		if (tls->cert_encrypted == false) {
			// ignore
		} else {
			len = file_load_aes_decrypt(tls->keyfile,
			    (void **) &tls->key, tls->encrypted_key.buf,
			    tls->encrypted_key.length, tls->encrypt_method);
			if (len == 0) {
				printf("conf: Read encrypted keyfile %s failed!\n", tls->keyfile);
				log_error("Read encrypted keyfile %s failed!", tls->keyfile);
			}
		}
	}

	if (tls->certfile) {
		if (tls->cert_encrypted == false) {
			// ignore
		} else {
			len = file_load_aes_decrypt(tls->certfile,
			    (void **) &tls->cert, tls->encrypted_key.buf,
			    tls->encrypted_key.length, tls->encrypt_method);
			if (len == 0) {
				printf("conf: Read encrypted certfile %s failed!\n", tls->certfile);
				log_error("Read encrypted certfile %s failed!", tls->certfile);
			}
		}
	}

	if (tls->cafile) {
		if (tls->cert_encrypted == false) {
			// ignore
		} else {
			len = file_load_aes_decrypt(tls->cafile,
			    (void **) &tls->ca, tls->encrypted_key.buf,
			    tls->encrypted_key.length, tls->encrypt_method);
			if (len == 0) {
				printf("conf: Read encrypted cafile %s failed!\n", tls->cafile);
				log_error("Read encrypted cafile %s failed!", tls->cafile);
			}
		}
	}
}
#endif

#if defined(SUPP_PARQUET) || defined(SUPP_LICENSE_STD)
void
conf_bridge_node_parse_cipher_password(conf_bridge_node *node, const char *commonkey)
{
	// --- bridge password ---
	if (node->password_encrypted && node->password && strlen(node->password) > 0) {
		char * password = node->password;
		size_t cipher_sz;
		uint8_t *cipher = nng_alloc(sizeof(char) * strlen(password));
		if (!cipher) {
			printf("conf: Failed to alloc cipher. NOMEM\n");
			log_error("Failed to alloc cipher. NOMEM");
			return;
		}
		cipher_sz = nni_base64_decode((const char *) password,
		    strlen(password), cipher, strlen(password));
		if (cipher_sz <= 32) {
			nng_free(cipher, cipher_sz);
			printf("conf: failed to base64 decode bridge.password\n");
			log_error("failed to base64 decode bridge.password");
		} else {
			int   plain_sz;
			const char *method =
			    aes_gcm_get_method_by_key_len(strlen(commonkey));
			char *plain =
			    (char *) nni_aes_gcm_decrypt((uint8_t *) cipher,
			        cipher_sz, (uint8_t *) commonkey,
			        strlen(commonkey), &plain_sz, method);
			nng_free(cipher, cipher_sz);
			if (plain == NULL || plain_sz == 0) {
				printf("conf: failed to decrypt bridge.password\n");
				log_error("failed to decrypt bridge.password");
			} else {
				nng_free(password, strlen(password));
				node->password = plain;
				printf("conf: bridge.password: ****** (%ld)\n", strlen(plain));
				log_info("bridge.password: ****** (%ld)", strlen(plain));
			}
		}
	}
}
#endif

static void
conf_bridge_parse_cipher(conf_bridge *bridge, const char *commonkey, const char *key)
{
#ifdef SUPP_PARQUET
	file_load_set_aes_key(key);
#endif
	for (int i=0; i<(int)bridge->count; i++) {
		conf_bridge_node *node = bridge->nodes[i];
		if (!node)
			continue;
#ifdef SUPP_PARQUET
		conf_bridge_node_parse_cipher_certs(node);
#endif
#if defined(SUPP_PARQUET) || defined(SUPP_LICENSE_STD)
		conf_bridge_node_parse_cipher_password(node, commonkey);
#endif
	}
}

static void
conf_bridge_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *node_array = hocon_get_obj("bridges.mqtt", jso);
	cJSON *node_item  = NULL;

	conf_sqlite *bridge_sqlite = &(config->bridge.sqlite);
	config->bridge.nodes       = NULL;
	cJSON_ArrayForEach(node_item, node_array)
	{
		if (nng_strcasecmp(node_item->string, "cache") == 0) {
			bridge_sqlite->enable = true;
			hocon_read_bool(
				bridge_sqlite, enable, node_item);
			hocon_read_num(
			    bridge_sqlite, disk_cache_size, node_item);
			hocon_read_num(
			    bridge_sqlite, flush_mem_threshold, node_item);
			hocon_read_num(
			    bridge_sqlite, resend_interval, node_item);
			hocon_read_str(
			    bridge_sqlite, mounted_file_path, node_item);
		} else {
			conf_bridge_node *node = NNI_ALLOC_STRUCT(node);
			nng_mtx_alloc(&node->mtx);
			conf_bridge_node_init(node);
			conf_bridge_node_parse(node, bridge_sqlite, node_item);
			cvector_push_back(config->bridge.nodes, node);
			config->bridge_mode = true;
		}
	}

	config->bridge.count = cvector_size(config->bridge.nodes);

	return;
}

static void
conf_nng_proxy_pub_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *node_array = hocon_get_obj("bridges.nng.pub", jso);
	cJSON *node_item  = NULL;

	config->nng_proxy.pub_enable = false;
	config->nng_proxy.pub_count  = 0;

	config->nng_proxy.pnodes   = NULL;
	cJSON_ArrayForEach(node_item, node_array)
	{
		conf_nng_pub_node *node = NNI_ALLOC_STRUCT(node);
		conf_bridge_pnode_init(node);
		conf_nng_pnode_parse(node, node_item);
		cvector_push_back(config->nng_proxy.pnodes, node);
		config->nng_proxy.pub_enable = true;
	}

	config->nng_proxy.pub_count = cvector_size(config->nng_proxy.pnodes);

	return;
}

static void
conf_nng_proxy_sub_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *node_array = hocon_get_obj("bridges.nng.sub", jso);
	cJSON *node_item  = NULL;

	config->nng_proxy.sub_enable = false;
	config->nng_proxy.sub_count  = 0;

	config->nng_proxy.snodes   = NULL;
	cJSON_ArrayForEach(node_item, node_array)
	{
		conf_nng_sub_node *node = NNI_ALLOC_STRUCT(node);
		conf_bridge_snode_init(node);
		conf_nng_snode_parse(node, node_item);
		cvector_push_back(config->nng_proxy.snodes, node);
		config->nng_proxy.sub_enable = true;
	}

	config->nng_proxy.sub_count = cvector_size(config->nng_proxy.snodes);

	return;
}

#if defined(SUPP_PLUGIN)
static void
conf_plugin_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *libs = hocon_get_obj("plugin.libs", jso);
	cJSON *lib  = NULL;

	config->plugin.libs    = NULL;
	config->plugin.path_sz = 0;

	cJSON_ArrayForEach(lib, libs)
	{
		cJSON *jso_path = cJSON_GetObjectItem(lib, "path");
		if (jso_path) {
			if (cJSON_IsString(jso_path)) {
				if (jso_path->valuestring != NULL) {
					conf_plugin_lib *lib =
					    NNI_ALLOC_STRUCT(lib);
					lib->path =
					    nng_strdup(jso_path->valuestring);
					if (lib->path != NULL) {
						cvector_push_back(
						    config->plugin.libs, lib);
					} else {
						NNI_FREE_STRUCT(lib);
						log_error("nng_strdup failed");
					}
				}
			}
		}
	}
	config->plugin.path_sz = cvector_size(config->plugin.libs);

	return;
}

#if defined(SUPP_AI_STREAM) || defined(SUPP_STREAM_PLUGIN)
static void
conf_stream_plugin_destroy(conf_stream_plugin *sp)
{
	if (sp == NULL || sp->nodes == NULL) {
		return;
	}
	for (size_t i = 0; i < sp->count; i++) {
		conf_stream_plugin_node *n = sp->nodes[i];
		if (!n)
			continue;
		nng_strfree(n->path);
		nng_strfree(n->topic);
		nng_strfree(n->name);
		nng_strfree(n->codec_name);
		NNI_FREE_STRUCT(n);
	}
	cvector_free(sp->nodes);
	sp->nodes = NULL;
	sp->count = 0;
}

static void
conf_stream_plugin_parse_ver2(conf *config, cJSON *jso)
{
	conf_stream_plugin_destroy(&config->stream_plugin);
	cJSON *node_obj = hocon_get_obj("stream_plugin", jso);
	cJSON *node_item  = NULL;

	config->stream_plugin.nodes = NULL;
	config->stream_plugin.count = 0;

	if (node_obj == NULL || !cJSON_IsObject(node_obj)) {
		return;
	}

	// Syntax:
	// stream_plugin {
	//   sp0 { path="..."; topic="..."; mode="async" }
	//   sp1 { ... }
	// }
	cJSON_ArrayForEach(node_item, node_obj)
	{
		if (!cJSON_IsObject(node_item)) {
			continue;
		}
		cJSON *jcodec = cJSON_GetObjectItem(node_item, "codec");
#if !defined(SUPP_STREAM_PLUGIN)
		/* Keep source and on_msg libraries out of a codec-only build. */
		if (jcodec == NULL) {
			continue;
		}
#endif
		conf_stream_plugin_node *node = NNI_ALLOC_STRUCT(node);
		if (node == NULL) {
			continue;
		}
		memset(node, 0, sizeof(*node));
		node->mode      = STREAM_PLUGIN_MODE_ASYNC;
		node->queue_cap = 4096;
		node->full_op   = STREAM_PLUGIN_FULL_DROP;

		hocon_read_str(node, path, node_item);
		hocon_read_str(node, topic, node_item);
		hocon_read_str(node, name, node_item);
		// default name from object key
		if (node->name == NULL && node_item->string) {
			node->name = nng_strdup(node_item->string);
		}

		cJSON *jmode = cJSON_GetObjectItem(node_item, "mode");
		if (jmode && cJSON_IsString(jmode) && jmode->valuestring) {
			node->mode = (strcmp(jmode->valuestring, "sync") == 0)
			         ? STREAM_PLUGIN_MODE_SYNC
			         : STREAM_PLUGIN_MODE_ASYNC;
		}
		hocon_read_num(node, queue_cap, node_item);

		cJSON *jfo = cJSON_GetObjectItem(node_item, "full_op");
		if (jfo && cJSON_IsString(jfo) && jfo->valuestring) {
			node->full_op = (strcmp(jfo->valuestring, "block") == 0)
			           ? STREAM_PLUGIN_FULL_BLOCK
			           : STREAM_PLUGIN_FULL_DROP;
		}

		bool codec_invalid = false;
		if (jcodec && cJSON_IsObject(jcodec)) {
			cJSON *jid = cJSON_GetObjectItem(jcodec, "id");
			cJSON *jname = cJSON_GetObjectItem(jcodec, "name");
			if (jname && cJSON_IsString(jname) && jname->valuestring) {
				node->codec_name = nng_strdup(jname->valuestring);
			}
			if (jid == NULL || !cJSON_IsNumber(jid)) {
				log_error(
				    "stream_plugin: codec.id required (integer "
				    "in [16, 127])");
				codec_invalid = true;
			} else {
				double  v  = jid->valuedouble;
				uint8_t id = 0;
				if (conf_stream_codec_id_from_number(v, &id) !=
				    0) {
					log_error(
					    "stream_plugin: codec.id must be "
					    "integer in [16, 127], got %g",
					    v);
					codec_invalid = true;
				} else {
					node->codec_id = id;
				}
			}
		} else if (jcodec != NULL) {
			/* codec is optional for a message-only stream plugin. */
			codec_invalid = true;
		}

		if (codec_invalid || node->path == NULL) {
			if (!codec_invalid) {
				log_error(
				    "stream_plugin: path required");
			}
			if (node->path) nng_strfree(node->path);
			if (node->topic) nng_strfree(node->topic);
			if (node->name) nng_strfree(node->name);
			if (node->codec_name) nng_strfree(node->codec_name);
			NNI_FREE_STRUCT(node);
			continue;
		}

		cvector_push_back(config->stream_plugin.nodes, node);
	}
	config->stream_plugin.count = cvector_size(config->stream_plugin.nodes);
}
#endif

#if defined(SUPP_STREAM_PLUGIN)
static void
conf_stream_inject_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_inject = hocon_get_obj("stream_inject", jso);
	conf_stream_inject *inj = &config->stream_inject;

	// defaults
	inj->enable     = config->stream_plugin.count > 0 || config->exchange.count > 0;
	inj->queue_cap  = 4096;
	inj->worker_num = 1;
	inj->full_op    = STREAM_PLUGIN_FULL_DROP;

	if (jso_inject == NULL || !cJSON_IsObject(jso_inject)) {
		return;
	}

	hocon_read_bool(inj, enable, jso_inject);
	hocon_read_num(inj, queue_cap, jso_inject);
	hocon_read_num(inj, worker_num, jso_inject);

	cJSON *jfo = cJSON_GetObjectItem(jso_inject, "full_op");
	if (jfo && cJSON_IsString(jfo) && jfo->valuestring) {
		if (strcmp(jfo->valuestring, "drop") != 0) {
			log_error("stream_inject.full_op=%s is unsupported, only 'drop' is allowed",
			    jfo->valuestring);
		}
		inj->full_op = STREAM_PLUGIN_FULL_DROP;
	}
	if (inj->queue_cap == 0) {
		inj->queue_cap = 4096;
	}
	if (inj->worker_num == 0) {
		inj->worker_num = 1;
	}
}

#endif
static void
conf_plugin_nodes_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *arr  = hocon_get_obj("plugin.nodes", jso);
	cJSON *item = NULL;

	if (config->plugin_nodes.nodes != NULL) {
		for (size_t i = 0; i < config->plugin_nodes.count; i++) {
			conf_plugin_node *n = config->plugin_nodes.nodes[i];
			if (n == NULL) {
				continue;
			}
			nng_strfree(n->name);
			nng_strfree(n->path);
			NNI_FREE_STRUCT(n);
		}
		cvector_free(config->plugin_nodes.nodes);
		config->plugin_nodes.nodes = NULL;
		config->plugin_nodes.count = 0;
	}

	if (arr == NULL) {
		return;
	}

	cJSON_ArrayForEach(item, arr)
	{
		if (!cJSON_IsObject(item)) {
			continue;
		}
		conf_plugin_node *node = NNI_ALLOC_STRUCT(node);
		if (node == NULL) {
			continue;
		}
		memset(node, 0, sizeof(*node));
		node->enable = true;
		hocon_read_str(node, name, item);
		hocon_read_bool(node, enable, item);
		hocon_read_str(node, path, item);
		if (node->name == NULL) {
			nng_strfree(node->path);
			NNI_FREE_STRUCT(node);
			continue;
		}
		cvector_push_back(config->plugin_nodes.nodes, node);
	}
	config->plugin_nodes.count = cvector_size(config->plugin_nodes.nodes);
}
#endif /* SUPP_PLUGIN */

/**
 * Parse one exchange_client block into node.
 *
 * @return true when the node carries a usable identity, that is a non-empty
 *         name and topic, and the caller may keep it. false when the node has
 *         to be dropped: a node without a name has no REST identity, and a
 *         node without a topic has no key to store and query its data under.
 */
bool
conf_exchange_node_parse(conf_exchange_node *node, cJSON *exchange)
{
	hocon_read_str(node, name, exchange);
	hocon_read_str(node, topic, exchange);
	cJSON *stream_type = cJSON_GetObjectItem(exchange, "streamType");
	if (stream_type != NULL && (!cJSON_IsNumber(stream_type) ||
	        !(stream_type->valuedouble >= 0 && stream_type->valuedouble <= UINT8_MAX) ||
	        stream_type->valuedouble != (uint8_t) stream_type->valuedouble)) {
		log_error("exchange.streamType must be an integer in [0, 255]");
		return false;
	}
	hocon_read_num(node, streamType, exchange);
	hocon_read_num(node, chunk_size, exchange);

	if (node->name == NULL || node->topic == NULL ||
	    node->name[0] == '\0' || node->topic[0] == '\0') {
		log_error("invalid exchange configuration!");
		return (false);
	}

 	// Replace ${VIN} placeholder with the configured VIN.
 	// If VIN isn't configured (gvin == NULL), replace it with an empty string.
	node->topic = check_and_replace_vin(node->topic, gvin ? gvin : "");

	// Substitution can empty the topic (topic = "${VIN}" with no VIN
	// configured), which would leave a node that nothing can be stored or
	// queried under, so validate the final value, not just the raw one.
	if (node->topic[0] == '\0') {
		log_error("invalid exchange configuration!");
		return (false);
	}

	cJSON *rb = hocon_get_obj("ringbus", exchange);

	ringBuffer_node *rb_node = NNI_ALLOC_STRUCT(rb_node);
	if (rb_node == NULL) {
		// A node without a ringbus is still usable.
		return (true);
	}

	rb_node->cap    = 0;
	rb_node->fullOp = 0;

	hocon_read_str(rb_node, name, rb);
	hocon_read_num(rb_node, cap, rb);
	if ((uint64_t)rb_node->cap > (uint64_t)RINGBUFFER_MAX_SIZE) {
		log_error("exchange: ringbuffer: name/cap is exceeding limit");
	}
	hocon_read_num(rb_node, fullOp, rb);

	if (rb_node->name == NULL || rb_node->cap == 0) {
		log_error("exchange: ringbuffer: name/cap not found");
		nng_strfree(rb_node->name);
		NNI_FREE_STRUCT(rb_node);
		// A node without a ringbus is still usable.
		return (true);
	}

	cvector_push_back(node->rbufs, rb_node);
	node->rbufs_sz = cvector_size(node->rbufs);

	return (true);
}

void
conf_exchange_encryption_parse(conf_exchange_encryption *node, cJSON *encryption)
{
	if (!encryption)
		return;
	hocon_read_bool_base(node, enable, "enable", encryption);
	hocon_read_str(node, key, encryption);

	if (node->enable == true && node->key == NULL) {
		log_error("invalid exchange encryption configuration!");
		node->enable = false;
	}
	return;
}
#ifdef SUPP_PARQUET
static void
conf_parquet_parse_fields(conf_parquet *parquet, cJSON *jso_parquet)
{
	hocon_read_bool_base(parquet, enable, "enable", jso_parquet);
	hocon_read_num(parquet, file_count, jso_parquet);
	hocon_read_num(parquet, limit_frequency, jso_parquet);
	hocon_read_size(parquet, file_size, jso_parquet);
	hocon_read_str(parquet, dir, jso_parquet);
	hocon_read_str(parquet, file_name_prefix, jso_parquet);
	hocon_read_str(parquet, tmp_dir, jso_parquet);
	update_parquet_vin(parquet);
	hocon_read_enum_base(parquet, comp_type, "compress", jso_parquet,
	    compress_type);
	hocon_read_num(parquet, compression_level, jso_parquet);
	hocon_read_bool_base(parquet, dictionary, "dictionary", jso_parquet);
	hocon_read_size_base(
	    parquet, data_page_size, "data_page_size", jso_parquet);
	hocon_read_size_base(parquet, dictionary_page_size,
	    "dictionary_page_size", jso_parquet);
	hocon_read_num(parquet, write_batch_size, jso_parquet);
	hocon_read_bool_base(
	    parquet, enable_statistics, "enable_statistics", jso_parquet);
	hocon_read_bool_base(parquet, enable_page_checksum,
	    "enable_page_checksum", jso_parquet);

	cJSON *jso_parquet_encryption =
	    cJSON_GetObjectItem(jso_parquet, "encryption");
	if (jso_parquet_encryption) {
		conf_parquet_encryption *encryption = &(parquet->encryption);
		encryption->enable                  = true;
		hocon_read_str(encryption, key_id, jso_parquet_encryption);
		hocon_read_str(encryption, key, jso_parquet_encryption);
		if (encryption->key) {
			encryption->key_cipher = nng_strdup(encryption->key);
		}
		hocon_read_enum(
		    encryption, type, jso_parquet_encryption, encryption_type);
		hocon_read_bool_base(encryption, plaintext_footer,
		    "plaintext_footer", jso_parquet_encryption);
		if (encryption->type == AES_GCM_CTR_V1) {
			log_error("AES_GCM_CTR_V1 is not available at current,"
			          " Fallback to AES_GCM_V1.");
			encryption->type = AES_GCM_V1;
		}
	}
}

static void
conf_parquet_parse_ver2(conf *config, conf_exchange_node *node, cJSON *jso)
{
	cJSON *jso_parquet = cJSON_GetObjectItem(jso, "parquet");
	if (jso_parquet) {
		conf_parquet *parquet = NNI_ALLOC_STRUCT(parquet);
		conf_parquet_init(parquet);
		node->parquet   = parquet;
		parquet->enable = true;
		conf_parquet_parse_fields(parquet, jso_parquet);
		config->parquet.enable = true;
	} else {
		// Use the default settings. One should be careful when it's free.
		node->parquet = &config->parquet;
	}
	node->parquet->name = nng_strdup(node->name);

	return;
}

static void
conf_parquet_parse_default_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_parquet = cJSON_GetObjectItem(jso, "parquet");
	if (jso_parquet) {
		conf_parquet *parquet = &(config->parquet);
		parquet->enable       = true;
		conf_parquet_parse_fields(parquet, jso_parquet);
	}

	return;
}

/**
 * Free one rejected exchange node and everything parsed into it.
 *
 * conf_exchange_node_destory() in conf.c does the same for accepted nodes but
 * is static to that file, and it would also free the node mutex, which is only
 * allocated once the node has been accepted.
 *
 * @param node Node to free, may be NULL.
 */
static void
conf_exchange_node_free(conf_exchange_node *node)
{
	if (node == NULL) {
		return;
	}

	nng_strfree(node->exchange_url);
	nng_strfree(node->name);
	nng_strfree(node->topic);
	for (size_t i = 0; i < node->rbufs_sz; i++) {
		if (node->rbufs[i] != NULL) {
			nng_strfree(node->rbufs[i]->name);
			NNI_FREE_STRUCT(node->rbufs[i]);
		}
	}
	cvector_free(node->rbufs);
	NNI_FREE_STRUCT(node);
}

static void
conf_exchange_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *node_array = hocon_get_obj("exchange_client", jso);
	cJSON *node_item  = NULL;
	cJSON_ArrayForEach(node_item, node_array)
	{
		conf_exchange_node *node = NNI_ALLOC_STRUCT(node);
		node->sock               = NULL;
		node->topic              = NULL;
		node->name               = NULL;
		node->rbufs              = NULL;
		node->streamType         = 0;
		node->chunk_size         = 0;
		node->rbufs_sz           = 0;
		node->exchange_url       = NULL;
		node->limit_frequency    = 5;
		node->encryption.enable  = false;
		node->encryption.key     = NULL;

		hocon_read_str(node, exchange_url, node_item);
		hocon_read_num(node, limit_frequency, node_item);

		cJSON *exchange = hocon_get_obj("exchange", node_item);

		// Node name and topic are required. A node without them has no
		// identity to address it by, so drop it instead of carrying a
		// half-configured node into the broker.
		if (!conf_exchange_node_parse(node, exchange)) {
			// conf_exchange_node_parse() logged the reason already.
			conf_exchange_node_free(node);
			continue;
		}

		// The node name is the identity callers address the node by, so
		// a duplicated name would make that identity ambiguous.
		bool duplicated = false;
		for (size_t i = 0; i < cvector_size(config->exchange.nodes);
		     i++) {
			conf_exchange_node *kept = config->exchange.nodes[i];
			if (kept != NULL && kept->name != NULL &&
			    strcmp(kept->name, node->name) == 0) {
				duplicated = true;
				break;
			}
		}
		if (duplicated) {
			log_error("duplicated exchange node name, node dropped!");
			conf_exchange_node_free(node);
			continue;
		}

		conf_parquet_parse_ver2(config, node, exchange);

		cJSON *encryption = hocon_get_obj("encryption", node_item);
		conf_exchange_encryption_parse(&node->encryption, encryption);

		nng_mtx_alloc(&node->mtx);
		cvector_push_back(config->exchange.nodes, node);
	}
	config->exchange.count = cvector_size(config->exchange.nodes);
	config->exchange.default_parquet = &config->parquet;

	return;
}
#endif
static void
conf_blf_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_blf = cJSON_GetObjectItem(jso, "blf");

	if (jso_blf) {
		conf_blf *blf = &(config->blf);
		blf->enable   = true;
		hocon_read_num(blf, file_count, jso_blf);
		hocon_read_size(blf, file_size, jso_blf);
		hocon_read_str(blf, dir, jso_blf);
		hocon_read_str(blf, file_name_prefix, jso_blf);
		hocon_read_enum_base(
		    blf, comp_type, "compress", jso_blf, compress_type);
	}

	return;
}

#if defined(SUPP_AWS_BRIDGE)
static void
conf_aws_bridge_parse_ver2(conf *config, cJSON *jso)
{
	cJSON *bridge_aws_nodes = hocon_get_obj("bridges.aws", jso);
	cJSON *bridge_aws_node  = NULL;

	config->aws_bridge.count = cJSON_GetArraySize(bridge_aws_nodes);
	config->aws_bridge.nodes = NULL;
	cJSON_ArrayForEach(bridge_aws_node, bridge_aws_nodes)
	{
		conf_bridge_node *node = NNI_ALLOC_STRUCT(node);
		nng_mtx_alloc(&node->mtx);
		conf_bridge_node_init(node);
		node->name   = nng_strdup(bridge_aws_node->string);
		node->enable = true;
		config->bridge_mode |= node->enable;

		conf_bridge_connector_parse_ver2(node, bridge_aws_node);

		if (node->address) {
			char *p = NULL;
			if (NULL != (p = strchr(node->address, ':'))) {
				*p         = '\0';
				node->host = nng_strdup(node->address);
				node->port = atoi(++p);
				*(p - 1)   = ':';
			}
		}

		cJSON *forwards = hocon_get_obj("forwards", bridge_aws_node);

		cJSON *forward = NULL;
		cJSON_ArrayForEach(forward, forwards)
		{
			topics *s = NNI_ALLOC_STRUCT(s);
			hocon_read_str(s, remote_topic, forward);
			hocon_read_str(s, local_topic, forward);
			if (!s->remote_topic || !s->local_topic) {
				log_warn("remote_topic/local_topic not found");
				if (s->remote_topic) {
					nng_strfree(s->remote_topic);
				} else if (s->local_topic) {
					nng_strfree(s->local_topic);
				}
				NNI_FREE_STRUCT(s);
				continue;
			}
			if (s->remote_topic)
				s->remote_topic_len = strlen(s->remote_topic);
			if (s->local_topic)
				s->local_topic_len  = strlen(s->local_topic);

			for (int i = 0; i < (int) s->remote_topic_len; ++i)
				if (s->remote_topic[i] == '+' ||
				    s->remote_topic[i] == '#') {
					log_error("No wildcard +/# should be "
					          "contained in remote topic "
					          "in forward rules.");
					break;
				}
			cvector_push_back(node->forwards_list, s);
		}
		node->forwards_count = cvector_size(node->forwards_list);

		cJSON *subscriptions =
		    hocon_get_obj("subscription", bridge_aws_node);

		cJSON *subscription = NULL;
		cJSON_ArrayForEach(subscription, subscriptions)
		{
			topics *s = NNI_ALLOC_STRUCT(s);
			hocon_read_str(s, remote_topic, subscription);
			hocon_read_str(s, local_topic, subscription);
			hocon_read_num(s, qos, subscription);
			if (!s->remote_topic || !s->local_topic) {
				log_warn("remote_topic/local_topic not found");
				if (s->remote_topic) {
					nng_strfree(s->remote_topic);
				} else if (s->local_topic) {
					nng_strfree(s->local_topic);
				}
				NNI_FREE_STRUCT(s);
				continue;
			}
			if (s->remote_topic)
				s->remote_topic_len = strlen(s->remote_topic);
			if (s->local_topic)
				s->local_topic_len  = strlen(s->local_topic);
			s->stream_id        = 0;
			hocon_read_num(s, stream_id, subscription);

			for (int i = 0; i < (int) s->local_topic_len; ++i)
				if (s->local_topic[i] == '+' ||
				    s->local_topic[i] == '#') {
					log_error("No wildcard +/# should be "
					          "contained in local topic "
					          "in subscription rules");
					break;
				}
			cvector_push_back(node->sub_list, s);
		}

		node->sub_count = cvector_size(node->sub_list);

		conf_bridge_parallel_parse(node, bridge_aws_node);
		cvector_push_back(config->aws_bridge.nodes, node);
	}

	return;
}
#endif

#if defined(SUPP_RULE_ENGINE)
static void
conf_rule_parse_ver2(conf *config, cJSON *jso)
{

	conf_rule *cr              = &(config->rule_eng);
	cJSON     *jso_rule_sqlite = hocon_get_obj("rules.sqlite", jso);
	cJSON     *jso_rules       = NULL;
	cJSON     *jso_rule        = NULL;

	nng_mtx_alloc(&(cr->rule_mutex));

	if (jso_rule_sqlite) {
#ifndef NNG_SUPP_SQLITE
		log_error("If you want use sqlite rule, recompile nanomq with "
		          "option `-DNNG_ENABLE_SQLITE=ON`");
	}
#else
		hocon_read_str_base(cr, sqlite_db, "path", jso_rule_sqlite);
		jso_rules = hocon_get_obj("rules", jso_rule_sqlite);
		cr->option |= RULE_ENG_SDB;
		jso_rule = NULL;

		cJSON_ArrayForEach(jso_rule, jso_rules)
		{

			rule r    = { 0 };
			r.enabled = true;
			hocon_read_str_base(&r, raw_sql, "sql", jso_rule);
			hocon_read_str_base(
			    &r, sqlite_table, "table", jso_rule);

			rule_sql_parse(cr, r.raw_sql);

			cr->rules[cvector_size(cr->rules) - 1].sqlite_table =
			    r.sqlite_table;
			cr->rules[cvector_size(cr->rules) - 1].forword_type =
			    RULE_FORWORD_SQLITE;
			cr->rules[cvector_size(cr->rules) - 1].raw_sql =
			    r.raw_sql;
			cr->rules[cvector_size(cr->rules) - 1].enabled =
			    r.enabled;
			cr->rules[cvector_size(cr->rules) - 1].rule_id =
			    rule_generate_rule_id();
		}
	}
#endif

	cJSON *jso_rule_repub = hocon_get_obj("rules.repub", jso);

	if (jso_rule_repub) {

		cr->option |= RULE_ENG_RPB;

		jso_rules = hocon_get_obj("rules", jso_rule_repub);
		jso_rule  = NULL;

		cJSON_ArrayForEach(jso_rule, jso_rules)
		{
			rule re        = { 0 };
			re.enabled     = true;
			repub_t *repub = NNI_ALLOC_STRUCT(repub);
			hocon_read_str_base(&re, raw_sql, "sql", jso_rule);
			hocon_read_str_base(
			    repub, address, "server", jso_rule);
			hocon_read_str(repub, topic, jso_rule);
			hocon_read_num(repub, proto_ver, jso_rule);
			hocon_read_str(repub, clientid, jso_rule);
			hocon_read_num(repub, keepalive, jso_rule);
			hocon_read_bool(repub, clean_start, jso_rule);
			hocon_read_str(repub, username, jso_rule);
			hocon_read_str(repub, password, jso_rule);

			rule_sql_parse(cr, re.raw_sql);

			cr->rules[cvector_size(cr->rules) - 1].repub = repub;
			cr->rules[cvector_size(cr->rules) - 1].forword_type =
			    RULE_FORWORD_REPUB;
			cr->rules[cvector_size(cr->rules) - 1].raw_sql =
			    re.raw_sql;
			cr->rules[cvector_size(cr->rules) - 1].enabled =
			    re.enabled;
			cr->rules[cvector_size(cr->rules) - 1].rule_id =
			    rule_generate_rule_id();
		}
	}

	cJSON *jso_rule_mysql = hocon_get_obj("rules.mysql", jso);
	if (jso_rule_mysql) {
#ifndef SUPP_MYSQL
		log_error("If you want use mysql rule, recompile nanomq with "
		          "option `-DENABLE_MYSQL=ON`");
	}
#else
		cr->option |= RULE_ENG_MDB;

		// TODO support multiple mysql database
		cJSON *ele = NULL;
		cJSON_ArrayForEach(ele, jso_rule_mysql)
		{
			cJSON *jso_conn = cJSON_GetObjectItem(ele, "conn");
			cJSON *jso_rules = cJSON_GetObjectItem(ele, "rules");
			rule_mysql sql = { 0 };

			if (jso_conn) {
				hocon_read_str_base(
				    cr, mysql_db, "database", jso_conn);

				hocon_read_str(&sql, host, jso_conn);
				hocon_read_str(&sql, username, jso_conn);
				hocon_read_str(&sql, password, jso_conn);
			}

			jso_rule = NULL;

			cJSON_ArrayForEach(jso_rule, jso_rules)
			{
				rule r = { 0 };
				r.enabled = true;
				hocon_read_str_base(
				    &r, raw_sql, "sql", jso_rule);
				rule_mysql *mysql = NNI_ALLOC_STRUCT(mysql);

				rule_sql_parse(cr, r.raw_sql);

				mysql->host = nng_strdup(sql.host);
				mysql->username = nng_strdup(sql.username);
				mysql->password = nng_strdup(sql.password);
				hocon_read_str(mysql, table, jso_rule);

				cr->rules[cvector_size(cr->rules) - 1].mysql =
				    mysql;
				cr->rules[cvector_size(cr->rules) - 1]
				    .forword_type = RULE_FORWORD_MYSQL;
				cr->rules[cvector_size(cr->rules) - 1]
				    .raw_sql = r.raw_sql;
				cr->rules[cvector_size(cr->rules) - 1]
				    .enabled = r.enabled;
				cr->rules[cvector_size(cr->rules) - 1]
				    .rule_id = rule_generate_rule_id();
			}

			nng_strfree(sql.host);
			nng_strfree(sql.username);
			nng_strfree(sql.password);
		}
	}
#endif

	cJSON *jso_rule_postgresql = hocon_get_obj("rules.postgresql", jso);
    if (jso_rule_postgresql) {
#ifndef SUPP_POSTGRESQL
		log_error("If you want use postgresql rule, recompile nanomq with "
		          "option `-DENABLE_POSTGRESQL=ON`");
	}
#else

		cr->option |= RULE_ENG_PDB;

        cJSON *ele = NULL;
		cJSON_ArrayForEach(ele, jso_rule_postgresql)
		{
			cJSON *jso_conn = cJSON_GetObjectItem(ele, "conn");
			cJSON *jso_rules = cJSON_GetObjectItem(ele, "rules");
			rule_postgresql sql = { 0 };

			if (jso_conn) {
				hocon_read_str_base(
				    cr, postgresql_db, "database", jso_conn);

				hocon_read_str(&sql, host, jso_conn);
				hocon_read_str(&sql, username, jso_conn);
				hocon_read_str(&sql, password, jso_conn);
			}

			jso_rule = NULL;

			cJSON_ArrayForEach(jso_rule, jso_rules)
			{
				rule r = { 0 };
				r.enabled = true;
				hocon_read_str_base(
				    &r, raw_sql, "sql", jso_rule);
				rule_postgresql *postgresql = NNI_ALLOC_STRUCT(postgresql);

				rule_sql_parse(cr, r.raw_sql);

				postgresql->host = nng_strdup(sql.host);
				postgresql->username = nng_strdup(sql.username);
				postgresql->password = nng_strdup(sql.password);
				hocon_read_str(postgresql, table, jso_rule);

				cr->rules[cvector_size(cr->rules) - 1].postgresql =
				    postgresql;
				cr->rules[cvector_size(cr->rules) - 1]
				    .forword_type = RULE_FORWORD_POSTGRESQL;
				cr->rules[cvector_size(cr->rules) - 1]
				    .raw_sql = r.raw_sql;
				cr->rules[cvector_size(cr->rules) - 1]
				    .enabled = r.enabled;
				cr->rules[cvector_size(cr->rules) - 1]
				    .rule_id = rule_generate_rule_id();
			}

			nng_strfree(sql.host);
			nng_strfree(sql.username);
			nng_strfree(sql.password);
		}

    }
#endif

	cJSON *jso_rule_timescaledb = hocon_get_obj("rules.timescaledb", jso);
    if (jso_rule_timescaledb) {
#ifndef SUPP_TIMESCALEDB
		log_error("If you want use timescaledb rule, recompile nanomq with "
		          "option `-DENABLE_TIMESCALEDB=ON`");
	}
#else

		cr->option |= RULE_ENG_TDB;

        cJSON *ele = NULL;
		cJSON_ArrayForEach(ele, jso_rule_timescaledb)
		{
			cJSON *jso_conn = cJSON_GetObjectItem(ele, "conn");
			cJSON *jso_rules = cJSON_GetObjectItem(ele, "rules");
			rule_timescaledb sql = { 0 };

			if (jso_conn) {
				hocon_read_str_base(
				    cr, timescale_db, "database", jso_conn);

				hocon_read_str(&sql, host, jso_conn);
				hocon_read_str(&sql, username, jso_conn);
				hocon_read_str(&sql, password, jso_conn);
			}

			jso_rule = NULL;

			cJSON_ArrayForEach(jso_rule, jso_rules)
			{
				rule r = { 0 };
				r.enabled = true;
				hocon_read_str_base(
				    &r, raw_sql, "sql", jso_rule);
				rule_timescaledb *timescaledb = NNI_ALLOC_STRUCT(timescaledb);

				rule_sql_parse(cr, r.raw_sql);

				timescaledb->host = nng_strdup(sql.host);
				timescaledb->username = nng_strdup(sql.username);
				timescaledb->password = nng_strdup(sql.password);
				hocon_read_str(timescaledb, table, jso_rule);

				cr->rules[cvector_size(cr->rules) - 1].timescaledb =
				    timescaledb;
				cr->rules[cvector_size(cr->rules) - 1]
				    .forword_type = RULE_FORWORD_TIMESCALEDB;
				cr->rules[cvector_size(cr->rules) - 1]
				    .raw_sql = r.raw_sql;
				cr->rules[cvector_size(cr->rules) - 1]
				    .enabled = r.enabled;
				cr->rules[cvector_size(cr->rules) - 1]
				    .rule_id = rule_generate_rule_id();
			}

			nng_strfree(sql.host);
			nng_strfree(sql.username);
			nng_strfree(sql.password);
		}

    }
#endif

	return;
}
#endif

char *
json_buffer_from_fp(FILE *fp)
{

	char *buffer    = NULL;
	char  buf[8192] = { 0 };

	while (!feof(fp)) {
		fread(buf, sizeof(buf), 1, fp);
		for (size_t i = 0; i < sizeof(buf); i++) {
			cvector_push_back(buffer, buf[i]);
		}
		memset(buf, 0, 8192);
	}

	return buffer;
}

static void
conf_acl_parse_ver2(conf *config, cJSON *jso)
{
#ifdef ACL_SUPP
	conf_acl *acl = &config->acl;
	acl->enable   = true;
	hocon_read_bool(acl, enable, jso);
	cJSON *rule_list = hocon_get_obj("rules", jso);
	if (cJSON_IsArray(rule_list)) {
		size_t count = (size_t) cJSON_GetArraySize(rule_list);
		for (size_t i = 0; i < count; i++) {
			cJSON    *rule_item = cJSON_GetArrayItem(rule_list, i);
			acl_rule *rule;
			if (acl_parse_json_rule(rule_item, i, &rule)) {
				acl->rule_count++;
				cvector_push_back(acl->rules, rule);
			}
		}
	}
#else
	NNI_ARG_UNUSED(config);
	NNI_ARG_UNUSED(jso);
#endif
}

static void
conf_authorization_prase_ver2(conf *config, cJSON *jso)
{
	cJSON *jso_auth_http = hocon_get_obj("auth.http_auth", jso);
	if (jso_auth_http) {
		conf_auth_http_parse_ver2(config, jso_auth_http);
	}
	cJSON *jso_auth_pwd = hocon_get_obj("auth.password", jso);

	if (jso_auth_pwd) {
		conf_auth_parse_ver2(config, jso_auth_pwd);
	}
	cJSON *jso_auth_acl = hocon_get_obj("auth.acl", jso);
	if (jso_auth_acl) {
		conf_acl_parse_ver2(config, jso_auth_acl);
	}
}

#ifdef SUPP_PARQUET

bool
conf_parquet_unwrap_runtime_key(
    const char *wrapped_key, const char *wrap_alg, char **plain_key_out)
{
	if (plain_key_out == NULL) {
		return false;
	}
	*plain_key_out = NULL;

	if (wrapped_key == NULL || strlen(wrapped_key) == 0 || wrap_alg == NULL) {
		return false;
	}

	if (strcmp(wrap_alg, PARQUET_WRAP_ALG_NMQ_CONF_CIPHER_AES_GCM_BASE64) !=
	    0) {
		log_warn("Unsupported parquet key wrap algorithm: %s", wrap_alg);
		return false;
	}

	/* Take a local copy of the key under the lock to avoid a race with
	 * conf_parquet_set_runtime_commonkey during config reload. */
	char *local_commonkey = NULL;
	nni_mtx_lock(&g_parquet_commonkey_mutex);
	if (g_parquet_runtime_commonkey != NULL &&
	    strlen(g_parquet_runtime_commonkey) > 0) {
		local_commonkey = strdup(g_parquet_runtime_commonkey);
	}
	nni_mtx_unlock(&g_parquet_commonkey_mutex);

	if (local_commonkey == NULL) {
		log_error("Parquet runtime common key is unavailable");
		return false;
	}

	const size_t wrapped_len = strlen(wrapped_key);
	uint8_t     *cipher      = (uint8_t *) malloc(wrapped_len);
	if (cipher == NULL) {
		free(local_commonkey);
		log_error("failed to alloc buffer for wrapped parquet key");
		return false;
	}

	size_t cipher_sz = nni_base64_decode((const char *) wrapped_key,
	    wrapped_len, (uint8_t *) cipher, wrapped_len);
	if (cipher_sz <= 32) {
		free(cipher);
		free(local_commonkey);
		log_error("failed to base64 decode nmq.key.wrapped");
		return false;
	}

	int plain_sz = 0;
	uint8_t *plain = nni_aes_gcm_decrypt(cipher, (int) cipher_sz,
	    (uint8_t *) local_commonkey,
	    strlen(local_commonkey), &plain_sz,
	    aes_gcm_get_method_by_key_len(strlen(local_commonkey)));
	free(cipher);
	free(local_commonkey);
	if (plain == NULL || plain_sz <= 0) {
		log_error("failed to decrypt nmq.key.wrapped");
		return false;
	}

	char *out = (char *) malloc((size_t) plain_sz + 1);
	if (out == NULL) {
		free(plain);
		log_error("failed to alloc plain parquet key");
		return false;
	}
	memcpy(out, plain, (size_t) plain_sz);
	out[plain_sz] = '\0';
	free(plain);

	*plain_key_out = out;
	return true;
}

void
conf_parquet_free_runtime_key(char *plain_key)
{
	if (plain_key != NULL) {
		free(plain_key);
	}
}

static void
conf_parquet_parse_cipher_one(conf_parquet *parquet, const char *commonkey)
{
	if (parquet == NULL || !parquet->enable) {
		return;
	}

	conf_parquet_encryption *enc = &parquet->encryption;
	if (!enc->enable || enc->key == NULL || strlen(enc->key) == 0) {
		return;
	}

	if (enc->key_cipher == NULL) {
		enc->key_cipher = nng_strdup(enc->key);
	}

	char    *cipher_txt = enc->key_cipher;
	size_t   cipher_sz  = 0;
	uint8_t *cipher     = nng_alloc(sizeof(uint8_t) * strlen(cipher_txt));
	if (!cipher) {
		log_error("failed to alloc cipher for parquet key, fallback to unencrypted");
		enc->enable = false;
		return;
	}

	cipher_sz = nni_base64_decode((const char *) cipher_txt,
	    strlen(cipher_txt), (uint8_t *) cipher, strlen(cipher_txt));
	if (cipher_sz <= 32) {
		nng_free(cipher, cipher_sz);
		log_error("failed to base64 decode parquet.encryption.key, fallback to unencrypted");
		enc->enable = false;
		return;
	}

	int   plain_sz = 0;
	uint8_t *plain    = nni_aes_gcm_decrypt(cipher, (int) cipher_sz,
	    (uint8_t *) commonkey, strlen(commonkey), &plain_sz,
	    aes_gcm_get_method_by_key_len(strlen(commonkey)));
	nng_free(cipher, cipher_sz);
	if (plain == NULL || plain_sz == 0) {
		log_error("failed to decrypt parquet.encryption.key, fallback to unencrypted");
		enc->enable = false;
		return;
	}

	if (enc->key) {
		nng_free(enc->key, strlen(enc->key));
	}
	enc->key = (char *)plain;
}

static void
conf_parquet_parse_cipher(conf *config, const char *commonkey)
{
	conf_parquet_parse_cipher_one(&config->parquet, commonkey);
	for (size_t i = 0; i < config->exchange.count; i++) {
		conf_exchange_node *node = config->exchange.nodes[i];
		if (node == NULL || node->parquet == NULL ||
		    node->parquet == &config->parquet) {
			continue;
		}
		conf_parquet_parse_cipher_one(node->parquet, commonkey);
	}
}
#endif

void
conf_parse_cipher(conf *config, const char *key_bridge, const char *key_cert,
		const char *key_parquet_meta)
{
#ifdef SUPP_LICENSE_STD
	conf_auth_parse_cipher(&config->auths, key_bridge);
	conf_http_server_parse_cipher(&config->http_server, key_bridge);
#endif
	conf_bridge_parse_cipher(&config->bridge, key_bridge, key_cert);
#ifdef SUPP_PARQUET
	conf_parquet_set_runtime_commonkey(key_parquet_meta);
	conf_parquet_parse_cipher(config, key_parquet_meta);
#endif
	NNI_ARG_UNUSED(key_bridge);
	NNI_ARG_UNUSED(key_parquet_meta);
	NNI_ARG_UNUSED(key_cert);
}

void
conf_parse_ver2(conf *config, bool is_reload)
{
	if (!is_reload)
		log_add_console(NNG_LOG_INFO, NULL);
	const char *conf_path = config->conf_file;
	if (conf_path == NULL || !nano_file_exists(conf_path)) {
		if (!nano_file_exists(CONF_PATH_NAME)) {
			log_error("Configure file [%s] or [%s] not found or "
			          "unreadable",
			    conf_path, CONF_PATH_NAME);
			log_clear_callback();
			return;
		} else {
			conf_path = CONF_PATH_NAME;
		}
	}

	cJSON *jso = hocon_parse_file(conf_path);
	if (NULL != jso) {
		gvin = config->vin;
		conf_basic_parse_ver2(config, jso);
		conf_set_threads(config);
		conf_sqlite_parse_ver2(config, jso);
		conf_tls_parse_ver2(config, jso);
#if defined(ENABLE_LOG)
		conf_log_parse_ver2(config, jso);
#endif
		conf_webhook_parse_ver2(config, jso);
		conf_pre_session_parse_ver2(config, jso);
		conf_authorization_prase_ver2(config, jso);
		conf_bridge_parse_ver2(config, jso);
#ifdef SUPP_PARQUET
		conf_parquet_parse_default_ver2(config, jso);
		conf_exchange_parse_ver2(config, jso);
		conf_blf_parse_ver2(config, jso);
#endif
		conf_nng_proxy_sub_parse_ver2(config, jso);
		conf_nng_proxy_pub_parse_ver2(config, jso);
#if defined(SUPP_PLUGIN)
		conf_plugin_parse_ver2(config, jso);
		conf_plugin_nodes_parse_ver2(config, jso);
#if defined(SUPP_AI_STREAM) || defined(SUPP_STREAM_PLUGIN)
		conf_stream_plugin_parse_ver2(config, jso);
#endif
#if defined(SUPP_STREAM_PLUGIN)
		conf_stream_inject_parse_ver2(config, jso);
#endif
#endif
#if defined(SUPP_AWS_BRIDGE)
		conf_aws_bridge_parse_ver2(config, jso);
#endif

#if defined(SUPP_RULE_ENGINE)
		conf_rule_parse_ver2(config, jso);
#endif

		cJSON_Delete(jso);
	}
	if (!is_reload)
		log_clear_callback();
}

#if defined(SUPP_ZMQ_GATEWAY)
void
printf_zmq_gateway_conf(zmq_gateway_conf *config)
{
	printf("zmq gateway conf zmq_sub_url:            %s\n",
	    config->zmq_sub_url);
	printf("zmq gateway conf zmq_pub_url:            %s\n",
	    config->zmq_pub_url);
	printf(
	    "zmq gateway conf mqtt_url:               %s\n", config->mqtt_url);
	printf("zmq gateway conf sub_topic:              %s\n",
	    config->sub_topic);
	printf("zmq gateway conf pub_topic:              %s\n",
	    config->pub_topic);
	printf("zmq gateway conf zmq_sub_pre:            %s\n",
	    config->zmq_sub_pre);
	printf("zmq gateway conf zmq_pub_pre:            %s\n",
	    config->zmq_pub_pre);
	printf("zmq gateway conf path:                   %s\n", config->path);
	printf(
	    "zmq gateway conf username:               %s\n", config->username);
	printf(
	    "zmq gateway conf password:               %s\n", config->password);
	printf("zmq gateway conf proto_ver:    	         %d\n",
	    config->proto_ver);
	printf("zmq gateway conf keepalive:    	         %d\n",
	    config->keepalive);
	printf("zmq gateway conf clean_start:  	         %d\n",
	    config->clean_start);
	printf("zmq gateway conf parallel:     	         %d\n",
	    config->parallel);
	printf("zmq gateway conf zmq type:     	         %s\n",
	    config->type == PUB_SUB ? "pub_sub" : "req_rep");
}

void
conf_gateway_parse_ver2(zmq_gateway_conf *config)
{
	const char *dest_path = config->path;

	if (dest_path == NULL || !nano_file_exists(dest_path)) {
		if (!nano_file_exists(CONF_ZMQ_GATEWAY_PATH_NAME)) {
			log_debug("Configure file [%s] or [%s] not found or "
			          "unreadable\n",
			    dest_path, CONF_ZMQ_GATEWAY_PATH_NAME);
			return;
		} else {
			dest_path = CONF_ZMQ_GATEWAY_PATH_NAME;
		}
	}

	cJSON *jso      = hocon_parse_file(dest_path);
	cJSON *jso_mqtt = hocon_get_obj("gateway.mqtt", jso);
	cJSON *jso_zmq  = hocon_get_obj("gateway.zmq", jso);

	hocon_read_num(config, proto_ver, jso_mqtt);
	hocon_read_num(config, keepalive, jso_mqtt);
	hocon_read_bool(config, clean_start, jso_mqtt);
	hocon_read_num(config, parallel, jso_mqtt);
	hocon_read_str_base(config, mqtt_url, "address", jso_mqtt);
	hocon_read_str_base(config, pub_topic, "forward", jso_mqtt);
	hocon_read_str(config, sub_topic, jso_mqtt);

	hocon_read_str_base(config, zmq_sub_pre, "sub_pre", jso_zmq);
	hocon_read_str_base(config, zmq_pub_pre, "pub_pre", jso_zmq);
	hocon_read_str_base(config, zmq_sub_url, "sub_address", jso_zmq);
	hocon_read_str_base(config, zmq_pub_url, "pub_address", jso_zmq);

	conf_http_server_init(&(config->http_server), 8082);
	conf_http_server_parse_ver2(&(config->http_server), jso);

	cJSON_Delete(jso);

	printf_zmq_gateway_conf(config);

	return;
}
#endif

#if defined(SUPP_VSOMEIP_GATEWAY)
void
conf_vsomeip_gateway_parse_ver2(vsomeip_gateway_conf *config)
{
	const char *dest_path = config->path;

	if (dest_path == NULL || !nano_file_exists(dest_path)) {
		if (!nano_file_exists(CONF_VSOMEIP_GATEWAY_PATH_NAME)) {
			log_debug("Configure file [%s] or [%s] not found or "
			          "unreadable\n",
			    dest_path, CONF_VSOMEIP_GATEWAY_PATH_NAME);
			return;
		} else {
			dest_path = CONF_VSOMEIP_GATEWAY_PATH_NAME;
		}
	}

	cJSON *jso         = hocon_parse_file(dest_path);
	cJSON *jso_mqtt    = hocon_get_obj("gateway.mqtt", jso);
	cJSON *jso_vsomeip = hocon_get_obj("gateway.vsomeip", jso);

	// Parse mqtt
	hocon_read_str_base(config, mqtt_url, "address", jso_mqtt);
	hocon_read_str(config, sub_topic, jso_mqtt);
	hocon_read_num_base(config, sub_qos, "subscription_qos", jso_mqtt);
	hocon_read_num(config, proto_ver, jso_mqtt);
	hocon_read_num(config, keepalive, jso_mqtt);
	hocon_read_bool(config, clean_start, jso_mqtt);
	hocon_read_str(config, username, jso_mqtt);
	hocon_read_str(config, password, jso_mqtt);
	hocon_read_str(config, clientid, jso_mqtt);
	hocon_read_str_base(config, pub_topic, "forward", jso_mqtt);
	hocon_read_num(config, parallel, jso_mqtt);

	// Parse vsomeip
	hocon_read_hex_str(config, service_id, jso_vsomeip);
	hocon_read_hex_str(config, service_instance_id, jso_vsomeip);
	hocon_read_hex_str(config, service_method_id, jso_vsomeip);
	hocon_read_hex_str(config, service_event_id, jso_vsomeip);
	hocon_read_hex_str(config, service_eventgroup_id, jso_vsomeip);
	hocon_read_str(config, conf_path, jso_vsomeip);

	// Parse http server
	conf_http_server_init(&config->http_server, 8082);
	conf_http_server_parse_ver2(&config->http_server, jso);

	cJSON_Delete(jso);

	return;
}
#endif

#if defined(SUPP_DDS_PROXY)
static void
conf_dds_gateway_forward_parse_ver2(dds_gateway_forward *forward, cJSON *json)
{
	cJSON *rules    = hocon_get_obj("forward_rules", json);
	cJSON *jso_item = NULL;

	if (rules == NULL) {
		return;
	}

	dds_gateway_topic **dds2mqtt = NULL;
	dds_gateway_topic **mqtt2dds = NULL;

	dds_gateway_topic *ddstopic;

	cJSON *jso_dds2mqtt = hocon_get_obj("dds_to_mqtt", rules);
	cJSON_ArrayForEach(jso_item, jso_dds2mqtt)
	{
		ddstopic = NNI_ALLOC_STRUCT(ddstopic);
		hocon_read_str_base(ddstopic, from, "from_dds", jso_item);
		hocon_read_str_base(ddstopic, to, "to_mqtt", jso_item);
		hocon_read_str(ddstopic, struct_name, jso_item);
		cvector_push_back(dds2mqtt, ddstopic);
	}
	forward->dds2mqtt    = dds2mqtt;
	forward->dds2mqtt_sz = cvector_size(dds2mqtt);

	cJSON *jso_mqtt2dds = hocon_get_obj("mqtt_to_dds", rules);
	cJSON_ArrayForEach(jso_item, jso_mqtt2dds)
	{
		ddstopic = NNI_ALLOC_STRUCT(ddstopic);
		hocon_read_str_base(ddstopic, from, "from_mqtt", jso_item);
		hocon_read_str_base(ddstopic, to, "to_dds", jso_item);
		hocon_read_str(ddstopic, struct_name, jso_item);
		cvector_push_back(mqtt2dds, ddstopic);
	}
	forward->mqtt2dds    = mqtt2dds;
	forward->mqtt2dds_sz = cvector_size(mqtt2dds);
}

static void
conf_dds_gateway_mqtt_parse_ver2(dds_gateway_mqtt *mqtt, cJSON *jso)
{
	cJSON *jso_mqtt       = hocon_get_obj("mqtt", jso);
	cJSON *json_mqtt_conn = hocon_get_obj("connector", jso_mqtt);

	hocon_read_str_base(mqtt, address, "server", json_mqtt_conn);
	hocon_read_num(mqtt, proto_ver, json_mqtt_conn);
	hocon_read_str(mqtt, clientid, json_mqtt_conn);
	hocon_read_time(mqtt, keepalive, json_mqtt_conn);
	hocon_read_bool(mqtt, clean_start, json_mqtt_conn);
	hocon_read_str(mqtt, username, json_mqtt_conn);
	hocon_read_str(mqtt, password, json_mqtt_conn);

	cJSON *json_conn_tls = hocon_get_obj("ssl", json_mqtt_conn);
	conf_tls_parse_ver2_base(&mqtt->tls, json_conn_tls);
}

static void
conf_dds_gateway_dds_parse_ver2(dds_gateway_dds *dds, cJSON *jso)
{
	cJSON *jso_dds = hocon_get_obj("dds", jso);

	hocon_read_str(dds, idl_type, jso_dds);
	hocon_read_num(dds, domain_id, jso_dds);
	hocon_read_str(dds, subscriber_partition, jso_dds);
	hocon_read_str(dds, publisher_partition, jso_dds);

	cJSON *jso_shm = hocon_get_obj("shared_memory", jso_dds);
	hocon_read_bool_base(dds, shm_mode, "enable", jso_shm);
	hocon_read_str_base(dds, shm_log_level, "log_level", jso_shm);
}

void
conf_dds_gateway_init(dds_gateway_conf *config)
{
	config->path = NULL;

	dds_gateway_mqtt    *mqtt    = &config->mqtt;
	dds_gateway_dds     *dds     = &config->dds;
	dds_gateway_forward *forward = &config->forward;
	conf_http_server    *http    = &config->http_server;

	conf_http_server_init(http, 8082);

	mqtt->sock        = NULL;
	mqtt->address     = NULL;
	mqtt->clean_start = true;
	mqtt->keepalive   = 60;
	mqtt->proto_ver   = 4;
	mqtt->clientid    = NULL;
	mqtt->username    = NULL;
	mqtt->password    = NULL;
	mqtt->port        = 1883;

	conf_tls_init(&mqtt->tls);

	dds->idl_type      = NULL;
	dds->domain_id     = 0;
	dds->shm_mode      = false;
	dds->shm_log_level = NULL;

	dds->subscriber_partition = NULL;
	dds->publisher_partition  = NULL;

	forward->dds2mqtt_sz = 0;
	forward->dds2mqtt    = NULL;
	forward->mqtt2dds_sz = 0;
	forward->mqtt2dds    = NULL;
}

void
conf_dds_gateway_parse_ver2(dds_gateway_conf *config)
{
	const char *dest_path = config->path;

	if (dest_path == NULL || !nano_file_exists(dest_path)) {
		if (!nano_file_exists(CONF_DDS_GATEWAY_PATH_NAME)) {
			log_debug("Configure file [%s] or [%s] not found or "
			          "unreadable\n",
			    dest_path, CONF_DDS_GATEWAY_PATH_NAME);
			return;
		} else {
			dest_path    = CONF_DDS_GATEWAY_PATH_NAME;
			config->path = nni_strdup(dest_path);
		}
	}

	dds_gateway_mqtt    *mqtt    = &config->mqtt;
	dds_gateway_dds     *dds     = &config->dds;
	dds_gateway_forward *forward = &config->forward;
	conf_http_server    *http    = &config->http_server;

	cJSON *jso = hocon_parse_file(dest_path);

	conf_dds_gateway_mqtt_parse_ver2(mqtt, jso);
	conf_dds_gateway_dds_parse_ver2(dds, jso);
	conf_dds_gateway_forward_parse_ver2(forward, jso);
	conf_http_server_parse_ver2(http, jso);

	cJSON_Delete(jso);

	return;
}

void
conf_dds_gateway_destory(dds_gateway_conf *config)
{
	dds_gateway_mqtt    *mqtt    = &config->mqtt;
	dds_gateway_dds     *dds     = &config->dds;
	dds_gateway_forward *forward = &config->forward;
	conf_http_server    *http    = &config->http_server;

	conf_http_server_destroy(http);

	nng_strfree(config->path);

	if (mqtt->clientid) {
		free(mqtt->clientid);
	}
	if (mqtt->address) {
		free(mqtt->address);
	}
	if (mqtt->username) {
		free(mqtt->username);
	}
	if (mqtt->password) {
		free(mqtt->password);
	}
	conf_tls_destroy(&mqtt->tls);

	if (dds->idl_type) {
		free(dds->idl_type);
	}
	if (dds->subscriber_partition) {
		free(dds->subscriber_partition);
	}
	if (dds->publisher_partition) {
		free(dds->publisher_partition);
	}
	if (dds->shm_log_level) {
		free(dds->shm_log_level);
	}

	for (size_t i = 0; i < forward->dds2mqtt_sz; ++i) {
		dds_gateway_topic *dds2mqtt_tp = forward->dds2mqtt[i];

		if (dds2mqtt_tp->from) {
			free(dds2mqtt_tp->from);
		}
		if (dds2mqtt_tp->to) {
			free(dds2mqtt_tp->to);
		}

		nng_strfree(dds2mqtt_tp->struct_name);
	}

	for (size_t i = 0; i < forward->mqtt2dds_sz; ++i) {
		dds_gateway_topic *mqtt2dds_tp = forward->mqtt2dds[i];

		if (mqtt2dds_tp->from) {
			free(mqtt2dds_tp->from);
		}
		if (mqtt2dds_tp->to) {
			free(mqtt2dds_tp->to);
		}

		nng_strfree(mqtt2dds_tp->struct_name);
	}
}
#endif
