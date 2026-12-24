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

NUTS_TESTS = {
   {"test env", test_env},
   {NULL, NULL} 
};
