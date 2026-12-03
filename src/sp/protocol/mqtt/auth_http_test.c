#include "nng/protocol/mqtt/mqtt_parser.h"
#include "nng/supplemental/http/http.h"
#include "nng/supplemental/nanolib/conf.h"
#include <nuts.h>

static void conf_auth_http_init(conf_auth_http **conf)
{
	*conf = nng_zalloc(sizeof(conf_auth_http));
	if (*conf == NULL) {
		return;
	}

	// Explicitly initialize key fields to avoid using uninitialized
	// cache_ttl/acl_cache_mtx in nmq_auth_http_sub_pub during tests.
	(*conf)->enable          = true;
	(*conf)->timeout         = 0;
	(*conf)->connect_timeout = 0;
	(*conf)->pool_size       = 0;
	(*conf)->cache_ttl       = 0;     // Ensure ACL cache branch is skipped
	(*conf)->acl_cache_map   = NULL;
	(*conf)->acl_cache_mtx   = NULL;  // No mutex allocated when cache_ttl is 0

	(*conf)->auth_req.enable       = false;
	(*conf)->auth_req.url          = NULL;
	(*conf)->auth_req.method       = NULL;
	(*conf)->auth_req.header_count = 0;
	(*conf)->auth_req.headers      = NULL;
	(*conf)->auth_req.param_count  = 0;
	(*conf)->auth_req.params       = NULL;

	(*conf)->super_req.enable       = false;
	(*conf)->super_req.url          = NULL;
	(*conf)->super_req.method       = NULL;
	(*conf)->super_req.header_count = 0;
	(*conf)->super_req.headers      = NULL;
	(*conf)->super_req.param_count  = 0;
	(*conf)->super_req.params       = NULL;

	(*conf)->acl_req.enable       = false;
	(*conf)->acl_req.url          = NULL;
	(*conf)->acl_req.method       = NULL;
	(*conf)->acl_req.header_count = 0;
	(*conf)->acl_req.headers      = NULL;
	(*conf)->acl_req.param_count  = 0;
	(*conf)->acl_req.params       = NULL;

	return;
}

static void conn_param_init(conn_param **conn_param)
{
	conn_param_alloc(conn_param);
	if (conn_param == NULL) {
		return;
	}

	conn_param_set_clientid(*conn_param, "clientid");
	conn_param_set_username(*conn_param, "username");
	conn_param_set_password(*conn_param, "password");

	return;
}

void test_auth_http_connect(void)
{
	conf_auth_http *conf = NULL;
	conf_auth_http_init(&conf);
	NUTS_TRUE(conf != NULL);
	conf->auth_req.enable       = true;
	conf->acl_req.enable       = true;
	char *url = "http://127.0.0.1:8064/mqtt/auth";
	conf->auth_req.enable = true;
	conf->auth_req.url = nng_alloc(strlen(url) + 1);
	nng_mtx_alloc(&conf->auth_req.mtx);
	strncpy(conf->auth_req.url, url, strlen(url));
	conf->auth_req.url[strlen(url)] = '\0';

	conn_param *conn_param = NULL;
	conn_param_init(&conn_param);
	NUTS_TRUE(conn_param != NULL);

	int rc = nmq_auth_http_connect(conn_param, conf);
	/* send_request will be failed */
	NUTS_TRUE(rc != 0);

	nng_mtx_free(conf->auth_req.mtx);
	nng_free(conf->auth_req.url, strlen(conf->auth_req.url) + 1);
	nng_free(conf, sizeof(conf_auth_http));
	conn_param_free(conn_param);

	return;
}

void test_auth_http_sub_pub(void)
{
	conf_auth_http *conf = NULL;
	conf_auth_http_init(&conf);
	NUTS_TRUE(conf != NULL);
	char *url = "http://127.0.0.1:0/mqtt/acl";
	conf->super_req.enable = false;
	conf->acl_req.enable = true;
	conf->enable = true;
	conf->acl_req.url = nng_alloc(strlen(url) + 1);
	strncpy(conf->acl_req.url, url, strlen(url));
	conf->acl_req.url[strlen(url)] = '\0';
	conf->super_req.url = NULL;
	conf->connect_timeout = 1;
	conf->timeout = 1;

	conn_param *conn_param = NULL;
	conn_param_init(&conn_param);
	NUTS_TRUE(conn_param != NULL);
	nng_mtx_alloc(&conf->acl_req.mtx);
	NUTS_TRUE(conf->acl_req.mtx != NULL);
	nng_mtx_alloc(&conf->super_req.mtx);
	NUTS_TRUE(conf->super_req.mtx != NULL);
	nng_mtx_alloc(&conf->acl_cache_mtx);
	NUTS_TRUE(conf->acl_cache_mtx != NULL);

	nng_id_map_alloc(&conf->acl_cache_map, 0, 0xffff, false);

	topic_queue *tq = topic_queue_init("topic1", strlen("topic1"));

	/* handle pub */
	int rc = nmq_auth_http_sub_pub(conn_param, false, tq, conf);
	/* send_request will be failed */
	printf("rc %d\n", rc);
	NUTS_TRUE(rc == NOT_AUTHORIZED);

	topic_queue *tq2 = topic_queue_init("topic2", strlen("topic2"));
	tq->next = tq2;
	rc = nmq_auth_http_sub_pub(conn_param, true, tq, conf);
	/* send_request will be failed */
	printf("rc %d\n", rc);
	NUTS_TRUE(rc == NOT_AUTHORIZED);

	topic_queue_release(tq);
	nng_mtx_free(conf->acl_req.mtx);
	nng_mtx_free(conf->super_req.mtx);
	nng_mtx_free(conf->acl_cache_mtx);
	nng_id_map_free(conf->acl_cache_map);
	nng_free(conf->acl_req.url, strlen(conf->acl_req.url) + 1);
	nng_free(conf, sizeof(conf_auth_http));
	conn_param_free(conn_param);

	return;
}

// Regression for issue #658: with the http_auth section present (top
// level enable true) but every sub request disabled while the urls stay
// configured, the ACL flow must be skipped entirely. The empty topic
// stands for a v5 PUBLISH that reuses a topic alias: reaching
// parse_topics with it would reject the publish with NOT_AUTHORIZED.
void
test_auth_http_sub_pub_disabled(void)
{
	conf_auth_http *conf = NULL;
	conf_auth_http_init(&conf);
	NUTS_TRUE(conf != NULL);
	conf->enable = true;
	// keep the urls configured, flip only the per-request enables
	conf->super_req.url = nng_strdup("http://127.0.0.1:8080/super");
	conf->acl_req.url   = nng_strdup("http://127.0.0.1:8080/acl");
	NUTS_TRUE(conf->super_req.url != NULL && conf->acl_req.url != NULL);

	conn_param *conn_param = NULL;
	conn_param_init(&conn_param);
	NUTS_TRUE(conn_param != NULL);

	topic_queue *tq = topic_queue_init("", 0); // empty topic
	NUTS_TRUE(tq != NULL);
	int rc = nmq_auth_http_sub_pub(conn_param, false, tq, conf);
	NUTS_TRUE(rc == NNG_MQTT_SUCCESS);

	topic_queue_release(tq);
	nng_free(conf->super_req.url, strlen(conf->super_req.url) + 1);
	nng_free(conf->acl_req.url, strlen(conf->acl_req.url) + 1);
	nng_free(conf, sizeof(conf_auth_http));
	conn_param_free(conn_param);

	return;
}

#if defined(NANOMQ_TEST_CONF_DIR)
uint64_t nni_init_get_effective(nng_init_parameter);

// The tests above set the per-request enable flags by hand. These take
// them from the config parser, the way the broker gets them. Every
// request points at a closed port, so a request that is sent fails and
// the publish is denied; a request that is skipped lets it through.
static conf *
parse_auth_http_conf(const char *name)
{
	conf *cfg = nng_zalloc(sizeof(conf));
	NUTS_TRUE(cfg != NULL);
	if (cfg == NULL) {
		return NULL;
	}
	conf_init_default(cfg);
	char path[1024];
	snprintf(path, sizeof(path), "%s/%s", NANOMQ_TEST_CONF_DIR, name);
	cfg->conf_file = nng_strdup(path);
	conf_parse_ver2(cfg, false);
	NUTS_TRUE(cfg->auth_http.enable);
	NUTS_TRUE(cfg->auth_http.super_req.url != NULL);
#ifdef ACL_SUPP
	NUTS_TRUE(cfg->auth_http.acl_req.url != NULL);
#endif
	return cfg;
}

static void
test_auth_http_config_threads(void)
{
	conf *cfg = parse_auth_http_conf("nmq_auth_http_req_test.conf");
	NUTS_ASSERT(cfg != NULL);
	NUTS_TRUE(cfg->num_taskq_thread == 4);
	NUTS_TRUE(cfg->max_taskq_thread == 3);
	uint64_t effective = nni_init_get_effective(NNG_INIT_NUM_TASK_THREADS);
	// Unset parameters have no entry. A registered value is only effective
	// once the NNG task queue has started.
	NUTS_TRUE(effective == UINT64_MAX || effective == 0);

	NUTS_PASS(conf_init_late(cfg));
	NUTS_TRUE(nni_init_get_effective(NNG_INIT_NUM_TASK_THREADS) == 3);
	NUTS_TRUE(nni_init_get_effective(NNG_INIT_NUM_EXPIRE_THREADS) == 3);
	NUTS_TRUE(cfg->auths.mtx != NULL);
	NUTS_TRUE(cfg->http_server.cred_mtx != NULL);
	NUTS_TRUE(cfg->auth_http.acl_cache_mtx != NULL);
	NUTS_TRUE(cfg->auth_http.super_req.mtx != NULL);
#ifdef ACL_SUPP
	NUTS_TRUE(cfg->auth_http.acl_req.mtx != NULL);
#endif
	conf_fini(cfg);
}

// A super_req or acl_req configured in http_auth must be sent.
void
test_auth_http_sub_pub_parsed_conf(void)
{
	conf *cfg = parse_auth_http_conf("nmq_auth_http_req_test.conf");
	if (cfg == NULL) {
		return;
	}
	NUTS_PASS(conf_init_late(cfg));
	conf_auth_http *auth = &cfg->auth_http;

	conn_param *conn_param = NULL;
	conn_param_init(&conn_param);
	NUTS_TRUE(conn_param != NULL);
	topic_queue *tq = topic_queue_init("topic1", strlen("topic1"));
	NUTS_TRUE(tq != NULL);

	NUTS_TRUE(nmq_auth_http_sub_pub(conn_param, false, tq, auth) ==
	    NOT_AUTHORIZED);
	NUTS_TRUE(nmq_auth_http_sub_pub(conn_param, true, tq, auth) ==
	    NOT_AUTHORIZED);

#ifdef ACL_SUPP
	// acl_req alone must deny too, not only super_req failing first.
	auth->super_req.enable = false;
	NUTS_TRUE(nmq_auth_http_sub_pub(conn_param, false, tq, auth) ==
	    NOT_AUTHORIZED);
#endif

	topic_queue_release(tq);
	conn_param_free(conn_param);
	conf_fini(cfg);
}

// A request configured with `enable = false` must be skipped.
void
test_auth_http_sub_pub_parsed_conf_disabled(void)
{
	conf *cfg = parse_auth_http_conf("nmq_auth_http_req_disabled_test.conf");
	if (cfg == NULL) {
		return;
	}
	NUTS_PASS(conf_init_late(cfg));

	conn_param *conn_param = NULL;
	conn_param_init(&conn_param);
	NUTS_TRUE(conn_param != NULL);
	topic_queue *tq = topic_queue_init("topic1", strlen("topic1"));
	NUTS_TRUE(tq != NULL);

	NUTS_TRUE(nmq_auth_http_sub_pub(conn_param, false, tq,
	              &cfg->auth_http) == NNG_MQTT_SUCCESS);

	topic_queue_release(tq);
	conn_param_free(conn_param);
	conf_fini(cfg);
}
#endif

#ifdef NNG_SUPP_HTTP
static void
test_auth_http_request_stages(void)
{
	nng_http_server  *server;
	nng_http_handler *handler;
	nng_url          *url;
	nng_sockaddr      addr;
	conn_param       *cp;
	char              endpoint[64];
	conf_http_header  content_type = { "Content-Type", "application/json" };
	conf_http_header *headers[] = { &content_type };
	conf_http_param   clientid = { "clientid", CLIENTID };
	conf_http_param  *params[] = { &clientid };
	conf_auth_http    conf = {
		.enable = true,
		.connect_timeout = 5,
		.timeout = 0,
		.auth_req = { .enable = true, .url = endpoint,
		    .method = "POST", .headers = headers, .header_count = 1,
		    .params = params, .param_count = 1 },
	};

	NUTS_ASSERT(nng_url_parse(&url, "http://127.0.0.1:0") == 0);
	NUTS_ASSERT(nng_http_server_hold(&server, url) == 0);
	nng_url_free(url);
	NUTS_ASSERT(nng_http_handler_alloc_static(
	                &handler, "/auth", "ok", 2, "text/plain") == 0);
	NUTS_ASSERT(nng_http_handler_set_method(handler, "POST") == 0);
	NUTS_ASSERT(nng_http_handler_collect_body(handler, true, 1024) == 0);
	NUTS_ASSERT(nng_http_server_add_handler(server, handler) == 0);
	NUTS_ASSERT(nng_http_server_start(server) == 0);
	NUTS_ASSERT(nng_http_server_get_addr(server, &addr) == 0);
	unsigned port = nuts_be16(addr.s_in.sa_port);

	conn_param_init(&cp);
	NUTS_ASSERT(cp != NULL);
	NUTS_ASSERT(nng_mtx_alloc(&conf.auth_req.mtx) == 0);
	snprintf(endpoint, sizeof(endpoint), "http://127.0.0.1:%u/auth", port);
	// A zero I/O timeout fails the write after the dial succeeds.
	NUTS_TRUE(nmq_auth_http_connect(cp, &conf) == NOT_AUTHORIZED);
	conf.timeout = 5;
	NUTS_PASS(nmq_auth_http_connect(cp, &conf));
	// An unregistered path on the same server returns HTTP 404.
	snprintf(endpoint, sizeof(endpoint), "http://127.0.0.1:%u/missing", port);
	NUTS_TRUE(nmq_auth_http_connect(cp, &conf) == NOT_AUTHORIZED);

	nng_mtx_free(conf.auth_req.mtx);
	conn_param_free(cp);
	nng_http_server_release(server);
}
#endif

NUTS_TESTS = {
	{ "auth_http_connect", test_auth_http_connect },
#ifdef NNG_SUPP_HTTP
	{ "auth_http_request_stages", test_auth_http_request_stages },
#endif
	{ "auth_http_sub_pub", test_auth_http_sub_pub },
	{ "auth_http_sub_pub_disabled", test_auth_http_sub_pub_disabled },
#if defined(NANOMQ_TEST_CONF_DIR)
	{ "auth_http_config_threads", test_auth_http_config_threads },
	{ "auth_http_sub_pub_parsed_conf",
	    test_auth_http_sub_pub_parsed_conf },
	{ "auth_http_sub_pub_parsed_conf_disabled",
	    test_auth_http_sub_pub_parsed_conf_disabled },
#endif
	{ NULL, NULL },
};
