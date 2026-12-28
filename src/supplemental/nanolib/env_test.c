#include "nng/supplemental/nanolib/env.h"

#include "nuts.h"
#include <stdlib.h>

void
test_env(void)
{
	const char *num = getenv("NANOMQ_NUM_TASKQ_THREAD");
	const char *max = getenv("NANOMQ_MAX_TASKQ_THREAD");
	conf *conf_test = nng_zalloc(sizeof(*conf_test));
	NUTS_ASSERT(conf_test != NULL);
	conf_init_default(conf_test);
	int expected_num = num != NULL ? atoi(num) : conf_test->num_taskq_thread;
	int expected_max = max != NULL ? atoi(max) : conf_test->max_taskq_thread;

	read_env_conf(conf_test);
	NUTS_TRUE(conf_test->num_taskq_thread == expected_num);
	NUTS_TRUE(conf_test->max_taskq_thread == expected_max);
	NUTS_PASS(conf_init_late(conf_test));
	conf_fini(conf_test);
}

#if defined(NNG_PLATFORM_POSIX) && !defined(__ZEPHYR__)
static void
test_env_uds(void)
{
	const char *keys[] = { NANOMQ_UDS_URL, NANOMQ_UDS_ENABLE,
		NANOMQ_TCP_ENABLE, NANOMQ_HTTP_SERVER_ENABLE,
		NANOMQ_HTTP_SERVER_UDS_URL };
	char *saved[sizeof(keys) / sizeof(keys[0])];
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		const char *value = getenv(keys[i]);
		saved[i] = value ? nng_strdup(value) : NULL;
	}

	conf *cfg = nng_zalloc(sizeof(*cfg));
	NUTS_ASSERT(cfg != NULL);
	conf_init_default(cfg);
	NUTS_ASSERT(setenv(NANOMQ_TCP_ENABLE, "false", 1) == 0);
	NUTS_ASSERT(unsetenv(NANOMQ_UDS_ENABLE) == 0);
	NUTS_ASSERT(setenv(NANOMQ_UDS_URL, "/tmp/mqtt.sock", 1) == 0);
	NUTS_ASSERT(setenv(NANOMQ_HTTP_SERVER_ENABLE, "true", 1) == 0);
	NUTS_ASSERT(setenv(NANOMQ_HTTP_SERVER_UDS_URL,
	    "http+uds:///tmp/rest.sock", 1) == 0);
	read_env_conf(cfg);
	NUTS_TRUE(!cfg->enable && cfg->uds_enable && !cfg->uds_invalid);
	NUTS_TRUE(cfg->uds_url && strcmp(cfg->uds_url,
	    "nmq-uds:///tmp/mqtt.sock") == 0);
	NUTS_TRUE(cfg->http_server.enable && cfg->http_server.uds_url &&
	    strcmp(cfg->http_server.uds_url, "/tmp/rest.sock") == 0);

	NUTS_ASSERT(setenv(NANOMQ_UDS_ENABLE, "false", 1) == 0);
	NUTS_ASSERT(setenv(NANOMQ_HTTP_SERVER_UDS_URL, "relative", 1) == 0);
	read_env_conf(cfg);
	NUTS_TRUE(!cfg->uds_enable && !cfg->uds_invalid);
	NUTS_TRUE(cfg->http_server.uds_invalid && !cfg->http_server.enable);
	NUTS_TRUE(cfg->http_server.uds_url == NULL);
	conf_fini(cfg);

	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		NUTS_TRUE((saved[i] ? setenv(keys[i], saved[i], 1) :
		    unsetenv(keys[i])) == 0);
		nng_strfree(saved[i]);
	}
}
#endif

NUTS_TESTS = {
   {"test env", test_env},
#if defined(NNG_PLATFORM_POSIX) && !defined(__ZEPHYR__)
   {"UDS environment", test_env_uds},
#endif
   {NULL, NULL} 
};
