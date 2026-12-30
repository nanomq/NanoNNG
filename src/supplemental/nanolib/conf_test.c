#include "nng/supplemental/nanolib/conf.h"
#include "nng/supplemental/nanolib/nanolib.h"

#include "nng/supplemental/nanolib/cJSON.h"
#include "nng/supplemental/nanolib/log.h"
#include "nuts.h"

#define OLD_CONF_PATH NANOMQ_TEST_CONF_DIR "/nmq_old_test.conf"
#define CONF_PATH NANOMQ_TEST_CONF_DIR "/nmq_test.conf"

conf *
get_test_conf(const char *conf_path)
{
	conf *nmq_conf = nng_zalloc(sizeof(conf));
	if(nmq_conf == NULL) {
		return NULL;
	}
	conf_init(nmq_conf);
	nmq_conf->conf_file = nng_strdup(conf_path);

	return nmq_conf;
}

void
test_get_size(void)
{
	char    *str_size1   = "3KB";
	char    *str_size2   = "2MB";
	char    *str_size3   = "1GB";
	char    *str_size_tb = "1TB";
	char    *str_size_0  = "0s";
	uint64_t size        = 0;

	NUTS_PASS(get_size(str_size1, &size));
	NUTS_TRUE(size == 3 * 1024);
	NUTS_PASS(get_size(str_size2, &size));
	NUTS_TRUE(size == 2 * 1024 * 1024);
	NUTS_PASS(get_size(str_size3, &size));
	NUTS_TRUE(size == 1 * 1024 * 1024 * 1024);

	NUTS_FAIL(get_size(str_size_tb, &size), -1);
	NUTS_FAIL(get_size(str_size_0, &size), -1);
}

void
test_get_time(void)
{
	char    *str_time_s = "12s";
	char    *str_time_m = "24m";
	char    *str_time_h = "6h";
	char    *str_dflt   = "12dflt";
	char    *str_fail   = "fail";
	uint64_t second     = 0;

	NUTS_PASS(get_time(str_time_s, &second));
	NUTS_TRUE(second == 12);
	NUTS_PASS(get_time(str_time_m, &second));
	NUTS_TRUE(second == 24 * 60);
	NUTS_PASS(get_time(str_time_h, &second));
	NUTS_TRUE(second == 6 * 3600);

	// TODO: Should this be considered as fail?
	NUTS_PASS(get_time(str_dflt, &second));

	NUTS_FAIL(get_time(str_fail, &second), -1);
}

void
test_conf_parse(void)
{
#ifndef NNG_PLATFORM_WINDOWS
	conf *conf = get_test_conf(OLD_CONF_PATH);
	NUTS_TRUE(conf != NULL);
	conf_parse(conf);
	NUTS_ASSERT(conf->url != NULL);
	NUTS_TRUE(strncmp(conf->url, "nmq-tcp://0.0.0.0:1883", 22) == 0);

	print_conf(conf);

	conf_fini(conf);
#endif
}

void
test_conf_parse_ver2(void)
{
	conf *conf = get_test_conf(CONF_PATH);
	NUTS_TRUE(conf != NULL);
	conf_parse_ver2(conf, false);
	NUTS_ASSERT(conf->url != NULL);
	NUTS_TRUE(strncmp(conf->url, "nmq-tcp://0.0.0.0:1883", 22) == 0);

	print_conf(conf);

	conf_fini(conf);
}

void
test_get_size_edge_cases(void)
{
	uint64_t size = 0;
	char *str_lower = "5kb";
	char *str_mixed = "10Mb";
	char *str_no_unit = "100";

	// Test case-insensitive parsing
	NUTS_PASS(get_size(str_lower, &size));
	NUTS_TRUE(size == 5 * 1024);

	NUTS_PASS(get_size(str_mixed, &size));
	NUTS_TRUE(size == 10 * 1024 * 1024);

	NUTS_PASS(get_size(str_no_unit, &size));
	NUTS_TRUE(size == 100);
}

void
test_get_size_null_params(void)
{
	uint64_t size = 0;
	char *str_size = "1KB";

	// Test NULL string
	NUTS_FAIL(get_size(NULL, &size), -1);

	// Test NULL size pointer
	NUTS_FAIL(get_size(str_size, NULL), -1);
}

void
test_get_size_invalid_formats(void)
{
	uint64_t size = 0;
	char *str_empty = "";
	char *str_only_unit = "KB";
	char *str_negative = "-5KB";
	char *str_special = "5@KB";

	NUTS_FAIL(get_size(str_empty, &size), -1);
	NUTS_FAIL(get_size(str_only_unit, &size), -1);
	NUTS_FAIL(get_size(str_negative, &size), -1);
	NUTS_FAIL(get_size(str_special, &size), -1);
}

void
test_get_size_boundary_values(void)
{
	uint64_t size = 0;
	char *str_zero_kb = "0KB";
	char *str_max = "1000GB";

	// Zero size
	NUTS_PASS(get_size(str_zero_kb, &size));
	NUTS_TRUE(size == 0);

	// Large size
	NUTS_PASS(get_size(str_max, &size));
	NUTS_TRUE(size == 1000ULL * 1024 * 1024 * 1024);
}

void
test_get_time_ms(void)
{
	uint64_t ms = 0;
	char *str_ms = "500ms";
	char *str_s = "2s";
	char *str_m = "3m";

	// Test milliseconds
	NUTS_PASS(get_time_ms(str_ms, &ms));
	NUTS_TRUE(ms == 500);

	// Test seconds to ms conversion
	NUTS_PASS(get_time_ms(str_s, &ms));
	NUTS_TRUE(ms == 2000);

	// Test minutes to ms conversion
	NUTS_PASS(get_time_ms(str_m, &ms));
	NUTS_TRUE(ms == 3 * 60 * 1000);
}

void
test_get_time_edge_cases(void)
{
	uint64_t second = 0;
	char *str_zero_s = "0s";
	char *str_zero_m = "0m";
	char *str_zero_h = "0h";

	// Zero values
	NUTS_PASS(get_time(str_zero_s, &second));
	NUTS_TRUE(second == 0);

	NUTS_PASS(get_time(str_zero_m, &second));
	NUTS_TRUE(second == 0);

	NUTS_PASS(get_time(str_zero_h, &second));
	NUTS_TRUE(second == 0);
}

void
test_get_time_invalid_formats(void)
{
	uint64_t second = 0;
	char *str_empty = "";
	char *str_only_unit = "s";
	char *str_negative = "-10s";

	NUTS_FAIL(get_time(str_empty, &second), -1);
	NUTS_FAIL(get_time(str_only_unit, &second), -1);
	NUTS_FAIL(get_time(str_negative, &second), -1);
}

void
test_get_time_null_params(void)
{
	uint64_t second = 0;
	char *str_time = "10s";

	// Test NULL string
	NUTS_FAIL(get_time(NULL, &second), -1);

	// Test NULL second pointer
	NUTS_FAIL(get_time(str_time, NULL), -1);
}

void
test_conf_init(void)
{
	conf *nmq_conf = nng_zalloc(sizeof(conf));
	NUTS_TRUE(nmq_conf != NULL);

	conf_init(nmq_conf);

	// Verify default values are set
	NUTS_TRUE(nmq_conf->enable == true);
	NUTS_TRUE(!nmq_conf->uds_enable && !nmq_conf->uds_invalid);
	NUTS_TRUE(nmq_conf->uds_url == NULL && nmq_conf->uds_list.count == 0);
	NUTS_TRUE(nmq_conf->uds_permissions == 0600);
	NUTS_TRUE(nmq_conf->http_server.uds_url == NULL);
	NUTS_TRUE(nmq_conf->http_server.uds_permissions == 0600);
	NUTS_TRUE(nmq_conf->web_hook.uds_url == NULL);
	NUTS_TRUE(nmq_conf->parallel > 0);
	NUTS_TRUE(nmq_conf->property_size > 0);

	conf_fini(nmq_conf);
}

void
test_conf_init_null(void)
{
	// Test with NULL conf - should handle gracefully or crash
	// This documents expected behavior
	// conf_init(NULL); // Would crash, don't test
}

void
test_conf_fini_null(void)
{
	// Test with NULL conf - should handle gracefully
	conf_fini(NULL);
}

void
test_get_size_bytes_unit(void)
{
	uint64_t size = 0;
	char *str_size_b = "1024B";

	// Some implementations support 'B' for bytes
	int rv = get_size(str_size_b, &size);
	if (rv == 0) {
		NUTS_TRUE(size == 1024);
	}
	// If not supported, should fail gracefully
}

void
test_get_time_days(void)
{
	uint64_t second = 0;
	char *str_time_d = "2d";

	// Some implementations might support days
	int rv = get_time(str_time_d, &second);
	if (rv == 0) {
		NUTS_TRUE(second == 2 * 24 * 3600);
	}
	// If not supported, should fail gracefully
}

/** Verifies bridge TLS policy, defaults, and ownership of the SNI string. */
void
test_bridge_tls_verification_config(void)
{
	const char *cases[] = {
	    "{\"verify_peer\":true,\"sni\":\"server.test\","
	    "\"fail_if_no_peer_cert\":true}",
	    "{\"verify_peer\":false,\"fail_if_no_peer_cert\":false}",
	    "{}"
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		conf_bridge_node node = { 0 };
		conf_sqlite      sqlite = { 0 };
		cJSON           *obj = cJSON_Parse(
		    "{\"test\":{\"server\":\"tls+nmq-tcp://server.test:8883\"}}");
		cJSON           *tls = cJSON_Parse(cases[i]);

		NUTS_ASSERT(obj != NULL && tls != NULL);
		cJSON_AddItemToObject(cJSON_GetObjectItem(obj, "test"), "ssl", tls);
		conf_bridge_node_init(&node);
		// Explicit false must overwrite a previously enabled policy.
		if (i == 1) {
			node.tls.verify_peer = true;
			node.tls.set_fail = true;
		}
		conf_bridge_node_parse(&node, &sqlite,
		    cJSON_GetObjectItem(obj, "test"));
		cJSON_Delete(obj);
		NUTS_TRUE(node.tls.enable);
		NUTS_TRUE(node.tls.verify_peer == (i == 0));
		NUTS_TRUE(node.tls.set_fail == (i == 0));
		if (i == 0) {
			NUTS_TRUE(node.tls.sni != NULL);
			if (node.tls.sni != NULL) {
				NUTS_TRUE(strcmp(node.tls.sni, "server.test") == 0);
			}
		} else {
			NUTS_TRUE(node.tls.sni == NULL);
		}
		conf_bridge_node_destroy(&node);
		NUTS_TRUE(node.tls.sni == NULL);
	}
}

static void
test_bridge_parallel_config(void)
{
	const struct {
		const char *value;
		uint64_t expected;
	} cases[] = {
		{ "0", 2 }, { "3", 3 }, { "-1", UINT64_MAX },
		{ "1.5", UINT64_MAX }, { "2147483648", UINT64_MAX },
		{ "\"3\"", UINT64_MAX },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		conf_bridge_node node = { 0 };
		conf_sqlite defaults = { 0 };
		cJSON *obj = cJSON_Parse(
		    "{\"test\":{\"server\":\"mqtt-tcp://localhost:1883\"}}");
		NUTS_ASSERT(obj != NULL);
		cJSON *bridge = cJSON_GetObjectItem(obj, "test");
		NUTS_ASSERT(cJSON_AddItemToObject(bridge, "max_parallel_processes",
		    cJSON_Parse(cases[i].value)));
		if (i < 2) {
			NUTS_ASSERT(cJSON_AddNumberToObject(bridge,
			    "max_send_queue_len", i == 0 ? 0 : 32) != NULL);
		}
		conf_bridge_node_init(&node);
		conf_bridge_node_parse(&node, &defaults, bridge);
		NUTS_ASSERT(node.ctx_msgs != NULL);
		NUTS_TRUE(nng_lmq_cap(node.ctx_msgs) == (i == 0 ? 0 : i == 1 ? 32 : 24));
		NUTS_TRUE(node.parallel == cases[i].expected);
		NUTS_TRUE(node.bridge_aio_count == 0);
		conf_bridge_node_destroy(&node);
		cJSON_Delete(obj);
	}
}

static void
count_reload_log(log_event *ev)
{
	if (strcmp(ev->fmt, "reload marker") == 0) {
		(*(int *) ev->udata)++;
	}
}

static void
test_conf_accounts_reload(void)
{
	conf *cfg = get_test_conf(NANOMQ_TEST_CONF_DIR "/nmq_http_accounts_test.conf");
	NUTS_ASSERT(cfg != NULL);
	conf_http_server *http = &cfg->http_server;
	int logged = 0;
	NUTS_PASS(log_add_callback(count_reload_log, &logged, NNG_LOG_WARN, NULL, NULL));
	NUTS_PASS(conf_parse_reload(cfg, true));
	NUTS_TRUE(conf_http_server_cred_check(http, "first:one", 9));
	NUTS_TRUE(conf_http_server_cred_check(http, "paired:two", 10));
	NUTS_TRUE(cfg->websocket.tls_enable && cfg->websocket.tls_url != NULL);
	log_log(NNG_LOG_INFO, __FILE__, __LINE__, __func__, "reload marker");
	NUTS_TRUE(logged == 0);

	nng_strfree(cfg->conf_file);
	cfg->conf_file = nng_strdup(NANOMQ_TEST_CONF_DIR "/nmq_http_replace_test.conf");
	NUTS_PASS(conf_parse_reload(cfg, true));
	NUTS_TRUE(conf_http_server_cred_check(http, "next:three", 10));
	NUTS_TRUE(!conf_http_server_cred_check(http, "first:one", 9));
	NUTS_TRUE(!conf_http_server_cred_check(http, "paired:two", 10));
	NUTS_TRUE(!cfg->websocket.tls_enable && cfg->websocket.tls_url == NULL);
	log_update_level(NNG_LOG_INFO);
	log_log(NNG_LOG_INFO, __FILE__, __LINE__, __func__, "reload marker");
	NUTS_TRUE(logged == 1);
	log_clear_callback();
	conf_fini(cfg);
}

static void
test_bridge_send_queue(void)
{
	const struct {
		const char *value;
		size_t      initial;
		size_t      expected;
	} cases[] = {
		{ "0", 24, 0 }, { "32", 24, 32 }, { NULL, 24, 24 },
		{ NULL, 8, 8 }, { "0", 8, 0 }, { "-1", 8, 8 }, { "1.5", 8, 8 },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		conf_bridge_node node = { 0 };
		conf_sqlite defaults = { 0 };
		cJSON *obj = cJSON_Parse(
		    "{\"test\":{\"server\":\"mqtt-tcp://localhost:1883\"}}");
		NUTS_ASSERT(obj != NULL);
		cJSON *bridge = cJSON_GetObjectItem(obj, "test");
		if (cases[i].value != NULL) {
			NUTS_ASSERT(cJSON_AddItemToObject(bridge, "max_send_queue_len",
			    cJSON_Parse(cases[i].value)));
		}
		conf_bridge_node_init(&node);
		node.max_send_queue_len = cases[i].initial;
		conf_bridge_node_parse(&node, &defaults, bridge);
		NUTS_ASSERT(node.ctx_msgs != NULL);
		NUTS_TRUE(nng_lmq_cap(node.ctx_msgs) == cases[i].expected);
		conf_bridge_node_destroy(&node);
		cJSON_Delete(obj);
	}
}

#if defined(NNG_PLATFORM_POSIX) && !defined(__ZEPHYR__)
#include <unistd.h>

static conf *
temp_config(const char *text)
{
	char path[] = "nmq-uds-XXXXXX";
	int  fd     = mkstemp(path);
	NUTS_ASSERT(fd >= 0);
	NUTS_ASSERT(write(fd, text, strlen(text)) == (ssize_t) strlen(text));
	NUTS_ASSERT(close(fd) == 0);

	conf *cfg = get_test_conf(path);
	NUTS_ASSERT(cfg != NULL);
	return cfg;
}

static void
test_conf_reload(void)
{
	int logged = 0;
	NUTS_PASS(log_add_callback(
	    count_reload_log, &logged, NNG_LOG_WARN, NULL, NULL));
	for (int i = 0; i < 2; ++i) {
		bool hocon = i != 0;
		conf *cfg = temp_config(hocon ? "mqtt.property_size = 85\n"
		                              : "property_size = 85\n");
		NUTS_PASS(conf_parse_reload(cfg, hocon));
		NUTS_TRUE(cfg->property_size == 85);
		log_log(NNG_LOG_WARN, __FILE__, __LINE__, __func__, "reload marker");
		NUTS_TRUE(logged == i + 1);
		NUTS_ASSERT(unlink(cfg->conf_file) == 0);
		conf_fini(cfg);
	}
	log_clear_callback();
}

// Exercise the HOCON parser, including quoted octal vs numeric permissions.
static conf *
parse_uds_config(const char *text)
{
	conf *cfg = temp_config(text);
	conf_parse_ver2(cfg, false);
	NUTS_ASSERT(unlink(cfg->conf_file) == 0);
	NUTS_ASSERT(cfg->ext_qos_db != NULL); // parse reached the listener section
	return cfg;
}

static void
test_conf_uds_listeners(void)
{
	conf *cfg = parse_uds_config(
	    "listeners.tcp.enable = false\n"
	    "listeners.uds.uds_url = \"/tmp/mqtt.sock\"\n"
	    "listeners.uds.first.uds_url = \"unix:///tmp/one.sock\"\n"
	    "listeners.uds.first.permissions = \"0660\"\n"
	    "listeners.uds.off.enable = false\n"
	    "http_server.uds_url = \"http+uds:///tmp/rest.sock\"\n"
	    "http_server.permissions = 416\n"
	    "webhook.url = \"http://localhost/events\"\n"
	    "webhook.uds_url = \"ipc:///tmp/hook.sock\"\n");
	NUTS_TRUE(!cfg->enable && cfg->url == NULL && cfg->tcp_list.count == 0);
	NUTS_TRUE(!cfg->uds_invalid && cfg->uds_enable);
	NUTS_ASSERT(cfg->uds_url != NULL);
	NUTS_MATCH(cfg->uds_url, "nmq-uds:///tmp/mqtt.sock");
	NUTS_TRUE(cfg->uds_permissions == 0600);
	NUTS_ASSERT(cfg->uds_list.count == 2);
	// HOCON merges dotted keys, so object order is not significant.
	NUTS_ASSERT(cfg->uds_list.nodes[0]->enable !=
	    cfg->uds_list.nodes[1]->enable);
	conf_uds *first = cfg->uds_list.nodes[cfg->uds_list.nodes[0]->enable ? 0 : 1];
	NUTS_TRUE(first->enable && first->permissions == 0660);
	NUTS_ASSERT(first->uds_url != NULL);
	NUTS_MATCH(first->uds_url, "nmq-uds:///tmp/one.sock");

	NUTS_TRUE(cfg->http_server.enable && !cfg->http_server.uds_invalid);
	NUTS_ASSERT(cfg->http_server.uds_url != NULL);
	NUTS_MATCH(cfg->http_server.uds_url, "/tmp/rest.sock");
	NUTS_TRUE(cfg->http_server.uds_permissions == 0640);
	NUTS_TRUE(cfg->web_hook.enable);
	NUTS_ASSERT(cfg->web_hook.uds_url != NULL && cfg->web_hook.url != NULL);
	NUTS_MATCH(cfg->web_hook.uds_url, "/tmp/hook.sock");
	NUTS_MATCH(cfg->web_hook.url, "http://localhost/events");
	conf_fini(cfg);
}

#ifdef SUPP_PARQUET
static void
test_conf_exchange_uds(void)
{
	const struct {
		const char *endpoint;
		int         mode;
		bool        invalid;
	} cases[] = {
		{ "uds_url = \"/tmp/query.sock\"\n"
		  "exchange_client.raw.permissions = \"0660\"", 0660, false },
		{ "uds_url = \"/tmp/query.sock\"", 0600, false },
		{ "uds_url = \"http+uds:///tmp/query.sock\"", -1, true },
		{ "exchange_url = \"ipc:///tmp/query.sock\"", -1, false },
		{ "exchange_url = \"ipc:///tmp/query.sock\"\n"
		  "exchange_client.raw.permissions = \"0660\"", 0660, false },
		{ "exchange_url = \"ipc:///tmp/query.sock\"\n"
		  "exchange_client.raw.permissions = \"0688\"", -1, true },
		{ "exchange_url = \"unix:///tmp/query.sock\"\n"
		  "exchange_client.raw.permissions = \"0660\"", 0660, false },
		{ "exchange_url = \"unix:///tmp/query.sock\"\n"
		  "exchange_client.raw.permissions = \"0000\"", 0, false },
		{ "exchange_url = \"unix:///tmp/query.sock\"\n"
		  "exchange_client.raw.permissions = \"0688\"", -1, true },
		{ "exchange_url = \"unix:///tmp/ignored.sock\"\n"
		  "exchange_client.raw.uds_url = \"/tmp/query.sock\"", 0600, false },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		char text[512];
		snprintf(text, sizeof(text),
		    "exchange_client.raw.%s\nexchange_client.raw.exchange {\n"
		    " name = \"signal\"\n topic = \"raw/sample\"\n"
		    " ringbus { name = \"rawbus\", cap = 8, fullOp = 2 }\n}\n",
		    cases[i].endpoint);
		conf *cfg = parse_uds_config(text);
		NUTS_ASSERT(cfg->exchange.count == 1);
		conf_exchange_node *node = cfg->exchange.nodes[0];
		NUTS_TRUE(cfg->uds_invalid == cases[i].invalid);
		if (cases[i].invalid) {
			if (strncmp(cases[i].endpoint, "uds_url", 7) == 0) {
				NUTS_TRUE(node->exchange_url == NULL);
			}
		} else {
			NUTS_ASSERT(node->exchange_url != NULL);
			NUTS_MATCH(node->exchange_url, "ipc:///tmp/query.sock");
			NUTS_TRUE(node->uds_permissions == cases[i].mode);
		}
		conf_fini(cfg);
	}
}
#endif

static void
test_conf_uds_disabled(void)
{
	conf *cfg = parse_uds_config(
	    "listeners.uds.enable = false\n"
	    "listeners.wss.bind = \"127.0.0.1:8884/mqtt\"\n"
	    "listeners.wss.enable = false\n"
	    "listeners.tcp.primary.bind = \"127.0.0.1:1883\"\n"
	    "listeners.tcp.other.bind = \"127.0.0.1:1884\"\n"
	    "listeners.tcp.other.enable = false\n"
	    "http_server.enable = false\n"
	    "http_server.uds_url = \"/tmp/rest.sock\"\n"
	    "http_server.permissions = \"0000\"\n");
	NUTS_TRUE(!cfg->uds_invalid && !cfg->uds_enable);
	NUTS_TRUE(!cfg->websocket.tls_enable);
	NUTS_TRUE(cfg->enable);
	NUTS_ASSERT(cfg->tcp_list.count == 2);
	NUTS_ASSERT(cfg->tcp_list.nodes[0]->enable !=
	    cfg->tcp_list.nodes[1]->enable);
	conf_tcp *active = cfg->tcp_list.nodes[cfg->tcp_list.nodes[0]->enable ? 0 : 1];
	NUTS_MATCH(active->url, "nmq-tcp://127.0.0.1:1883");
	NUTS_TRUE(!cfg->http_server.enable && !cfg->http_server.uds_invalid);
	NUTS_TRUE(cfg->http_server.uds_permissions == 0);
	conf_fini(cfg);
}

static void
test_conf_uds_invalid(void)
{
	const char *invalid[] = {
		"listeners.uds.uds_url = \"nmq-uds://relative\"\n",
		"listeners.uds.one.uds_url = \"/tmp/path?query\"\n",
		"listeners.uds.uds_url = \"/tmp/mqtt.sock\"\n"
		"listeners.uds.permissions = \"0688\"\n",
		"listeners.uds.uds_url = \"/tmp/mqtt.sock\"\n"
		"listeners.uds.permissions = 512\n",
		"webhook.url = \"http://localhost/events\"\n"
		"webhook.uds_url = \"\"\n",
	};
	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		NUTS_CASE(invalid[i]);
		conf *cfg = parse_uds_config(invalid[i]);
		NUTS_TRUE(cfg->uds_invalid);
		NUTS_TRUE(!cfg->web_hook.enable);
		conf_fini(cfg);
	}

	// A bad REST endpoint must never activate the default TCP HTTP server.
	conf *cfg = parse_uds_config(
	    "listeners.uds.uds_url = \"nmq-uds:///tmp/mqtt.sock\"\n"
	    "http_server.port = 8081\n"
	    "http_server.uds_url = \"http+uds://\"\n");
	NUTS_TRUE(cfg->uds_enable && !cfg->enable && !cfg->uds_invalid);
	NUTS_TRUE(!cfg->http_server.enable && cfg->http_server.uds_invalid);
	conf_fini(cfg);
}
#endif

NUTS_TESTS = {
   {"reload accounts, WSS and logging", test_conf_accounts_reload},
   {"bridge parallel config", test_bridge_parallel_config},
   {"bridge TLS verification config", test_bridge_tls_verification_config},

   {"get size", test_get_size},
   {"get time", test_get_time},
   {"conf parse v2", test_conf_parse_ver2},
   {"Bridge send queue", test_bridge_send_queue},
#if defined(NNG_PLATFORM_POSIX) && !defined(__ZEPHYR__)
   {"Reload preserves log callbacks", test_conf_reload},
   {"UDS listeners", test_conf_uds_listeners},
#ifdef SUPP_PARQUET
   {"Exchange UDS", test_conf_exchange_uds},
#endif
   {"UDS disabled", test_conf_uds_disabled},
   {"UDS invalid endpoints", test_conf_uds_invalid},
#endif
   {"conf parse", test_conf_parse},
   {"get size edge cases", test_get_size_edge_cases},
   {"get size null params", test_get_size_null_params},
   {"get size invalid formats", test_get_size_invalid_formats},
   {"get size boundary values", test_get_size_boundary_values},
   {"get time ms", test_get_time_ms},
   {"get time edge cases", test_get_time_edge_cases},
   {"get time invalid formats", test_get_time_invalid_formats},
   {"get time null params", test_get_time_null_params},
   {"conf init", test_conf_init},
   {"conf init null", test_conf_init_null},
   {"conf fini null", test_conf_fini_null},
   {"get size bytes unit", test_get_size_bytes_unit},
   {"get time days", test_get_time_days},
   {NULL, NULL}
};
