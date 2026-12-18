#ifndef CONF_H
#define CONF_H

#ifdef __cplusplus
extern "C" {
#endif

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nng/nng.h"
#include "rule.h"
#include "acl_conf.h"
#include "log.h"
#include "ringbuffer.h"
#include "nng/supplemental/util/platform.h"
#include "nng/supplemental/util/idhash.h"
#include "nng/supplemental/http/http.h"
#include "nng/mqtt/mqtt_client.h"

#define PID_PATH_NAME "/tmp/nanomq/nanomq.pid"
#define CONF_PATH_NAME "/etc/nanomq.conf"
#define CONF_NAME "/nanomq.conf"
#define LICENSE_NAME "/nanomq.lic"
#define CONF_ZMQ_GATEWAY_PATH_NAME "/etc/nanomq_zmq_gateway.conf"
#define CONF_VSOMEIP_GATEWAY_PATH_NAME "/etc/nanomq_vsomeip_gateway.conf"

#define CONF_DDS_GATEWAY_PATH_NAME "/etc/nanomq_dds_gateway.conf"

#define CONF_TCP_URL_DEFAULT "nmq-tcp://0.0.0.0:1883"
#define CONF_TLS_URL_DEFAULT "tls+nmq-tcp://0.0.0.0:8883"
#define CONF_WS_URL_DEFAULT "nmq-ws://0.0.0.0:8083/mqtt"
#define CONF_WSS_URL_DEFAULT "nmq-wss://0.0.0.0:8086/mqtt"

#define BROKER_NMQ_TCP_URL_PREFIX "nmq-tcp"
#define BROKER_NMQ_TCP_TLS_URL_PREFIX "tls+nmq-tcp"
#define BROKER_NMQ_WS_URL_PREFIX "nmq-ws"
#define BROKER_NMQ_WSS_URL_PREFIX "nmq-wss"

#define BROKER_TCP_URL_PREFIX "broker+tcp"
#define BROKER_WS_URL_PREFIX "nmq+ws"
#define BROKER_WSS_URL_PREFIX "nmq+wss"

#define RULE_ENG_OFF 0
#define RULE_ENG_SDB 1
#define RULE_ENG_FDB (1 << 1)
#define RULE_ENG_MDB (1 << 2)
#define RULE_ENG_RPB (1 << 3)
#define RULE_ENG_PDB (1 << 4)
#define RULE_ENG_TDB (1 << 5)

#define PARQUET_WRAP_ALG_NMQ_CONF_CIPHER_AES_GCM_BASE64 \
	"NMQ_CONF_CIPHER_AES_GCM_BASE64"

#define FREE_NONULL(p)    \
	if (p) {          \
		free(p);  \
		p = NULL; \
	}

struct conf_auth {
	nng_mtx *mtx;
	bool     enable;
	size_t   count;
	char   **usernames;
	char   **passwords;
};

typedef struct conf_auth conf_auth;

struct conf_tls {
	bool  enable;
	char *url; // "tls+nmq-tcp://addr:port"
	char *cafile;
	char *certfile;
	char *keyfile;
	char *ca;
	char *cert;
	char *key;
	char *key_password;
	bool  verify_peer;
	bool  set_fail; // fail_if_no_peer_cert
	bool  cert_encrypted;
	char *encrypt_method;    // Certificate decryption algorithm, it takes
	                         // effect when cert_encrypted = true.
	char *encrypted_key_b64; // This key is used to decrypt the final key
	                         // required for the decryption certificate.
	mqtt_buf
	      encrypted_key; // binary after base64 decode of encrypted_key_b64
	char *sni;
};

typedef struct conf_tls conf_tls;

// TODO: params for one single tcp node should be in here.
typedef struct {
	bool     enable;
	char    *url;
	char    *bind_interface;
	uint8_t  nodelay;
	uint8_t  keepalive;
	uint8_t  quickack;
	uint16_t keepidle;
	uint16_t keepintvl;
	uint16_t keepcnt;
	uint16_t sendtimeo;
	uint16_t recvtimeo;
} conf_tcp;

typedef struct {
	size_t     count;
	conf_tls **nodes;
} conf_tls_list;

typedef struct {
	size_t     count;
	conf_tcp **nodes;
} conf_tcp_list;

struct conf_sqlite {
	bool   enable;
	size_t disk_cache_size;   // specify the max rows of sqlite table
	char * mounted_file_path; // specify the db file path
	size_t
	    flush_mem_threshold; // flush to sqlite table when count of message
	                         // is equal or greater than this value
	uint64_t resend_interval; // resend caching message interval (ms)
};

typedef struct conf_sqlite conf_sqlite;

struct conf_http_header {
	char *key;
	char *value;
};

typedef struct conf_http_header conf_http_header;

typedef enum {
	ACCESS,
	USERNAME,
	CLIENTID,
	IPADDRESS,
	PROTOCOL,
	PASSWORD,
	SOCKPORT,    // sockport of server accepted
	COMMON_NAME, // common name of client TLS cert
	SUBJECT,     // subject of client TLS cert
	TOPIC,
	MOUNTPOINT,
} http_param_type;

struct conf_http_param {
	char *          name;
	http_param_type type;
};

typedef struct conf_http_param conf_http_param;

struct conf_auth_http_req {
	nng_mtx           *mtx;
	bool               enable;
	char              *url;
	char              *method;
	size_t             header_count;
	conf_http_header **headers;
	size_t             param_count;
	conf_http_param  **params;
	// TODO not support yet
	conf_tls tls;
};

typedef struct conf_auth_http_req conf_auth_http_req;

struct conf_auth_http {
	bool               enable;
	conf_auth_http_req auth_req;
	conf_auth_http_req super_req;
	conf_auth_http_req acl_req;
	uint64_t           timeout;         // seconds
	uint64_t           connect_timeout; // seconds
	size_t             pool_size;
	uint64_t           cache_ttl; // seconds
	nng_id_map        *acl_cache_map;
	nng_mtx           *acl_cache_mtx;
	nng_aio           *acl_cache_reset_aio;
};

typedef struct conf_auth_http conf_auth_http;

struct conf_jwt {
	char *iss;
	char *public_keyfile;
	char *private_keyfile;
	char *public_key;
	char *private_key;
	size_t public_key_len;
	size_t private_key_len;
};

typedef struct conf_jwt conf_jwt;

typedef enum {
	BASIC,
	JWT,
	NONE_AUTH,
} auth_type_t;

struct conf_http_user {
	char *username;
	char *password;
};

typedef struct conf_http_user conf_http_user;

struct conf_http_server {
	bool             enable;
	char            *ip_addr;	// only localhost or 0.0.0.0 is required
	uint16_t         port;
	char            *username;      // legacy single credential
	char            *password;      // legacy single credential
	conf_http_user **users;         // cvector of HTTP Server Credentials
	size_t           users_count;
	bool             users_present; // the `users` key appeared in the config
	nng_mtx         *cred_mtx;      // guards the credentials above
	size_t           parallel;
	size_t           max_body;
	auth_type_t      auth_type;
	conf_jwt         jwt;
	conf_tls         tls;
	nng_socket      *broker_sock;
};

typedef struct conf_http_server conf_http_server;

struct conf_websocket {
	bool  enable;
	bool  tls_enable;
	char *url;     // "nmq-ws://addr:port/path"
	char *tls_url; // "nmq-wss://addr:port/path"
};

typedef struct conf_websocket conf_websocket;

#define NO_RETAIN 2 // default retain flag value, none 0, 1
#define NO_QOS    3 // default QoS level value for forwarding bridge msg, 3 = keep old qos

typedef struct {
	char       *suffix;
	char       *prefix;
	char       *remote_topic;
	char       *local_topic;
	char       *nng_delimiter;
	uint32_t    nng_delimiter_len;
	uint8_t     nolocal;
	uint8_t     retain; // override for retain
	uint8_t     qos;    // override for QoS
	uint8_t     retain_as_published;
	uint8_t     retain_handling;
	int16_t     local_skip_level;
	int16_t     local_save_level;
	uint32_t    stream_id; // only effective when multi_stream is enabled
	uint32_t    remote_topic_len;
	uint32_t    local_topic_len;
	uint32_t    prefix_len;
	uint32_t    suffix_len;
	size_t      max_send_queue_len;		// max len for topic_lmq
	nng_lmq     *topic_lmq;	// msg cache for this particular bridging topic
} topics;

typedef struct {
	char *key;
	char *value;
}conf_user_property;

typedef struct {
	uint32_t             session_expiry_interval;
	uint8_t              request_problem_info;
	uint8_t              request_response_info;
	uint16_t             receive_maximum;
	uint16_t             topic_alias_maximum;
	uint32_t             maximum_packet_size;
	size_t               user_property_size;
	conf_user_property **user_property;
} conf_bridge_conn_properties;

typedef struct {
	uint8_t              payload_format_indicator;
	uint32_t             message_expiry_interval;
	char *               content_type;
	char *               response_topic;
	char *               correlation_data;
	uint32_t             will_delay_interval;
	size_t               user_property_size;
	conf_user_property **user_property;
} conf_bridge_conn_will_properties;

typedef struct {
	uint32_t             identifier;
	size_t               user_property_size;
	conf_user_property **user_property;
} conf_bridge_sub_properties;

struct conf_session_node {
	char    *name;
	char    *clientid;
	uint32_t idhash;
	size_t   sub_count;
	topics **sub_list;
};
struct conf_bridge_node {
	bool         enable;
	bool         busy;
	bool         clean_start;
	bool         transparent;
	bool         will_flag;
	bool         will_retain;
	bool         retry_qos_0;
	bool         no_local_v4; // set bridge bit (0x80) on protocol version byte
	bool         password_encrypted;
	bool         hybrid;
	void        *sock;
	void        *bridge_arg;	// for reloading bridge case
	char        *name;
	char        *address;
	char        *host;
	char        *clientid;
	char        *username;
	char        *password;
	char        *will_payload;
	char        *will_topic;
	char       **hybrid_servers;
	uint8_t      proto_ver;
	uint8_t      will_qos;
	uint16_t     port;
	uint16_t     keepalive;
	uint16_t     backoff_max;
	uint64_t     cancel_timeout;
	uint64_t     resend_interval; // resend caching message interval (ms)
	uint64_t     resend_wait;
	uint64_t     parallel;
	size_t       sub_count;
	size_t       forwards_count;
	size_t       max_recv_queue_len;
	size_t       max_send_queue_len;
	topics     **forwards_list;
	topics     **sub_list;
	conf_tls     tls;
	conf_tcp     tcp;
	conf_sqlite *sqlite;
	nng_aio    **bridge_aio;
	size_t       bridge_aio_count; // allocated per-work sender slots
	nng_aio		*resend_aio;
	nng_dialer  *dialer;
	nng_lmq		*ctx_msgs;  // only cache qos msg blocked by aio busy
	nng_mtx     *mtx;

	// MQTT v5 property
	conf_bridge_conn_properties *     conn_properties;
	conf_bridge_conn_will_properties *will_properties;
	conf_bridge_sub_properties *      sub_properties;

#if defined(SUPP_QUIC)
	// config params for QUIC only
	bool         multi_stream;
	bool         stream_auto_genid; // generate stream id automatically for each stream
	bool         qos_first; // send QoS msg in high priority
	uint64_t     qkeepalive;		 //keepalive timeout interval of QUIC transport
	uint64_t     qconnect_timeout;	 // HandshakeIdleTimeoutMs of QUIC
	uint32_t     qdiscon_timeout;	 // DisconnectTimeoutMs
	uint32_t     qidle_timeout;	     // Disconnect after idle
	uint32_t     qsend_idle_timeout; // SendIdleTimeoutMs
	uint32_t     qinitial_rtt_ms;     // Initial RTT estimate.
	uint32_t     qmax_ack_delay_ms;   // MaxAckDelayMs How long to wait after receiving data before sending an ACK.
	uint8_t      qcongestion_control; // congestion control algorithm 1: bbr 0: cubic
	bool         quic_0rtt;           // 0RTT.
#endif
};

typedef struct conf_session_node conf_session_node;
typedef struct conf_bridge_node conf_bridge_node;
typedef enum {
	UNCOMPRESSED,
	SNAPPY,
	GZIP,
	BROTLI,
	ZSTD,
	LZ4
} compression_type;

typedef enum { AES_GCM_V1 = 0, AES_GCM_CTR_V1 = 1 } cipher_type;

struct conf_parquet_encryption {
	bool        enable;
	char       *key_id;
	char       *key;
	char       *key_cipher;
	cipher_type type;
	bool        plaintext_footer;
};

typedef struct conf_parquet_encryption conf_parquet_encryption;

struct conf_parquet {
	bool                    enable;
	char                   *name;
	char                   *dir;
	char                   *file_name_prefix;
	char                   *tmp_dir;
	uint32_t                file_count;
	uint32_t                limit_frequency;
	uint8_t                 file_index;
	uint64_t                 file_size;
	compression_type        comp_type;
	int32_t                 compression_level;
	bool                    dictionary;
	uint64_t                data_page_size;
	uint64_t                dictionary_page_size;
	uint32_t                write_batch_size;
	bool                    enable_statistics;
	bool                    enable_page_checksum;
	conf_parquet_encryption encryption;
};

typedef struct conf_parquet conf_parquet;

typedef struct ringBuffer_node ringBuffer_node;
struct ringBuffer_node {
	char    *name;
	uint32_t fullOp;
	uint64_t cap;
};

typedef struct conf_exchange_encryption conf_exchange_encryption;
struct conf_exchange_encryption {
	bool  enable;
	char *key;
};

typedef struct conf_exchange_node conf_exchange_node;
struct conf_exchange_node {
	char             *name;
	char             *topic;
	ringBuffer_node **rbufs;
	size_t            rbufs_sz;
	uint8_t           streamType;
	uint32_t          chunk_size;
	uint32_t          limit_frequency;
	conf_parquet      *parquet;
	nng_socket        *sock;
	nng_mtx           *mtx;
	char              *exchange_url;

	conf_exchange_encryption encryption;
};

typedef struct conf_exchange conf_exchange;
struct conf_exchange {
	size_t                    count;
	conf_exchange_node      **nodes;
	conf_parquet             *default_parquet;
};

#if defined(SUPP_PLUGIN)
/* Plugin feature (hook .so / stream_plugin / inject / plugin.nodes).
 * Compiled and packaged only when ENABLE_PLUGIN → SUPP_PLUGIN. */
typedef struct conf_plugin_lib conf_plugin_lib;
struct conf_plugin_lib {
	char *path;
};

typedef struct conf_plugin conf_plugin;
struct conf_plugin {
	struct conf_plugin_lib **libs;
	size_t path_sz;
};

/* plugin.nodes[] — enable/disable builtins or name a .so node. */
typedef struct conf_plugin_node conf_plugin_node;
struct conf_plugin_node {
	char *name;
	bool  enable;
	char *path; /* optional; empty means builtin */
};

typedef struct conf_plugin_nodes conf_plugin_nodes;
struct conf_plugin_nodes {
	size_t              count;
	conf_plugin_node  **nodes;
};

typedef enum {
	STREAM_PLUGIN_MODE_SYNC  = 0,
	STREAM_PLUGIN_MODE_ASYNC = 1,
} stream_plugin_mode;

typedef enum {
	STREAM_PLUGIN_FULL_DROP  = 0,
	STREAM_PLUGIN_FULL_BLOCK = 1,
} stream_plugin_full_op;

typedef struct conf_stream_plugin_node conf_stream_plugin_node;
struct conf_stream_plugin_node {
	char                 *path;
	char                 *topic;
	char                 *name;
	stream_plugin_mode    mode;
	uint32_t              queue_cap;
	stream_plugin_full_op full_op;

	// Optional exchange schema codec (streamType 0x10~0x7F).
	// When set, path is required; topic is optional (codec-only plugin).
	// conf parse rejects codec.id outside integer range [16, 127].
	uint8_t codec_id;
	char   *codec_name;

	// runtime
	void *handle;
	void *runtime;
};

typedef struct conf_stream_plugin conf_stream_plugin;
struct conf_stream_plugin {
	size_t                   count;
	conf_stream_plugin_node **nodes;
};

typedef struct conf_stream_inject conf_stream_inject;
struct conf_stream_inject {
	bool                  enable;
	uint32_t              queue_cap;
	uint32_t              worker_num;
	stream_plugin_full_op full_op; // drop only (block unsupported)
};
#endif

struct conf_blf {
	bool             enable;
	char            *dir;
	char            *file_name_prefix;
	uint8_t          file_count;
	uint8_t          file_index;
	int32_t          file_size;
	compression_type comp_type;
};
typedef struct conf_blf conf_blf;

struct conf_bridge {
	size_t             count;
	conf_bridge_node **nodes;
	conf_sqlite        sqlite;
};

typedef struct conf_bridge conf_bridge;
struct conf_preset_session {
	size_t count;
	conf_session_node **nodes;
};

typedef struct conf_preset_session conf_preset_session;
typedef struct {
	char *zmq_sub_url;
	char *zmq_pub_url;
	char *mqtt_url;
	char *sub_topic;
	char *pub_topic;
	char *zmq_sub_pre;
	char *zmq_pub_pre;
	char *path;
	char *username;
	char *password;
	void *zmq_sender;
	int   proto_ver;
	int   keepalive;
	bool  clean_start;
	int   parallel;
	enum { PUB_SUB, REQ_REP } type;
	conf_http_server http_server;
} zmq_gateway_conf;

typedef struct {
	nng_socket *sock;
	char       *mqtt_url;
	char       *sub_topic;
	char       *pub_topic;
	char       *username;
	char       *password;
	char       *clientid;
	char       *path;
	int         proto_ver;
	int         keepalive;
	bool        clean_start;
	uint8_t     sub_qos;
	int         parallel;

	conf_http_server http_server;

	// vsomeip parameter
	uint16_t    service_id;
	uint16_t    service_instance_id;
	uint16_t    service_method_id;
	uint16_t    service_event_id;
	uint16_t    service_eventgroup_id;
	char       *conf_path;
} vsomeip_gateway_conf;

typedef struct {
	char *from;
	char *to;
	char *struct_name;
} dds_gateway_topic;

typedef struct {
	dds_gateway_topic **dds2mqtt;
	size_t              dds2mqtt_sz;
	dds_gateway_topic **mqtt2dds;
	size_t              mqtt2dds_sz;
} dds_gateway_forward;

typedef struct {
	nng_socket *sock;
	bool        clean_start;
	uint8_t     proto_ver;
	uint16_t    port;
	uint16_t    keepalive;
	char *      address;
	char *      clientid;
	char *      username;
	char *      password;
	conf_tls    tls;
} dds_gateway_mqtt;

typedef struct {
	char * idl_type;
	size_t domain_id;
	char * subscriber_partition;
	char * publisher_partition;
	bool   shm_mode;
	char * shm_log_level;
} dds_gateway_dds;

typedef struct {
	char *              path;
	dds_gateway_mqtt    mqtt;
	dds_gateway_dds     dds;
	dds_gateway_forward forward;
	conf_http_server    http_server;
} dds_gateway_conf;

typedef enum {
	CLIENT_CONNECT,
	CLIENT_CONNACK,
	CLIENT_CONNECTED,
	CLIENT_DISCONNECTED,
	CLIENT_SUBSCRIBE,
	CLIENT_UNSUBSCRIBE,
	SESSION_SUBSCRIBED,
	SESSION_UNSUBSCRIBED,
	SESSION_TERMINATED,
	MESSAGE_PUBLISH,
	MESSAGE_DELIVERED,
	MESSAGE_ACKED,
	UNKNOWN_EVENT,
} webhook_event;

typedef enum {
	plain,
	base64,
	base62,
	base64_no_padding
} hook_payload_type;

struct conf_web_hook_rule {
	uint16_t      rule_num;
	webhook_event event;
	char *        action;
	char *        topic;
};

typedef struct conf_web_hook_rule conf_web_hook_rule;

struct conf_web_hook {
	bool                 enable;
	char                *url;
	size_t               pool_size;
	hook_payload_type    encode_payload;
	size_t               header_count;
	conf_http_header   **headers;
	size_t               cancel_timeout;
	uint16_t             rule_count;
	conf_web_hook_rule **rules;

	nng_mtx  *ex_mtx; // mutex for saios
	nng_aio  *ex_aio; // Await flush
	bool      ex_busy; // Is busy in flush
#if defined(SUPP_STREAM_PLUGIN)
	bool      ex_lmq_size_configured; // preserve explicit zero for legacy behavior
#endif
#if defined(SUPP_STREAM_PLUGIN) || defined(SUPP_AI_STREAM)
	bool      ex_flush_failed; // asynchronous archival failure observed
#endif
	nng_aio **saios;  // Aios for sending message
	nng_lmq  *ex_lmq; // Lmq for await flush
	size_t    ex_lmq_size; // Capacity of ex lmq

	// TODO not support yet
	conf_tls tls;
};

typedef struct conf_web_hook  conf_web_hook;

struct conf_nng_pub_node {
	char       *name;
	bool        enable;
	nng_socket  pub_sock;
	char       *pub_url;
	char       *clientid;
	conn_param *cparam; // For ACL usage
	topics    **pub_list;
	size_t      forwards_count;
};
typedef struct conf_nng_pub_node conf_nng_pub_node;

struct conf_nng_sub_node {
	char      *name;
	bool       enable;
	nng_socket sub_sock;
	char      *sub_url;
	char       *clientid;
	conn_param *cparam; // For ACL usage
	topics **sub_list;
	size_t   inwards_count;
};
typedef struct conf_nng_sub_node conf_nng_sub_node;

struct conf_nng_bridge {
	bool                pub_enable;
	bool                sub_enable;
	conf_nng_pub_node **pnodes;
	conf_nng_sub_node **snodes;
	size_t              pub_count;
	size_t              sub_count;
};

typedef struct conf_nng_bridge  conf_nng_bridge;

typedef enum {
	memory,
	sqlite,
} persistence_type;

struct conf {
	void      *db_root;
	int        num_taskq_thread;
	int        max_taskq_thread;
	float      backoff;
	char       exec_path[512];	// binary path
	char       exec_fname[64];	// binary filename
	char      *vin;
	char      *cmd_ipc_url;
	char      *hook_ipc_url;
	char      *exchange_ipc_url;
	char      *conf_file;		// config file path
	char      *url;
	bool       enable;			// Broker listener
	bool       allow_anonymous;
	bool       daemon;
	bool       batch_resend;	// resend QoS cache msg in batch
	bool       ipc_internal;
	bool       bridge_mode;				// global switch of bridging for hot update
	size_t     property_size;
	size_t     msq_len;
    uint16_t   max_topic_alias;
	uint32_t   parallel;			   // broker ctx
	uint64_t   total_ctx;		       // Total ctx of work (bridge + AWS + broker + HTTP)
	uint64_t   max_packet_size;        // byte
	uint32_t   client_max_packet_size; // byte
	uint32_t   max_inflight_window;
	uint32_t   max_awaiting_rel;
	uint32_t   await_rel_timeout;
	uint32_t   qos_duration;

	conf_tcp_list        tcp_list;
	conf_tls_list        tls_list;
	conf_sqlite          sqlite;
	conf_tls             tls;
	conf_http_server     http_server;
	conf_websocket       websocket;
	conf_preset_session  pre_sessions;
	conf_bridge          bridge;		//standard MQTT
	conf_bridge          aws_bridge;	// AWS IoT Core
	conf_exchange        exchange;
	conf_parquet         parquet;
	conf_nng_bridge      nng_proxy;
	conf_blf             blf;
#if defined(SUPP_PLUGIN)
	conf_plugin          plugin;
	conf_plugin_nodes    plugin_nodes;
#if defined(SUPP_AI_STREAM) || defined(SUPP_STREAM_PLUGIN)
	conf_stream_plugin   stream_plugin;
#endif
#if defined(SUPP_STREAM_PLUGIN)
	conf_stream_inject   stream_inject;
#endif
#endif
	conf_web_hook        web_hook;
#if defined(ENABLE_LOG)
	conf_log  log;
#endif
#if defined(SUPP_RULE_ENGINE)
	conf_rule rule_eng;
#endif
#ifdef ACL_SUPP
	conf_acl   acl;
	acl_permit acl_nomatch;
	enum { ACL_IGNORE, ACL_DISCONNECT } acl_deny_action;
#endif
#if defined(SUPP_LICENSE_DK) || defined(SUPP_LICENSE_STD)
	char           *license_path; // licnese path	
#endif
	nng_atomic_int   *lc;		// connections in total
	conf_auth         auths;
	conf_auth_http    auth_http;
	struct hashmap_s *cid_table;
	nng_mtx          *restapi_lk; // No other option for bride reload
	nng_id_map       *ext_qos_db; // store nano_qos_db for pre-configured sessions
};

typedef struct conf conf;

webhook_event get_webhook_event(const char *hook_type, const char *hook_name);

NNG_DECL int  get_size(const char *str, uint64_t *size);
NNG_DECL int  get_time(const char *str, uint64_t *second);
NNG_DECL int  get_time_ms(const char *str, uint64_t *second);
/* Return 0 and set *out when v is an integer in [0x10, 0x7F]; else -1. */
NNG_DECL int  conf_stream_codec_id_from_number(double v, uint8_t *out);
NNG_DECL void conf_parse(conf *nanomq_conf);
NNG_DECL void conf_parse_ver2(conf *nanomq_conf, bool is_reload);
NNG_DECL conf_exchange_node *conf_exchange_find_node_by_name(
    conf_exchange *exchange, const char *name);
NNG_DECL void conf_parse_cipher(conf *nanomq_conf, const char *key, const char *key2, const char *key3);
#if defined(SUPP_LICENSE_STD)
// Decrypts owned password storage in place. Invalid input is left unchanged.
NNG_DECL void conf_http_server_decrypt_password(
    char **password, const char *key);
NNG_DECL void conf_http_server_decrypt_users(
    conf_http_user **users, size_t count, const char *key);
// Returns an owned Base64 ciphertext, or NULL on failure.
NNG_DECL char *conf_http_server_encrypt_password(
    const char *password, const char *key);
#endif
#if defined(SUPP_PARQUET) || defined(SUPP_LICENSE_STD)
NNG_DECL void conf_bridge_node_parse_cipher_password(conf_bridge_node *bridge, const char *key);
NNG_DECL bool conf_parquet_unwrap_runtime_key(
	const char *wrapped_key, const char *wrap_alg, char **plain_key_out);
NNG_DECL void conf_parquet_free_runtime_key(char *plain_key);
NNG_DECL void conf_parquet_init(conf_parquet *parquet);
#endif
NNG_DECL void conf_gateway_parse_ver2(zmq_gateway_conf *gateway);
NNG_DECL void conf_vsomeip_gateway_parse_ver2(vsomeip_gateway_conf *config);
NNG_DECL void conf_dds_gateway_init(dds_gateway_conf *config);
NNG_DECL void conf_dds_gateway_parse_ver2(dds_gateway_conf *config);
NNG_DECL void conf_dds_gateway_destory(dds_gateway_conf *config);
NNG_DECL void conf_init(conf *nanomq_conf);
NNG_DECL void print_conf(conf *nanomq_conf);
NNG_DECL void conf_set_threads(conf *nanomq_conf);
NNG_DECL void conf_fini(conf *nanomq_conf);
NNG_DECL void conf_update(const char *fpath, const char *key, char *value);
NNG_DECL void conf_update2(const char *fpath, const char *key1,
    const char *key2, const char *key3, char *value);
NNG_DECL void conf_bridge_node_parse(conf_bridge_node *node, conf_sqlite *bridge_sqlite, cJSON *obj);
NNG_DECL void conf_bridge_node_destroy(conf_bridge_node *node);
NNG_DECL void conf_session_node_parse(conf_session_node *node, cJSON *obj);

NNG_DECL conf_http_user **conf_http_users_parse(
    cJSON *jso_users, size_t *count);
NNG_DECL bool conf_http_users_validate(cJSON *jso_users);
NNG_DECL void conf_http_server_set_users(
    conf_http_server *http, conf_http_user **users, size_t count);
NNG_DECL void conf_http_server_clear_users(conf_http_server *http);
NNG_DECL void conf_http_server_update_legacy(
    conf_http_server *http, const char *username, const char *password);
NNG_DECL void conf_http_server_replace_legacy(
    conf_http_server *http, const char *username, const char *password);
NNG_DECL bool conf_http_server_cred_check(
    conf_http_server *http, const char *userpass, size_t len);
NNG_DECL void conf_tls_parse_encrypted_key(conf_tls *tls);

NNG_DECL void conf_update_var(
    const char *fpath, const char *key, uint8_t type, void *var);
NNG_DECL void conf_update_var2(const char *fpath, const char *key1,
    const char *key2, const char *key3, uint8_t type, void *var);
NNG_DECL const char* conf_get_vin(void); 
NNG_DECL void conf_free_vin();

NNG_DECL void nmq_acl_cache_reset_cb(void *k, void *v, void *arg);

#define conf_update_int(path, key, var) \
	conf_update_var(path, key, 0, (void *) &(var))
#define conf_update_u8(path, key, var) \
	conf_update_var(path, key, 1, (void *) &(var))
#define conf_update_u16(path, key, var) \
	conf_update_var(path, key, 2, (void *) &(var))
#define conf_update_u32(path, key, var) \
	conf_update_var(path, key, 3, (void *) &(var))
#define conf_update_u64(path, key, var) \
	conf_update_var(path, key, 4, (void *) &(var))
#define conf_update_long(path, key, var) \
	conf_update_var(path, key, 5, (void *) &(var))
#define conf_update_double(path, key, var) \
	conf_update_var(path, key, 6, (void *) &(var))
#define conf_update_bool(path, key, var) \
	conf_update_var(path, key, 7, (void *) &(var))

#define conf_update2_int(path, key1, key2, key3, var) \
	conf_update_var2(path, key1, key2, key3, 0, (void *) &(var))
#define conf_update2_u8(path, key1, key2, key3, var) \
	conf_update_var2(path, key1, key2, key3, 1, (void *) &(var))
#define conf_update2_u16(path, key1, key2, key3, var) \
	conf_update_var2(path, key1, key2, key3, 2, (void *) &(var))
#define conf_update2_u32(path, key1, key2, key3, var) \
	conf_update_var2(path, key1, key2, key3, 3, (void *) &(var))
#define conf_update2_u64(path, key1, key2, key3, var) \
	conf_update_var2(path, key1, key2, key3, 4, (void *) &(var))
#define conf_update2_long(path, key1, key2, key3, var) \
	conf_update_var2(path, key1, key2, key3, 5, (void *) &(var))
#define conf_update2_double(path, key1, key2, key3, var) \
	conf_update_var2(path, key1, key2, key3, 6, (void *) &(var))
#define conf_update2_bool(path, key1, key2, key3, var) \
	conf_update_var2(path, key1, key2, key3, 7, (void *) &(var))

#ifdef __cplusplus
}
#endif

#endif
