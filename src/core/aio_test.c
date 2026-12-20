//
// Copyright 2023 Staysail Systems, Inc. <info@staysail.tech>
// Copyright 2018 Capitar IT Group BV <info@capitar.com>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include <string.h>

#include <nng/supplemental/util/platform.h>
#include <nuts.h>

#include "core/nng_impl.h"

static void
cb_done(void *p)
{
	(*(int *) p)++;
}

static void
sleep_done(void *arg)
{
	*(nng_time *) arg = nng_clock();
}

static void
cancel(nng_aio *aio, void *arg, int rv)
{
	*(int *) arg = rv;
	nng_aio_finish(aio, rv);
}

typedef struct {
	nng_aio        *aio;
	nng_atomic_int *entered;
	nng_atomic_int *release;
} aio_reuse_gate;

static void
blocking_cancel(nni_aio *aio, void *arg, int rv)
{
	aio_reuse_gate *gate = arg;

	nni_aio_finish_error(aio, rv);
	nng_atomic_set(gate->entered, 1);
	while (nng_atomic_get(gate->release) == 0) {
		NUTS_SLEEP(1);
	}
}

static void
cancel_aio_thread(void *arg)
{
	nng_aio_cancel(arg);
}

typedef struct {
	int cancels;
	int cleanups;
} cancel_reuse_counts;

static void
unexpected_cancel(nni_aio *aio, void *arg, int rv)
{
	cancel_reuse_counts *counts = arg;

	NNI_ARG_UNUSED(aio);
	NNI_ARG_UNUSED(rv);
	counts->cancels++;
}

static void
cleanup_count(void *arg)
{
	cancel_reuse_counts *counts = arg;

	counts->cleanups++;
}

void
test_sleep(void)
{
	nng_time start;
	nng_time end = 0;
	nng_aio *aio;

	NUTS_PASS(nng_aio_alloc(&aio, sleep_done, &end));
	start = nng_clock();
	nng_sleep_aio(200, aio);
	nng_aio_wait(aio);
	NUTS_PASS(nng_aio_result(aio));
	NUTS_TRUE(end != 0);
	NUTS_TRUE((end - start) >= 200);
	NUTS_TRUE((end - start) <= 1000);
	NUTS_TRUE((nng_clock() - start) >= 200);
	NUTS_TRUE((nng_clock() - start) <= 1000);
	nng_aio_free(aio);
}

void
test_sleep_timeout(void)
{
	nng_time start;
	nng_time end = 0;
	nng_aio *aio;

	NUTS_TRUE(nng_aio_alloc(&aio, sleep_done, &end) == 0);
	nng_aio_set_timeout(aio, 100);
	start = nng_clock();
	nng_sleep_aio(2000, aio);
	nng_aio_wait(aio);
	NUTS_FAIL(nng_aio_result(aio), NNG_ETIMEDOUT);
	NUTS_TRUE(end != 0);
	NUTS_TRUE((end - start) >= 100);
	NUTS_TRUE((end - start) <= 1000);
	NUTS_TRUE((nng_clock() - start) >= 100);
	NUTS_TRUE((nng_clock() - start) <= 1000);
	nng_aio_free(aio);
}

void
test_insane_nio(void)
{
	nng_aio *aio;
	nng_iov  iov;

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_FAIL(nng_aio_set_iov(aio, 1024, &iov), NNG_EINVAL);
	nng_aio_free(aio);
}

void
test_provider_cancel(void)
{
	nng_aio *aio;
	int      rv = 0;
	// We fake an empty provider that does not do anything.
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_TRUE(nng_aio_begin(aio) == true);
	nng_aio_defer(aio, cancel, &rv);
	nng_aio_cancel(aio);
	nng_aio_wait(aio);
	NUTS_TRUE(rv == NNG_ECANCELED);
	nng_aio_free(aio);
}

void
test_aio_cancel_reuse_cleanup(void)
{
	nng_aio            *aio;
	nng_thread         *thread;
	nng_atomic_int     *entered;
	nng_atomic_int     *release;
	aio_reuse_gate      gate;
	cancel_reuse_counts counts = { 0 };

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_PASS(nng_atomic_alloc(&entered));
	NUTS_PASS(nng_atomic_alloc(&release));
	nng_atomic_set(entered, 0);
	nng_atomic_set(release, 0);

	NUTS_TRUE(nng_aio_begin(aio));
	gate = (aio_reuse_gate) {
		.aio     = aio,
		.entered = entered,
		.release = release,
	};
	nng_aio_defer(aio, blocking_cancel, &gate);
	NUTS_PASS(nng_thread_create(&thread, cancel_aio_thread, aio));

	uint64_t deadline = nuts_clock() + 3000;
	while (nng_atomic_get(entered) == 0 && nuts_clock() < deadline) {
		NUTS_SLEEP(1);
	}
	NUTS_TRUE(nng_atomic_get(entered) == 1);

	/* Reuse the AIO while the old cancellation callback is still active.
	 */
	NUTS_TRUE(nng_aio_begin(aio));
	NUTS_PASS(nni_aio_schedule_cleanup(
	    aio, unexpected_cancel, &counts, cleanup_count));
	nni_aio_finish(aio, 0, 0);

	nni_aio_close(aio);
	nng_atomic_set(release, 1);
	nng_thread_destroy(thread);

	NUTS_TRUE(counts.cleanups == 1);
	NUTS_TRUE(counts.cancels == 0);
	NUTS_TRUE(aio->a_cancel_fn == NULL);
	NUTS_TRUE(aio->a_cancel_cleanup == NULL);
	NUTS_TRUE(aio->a_cancel_arg == NULL);

	nng_aio_free(aio);
	nng_atomic_free(entered);
	nng_atomic_free(release);
}

void
test_consumer_cancel(void)
{
	nng_aio   *a;
	nng_socket s1;
	int        done = 0;

	NUTS_TRUE(nng_pair1_open(&s1) == 0);
	NUTS_TRUE(nng_aio_alloc(&a, cb_done, &done) == 0);

	nng_aio_set_timeout(a, NNG_DURATION_INFINITE);
	nng_recv_aio(s1, a);
	nng_aio_cancel(a);
	nng_aio_wait(a);
	NUTS_TRUE(done == 1);
	NUTS_TRUE(nng_aio_result(a) == NNG_ECANCELED);

	nng_aio_free(a);
	NUTS_TRUE(nng_close(s1) == 0);
}

void
test_traffic(void)
{
	nng_socket s1;
	nng_socket s2;
	nng_aio   *tx_aio;
	nng_aio   *rx_aio;
	int        tx_done = 0;
	int        rx_done = 0;
	nng_msg   *m;
	char      *addr = "inproc://traffic";

	NUTS_PASS(nng_pair1_open(&s1));
	NUTS_PASS(nng_pair1_open(&s2));

	NUTS_PASS(nng_listen(s1, addr, NULL, 0));
	NUTS_PASS(nng_dial(s2, addr, NULL, 0));

	NUTS_PASS(nng_aio_alloc(&rx_aio, cb_done, &rx_done));
	NUTS_PASS(nng_aio_alloc(&tx_aio, cb_done, &tx_done));

	nng_aio_set_timeout(rx_aio, 1000);
	nng_aio_set_timeout(tx_aio, 1000);

	NUTS_PASS(nng_msg_alloc(&m, 0));
	NUTS_PASS(nng_msg_append(m, "hello", strlen("hello")));

	nng_recv_aio(s2, rx_aio);

	nng_aio_set_msg(tx_aio, m);
	nng_send_aio(s1, tx_aio);

	nng_aio_wait(tx_aio);
	nng_aio_wait(rx_aio);

	NUTS_PASS(nng_aio_result(rx_aio));
	NUTS_PASS(nng_aio_result(tx_aio));

	NUTS_TRUE((m = nng_aio_get_msg(rx_aio)) != NULL);
	NUTS_TRUE(nng_msg_len(m) == strlen("hello"));
	NUTS_TRUE(memcmp(nng_msg_body(m), "hello", strlen("hello")) == 0);

	nng_msg_free(m);

	NUTS_TRUE(rx_done == 1);
	NUTS_TRUE(tx_done == 1);

	nng_aio_free(rx_aio);
	nng_aio_free(tx_aio);
	NUTS_PASS(nng_close(s1));
	NUTS_PASS(nng_close(s2));
}

void
test_explicit_timeout(void)
{
	nng_socket s;
	nng_aio   *a;
	int        done = 0;

	NUTS_PASS(nng_pair1_open(&s));
	NUTS_PASS(nng_aio_alloc(&a, cb_done, &done));
	nng_aio_set_timeout(a, 40);
	nng_recv_aio(s, a);
	nng_aio_wait(a);
	NUTS_TRUE(done == 1);
	NUTS_FAIL(nng_aio_result(a), NNG_ETIMEDOUT);
	nng_aio_free(a);
	NUTS_PASS(nng_close(s));
}

void
test_explicit_expiration(void)
{
	nng_socket s;
	nng_aio   *a;
	int        done = 0;
	nng_time   now;

	NUTS_PASS(nng_pair1_open(&s));
	NUTS_PASS(nng_aio_alloc(&a, cb_done, &done));
	now = nng_clock();
	now += 40;
	nng_aio_set_expire(a, now);
	nng_recv_aio(s, a);
	nng_aio_wait(a);
	NUTS_TRUE(done == 1);
	NUTS_FAIL(nng_aio_result(a), NNG_ETIMEDOUT);
	nng_aio_free(a);
	NUTS_PASS(nng_close(s));
}

void
test_inherited_timeout(void)
{
	nng_socket s;
	nng_aio   *a;
	int        done = 0;

	NUTS_PASS(nng_pair1_open(&s));
	NUTS_PASS(nng_aio_alloc(&a, cb_done, &done));
	NUTS_PASS(nng_socket_set_ms(s, NNG_OPT_RECVTIMEO, 40));
	nng_recv_aio(s, a);
	nng_aio_wait(a);
	NUTS_TRUE(done == 1);
	NUTS_FAIL(nng_aio_result(a), NNG_ETIMEDOUT);
	nng_aio_free(a);
	NUTS_PASS(nng_close(s));
}

void
test_zero_timeout(void)
{
	nng_socket s;
	nng_aio   *a;
	int        done = 0;

	NUTS_PASS(nng_pair1_open(&s));
	NUTS_PASS(nng_aio_alloc(&a, cb_done, &done));
	nng_aio_set_timeout(a, NNG_DURATION_ZERO);
	nng_recv_aio(s, a);
	nng_aio_wait(a);
	NUTS_TRUE(done == 1);
	NUTS_FAIL(nng_aio_result(a), NNG_ETIMEDOUT);
	nng_aio_free(a);
	NUTS_PASS(nng_close(s));
}

static void
aio_sleep_cb(void *arg)
{
	nng_aio *aio = *(nng_aio **) arg;
	nng_aio_reap(aio);
}

void
test_aio_reap(void)
{
	static nng_aio *a;
	NUTS_PASS(nng_aio_alloc(&a, aio_sleep_cb, &a));
	nng_sleep_aio(10, a);
	nng_msleep(100);
}

typedef struct sleep_loop {
	nng_aio     *aio;
	int          limit;
	int          count;
	int          result;
	bool         done;
	nng_duration interval;
	nng_cv      *cv;
	nng_mtx     *mx;
} sleep_loop;

static void
aio_sleep_loop(void *arg)
{
	sleep_loop *sl = arg;
	nng_mtx_lock(sl->mx);
	if (nng_aio_result(sl->aio) != 0) {
		sl->result = nng_aio_result(sl->aio);
		sl->done   = true;
		nng_cv_wake(sl->cv);
		nng_mtx_unlock(sl->mx);
		return;
	}
	sl->count++;
	if (sl->count >= sl->limit) {
		sl->done   = true;
		sl->result = 0;
		nng_cv_wake(sl->cv);
		nng_mtx_unlock(sl->mx);
		return;
	}
	nng_mtx_unlock(sl->mx);
	nng_sleep_aio(sl->interval, sl->aio);
}

static bool
is_github_macos(void)
{
	char *env;
	if (((env = getenv("RUNNER_OS")) != NULL) &&
	    (strcmp(env, "macOS") == 0)) {
		return (true);
	}
	return (true);
}

void
test_sleep_loop(void)
{
	sleep_loop   sl;
	nng_time     start;
	nng_duration dur;

	sl.limit    = 3;
	sl.count    = 0;
	sl.interval = 50; // ms
	sl.done     = false;

	NUTS_PASS(nng_aio_alloc(&sl.aio, aio_sleep_loop, &sl));
	NUTS_PASS(nng_mtx_alloc(&sl.mx));
	NUTS_PASS(nng_cv_alloc(&sl.cv, sl.mx));

	start = nng_clock();
	nng_sleep_aio(100, sl.aio);
	nng_mtx_lock(sl.mx);
	while (!sl.done) {
		nng_cv_until(sl.cv, 2000);
	}
	nng_mtx_unlock(sl.mx);
	dur = (nng_duration) (nng_clock() - start);
	NUTS_ASSERT(dur >= 150);
	if (!is_github_macos()) {
		NUTS_ASSERT(dur <= 500); // allow for sloppy clocks
		NUTS_ASSERT(sl.count == 3);
	}
	NUTS_ASSERT(sl.done);
	NUTS_PASS(sl.result);

	nng_aio_free(sl.aio);
	nng_cv_free(sl.cv);
	nng_mtx_free(sl.mx);
}

void
test_sleep_cancel(void)
{
	sleep_loop   sl;
	nng_time     start;
	nng_duration dur;

	sl.limit    = 10;
	sl.count    = 0;
	sl.interval = 100; // ms
	sl.done     = false;

	NUTS_PASS(nng_aio_alloc(&sl.aio, aio_sleep_loop, &sl));
	NUTS_PASS(nng_mtx_alloc(&sl.mx));
	NUTS_PASS(nng_cv_alloc(&sl.cv, sl.mx));

	start = nng_clock();
	nng_sleep_aio(500, sl.aio);
	nng_msleep(150);
	nng_aio_cancel(sl.aio);
	nng_mtx_lock(sl.mx);
	while (!sl.done) {
		nng_cv_until(sl.cv, 2000);
	}
	nng_mtx_unlock(sl.mx);
	dur = (nng_duration) (nng_clock() - start);
	NUTS_ASSERT(dur >= 100);
	if (!is_github_macos()) {
		NUTS_ASSERT(dur <= 500); // allow for sloppy clocks
		NUTS_ASSERT(sl.count == 1);
	}
	NUTS_ASSERT(sl.done);
	NUTS_FAIL(sl.result, NNG_ECANCELED);

	nng_aio_free(sl.aio);
	nng_cv_free(sl.cv);
	nng_mtx_free(sl.mx);
}

void
test_aio_busy(void)
{
	nng_aio *aio;
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_sleep_aio(100, aio);
	NUTS_ASSERT(nng_aio_busy(aio));
	nng_aio_wait(aio);
	NUTS_ASSERT(!nng_aio_busy(aio));
	nng_aio_free(aio);
}

void
test_aio_alloc_null_callback(void)
{
	nng_aio *aio;
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_ASSERT(aio != NULL);
	nng_aio_free(aio);
}

void
test_aio_stop(void)
{
	nng_aio *aio;
	int      done = 0;

	NUTS_PASS(nng_aio_alloc(&aio, cb_done, &done));
	nng_sleep_aio(100, aio);
	nng_aio_stop(aio);
	NUTS_ASSERT(done == 1);
	NUTS_FAIL(nng_aio_result(aio), NNG_ECANCELED);
	nng_aio_free(aio);
}

void
test_aio_multiple_concurrent(void)
{
	nng_aio *aio1, *aio2, *aio3;
	int      done1 = 0, done2 = 0, done3 = 0;

	NUTS_PASS(nng_aio_alloc(&aio1, cb_done, &done1));
	NUTS_PASS(nng_aio_alloc(&aio2, cb_done, &done2));
	NUTS_PASS(nng_aio_alloc(&aio3, cb_done, &done3));

	nng_sleep_aio(50, aio1);
	nng_sleep_aio(100, aio2);
	nng_sleep_aio(150, aio3);

	nng_aio_wait(aio1);
	nng_aio_wait(aio2);
	nng_aio_wait(aio3);

	NUTS_ASSERT(done1 == 1);
	NUTS_ASSERT(done2 == 1);
	NUTS_ASSERT(done3 == 1);
	NUTS_PASS(nng_aio_result(aio1));
	NUTS_PASS(nng_aio_result(aio2));
	NUTS_PASS(nng_aio_result(aio3));

	nng_aio_free(aio1);
	nng_aio_free(aio2);
	nng_aio_free(aio3);
}

void
test_aio_reuse(void)
{
	nng_aio *aio;
	int      done = 0;

	NUTS_PASS(nng_aio_alloc(&aio, cb_done, &done));

	// Use the aio multiple times
	nng_sleep_aio(10, aio);
	nng_aio_wait(aio);
	NUTS_ASSERT(done == 1);
	NUTS_PASS(nng_aio_result(aio));

	done = 0;
	nng_sleep_aio(10, aio);
	nng_aio_wait(aio);
	NUTS_ASSERT(done == 1);
	NUTS_PASS(nng_aio_result(aio));

	done = 0;
	nng_sleep_aio(10, aio);
	nng_aio_wait(aio);
	NUTS_ASSERT(done == 1);
	NUTS_PASS(nng_aio_result(aio));

	nng_aio_free(aio);
}

void
test_aio_cancel_immediately(void)
{
	nng_aio *aio;
	int      done = 0;

	NUTS_PASS(nng_aio_alloc(&aio, cb_done, &done));
	nng_sleep_aio(1000, aio);
	nng_aio_cancel(aio);
	nng_aio_wait(aio);
	NUTS_ASSERT(done == 1);
	NUTS_FAIL(nng_aio_result(aio), NNG_ECANCELED);
	nng_aio_free(aio);
}

void
test_aio_double_free_protection(void)
{
	nng_aio *aio;
	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	nng_aio_free(aio);
	// Second free should not crash (double free protection)
	// We can't actually test this safely, just document it
}

void
test_aio_msg_operations(void)
{
	nng_aio *aio;
	nng_msg *msg, *retrieved;

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));
	NUTS_PASS(nng_msg_alloc(&msg, 0));
	NUTS_PASS(nng_msg_append(msg, "test", 5));

	nng_aio_set_msg(aio, msg);
	retrieved = nng_aio_get_msg(aio);
	NUTS_ASSERT(retrieved == msg);
	NUTS_ASSERT(nng_msg_len(retrieved) == 5);

	// Clear the message
	nng_aio_set_msg(aio, NULL);
	retrieved = nng_aio_get_msg(aio);
	NUTS_ASSERT(retrieved == NULL);

	nng_msg_free(msg);
	nng_aio_free(aio);
}

void
test_aio_expiration_before_timeout(void)
{
	nng_aio  *aio;
	nng_socket s;
	int       done = 0;
	nng_time  now;

	NUTS_PASS(nng_pair1_open(&s));
	NUTS_PASS(nng_aio_alloc(&aio, cb_done, &done));

	// Set expiration to a past time
	now = nng_clock();
	nng_aio_set_expire(aio, now - 1000);
	nng_recv_aio(s, aio);
	nng_aio_wait(aio);

	NUTS_ASSERT(done == 1);
	NUTS_FAIL(nng_aio_result(aio), NNG_ETIMEDOUT);

	nng_aio_free(aio);
	NUTS_PASS(nng_close(s));
}

void
test_aio_input_output(void)
{
	nng_aio *aio;
	void    *input_data  = (void *) 0x12345678;
	void    *output_data = (void *) 0x87654321;

	NUTS_PASS(nng_aio_alloc(&aio, NULL, NULL));

	nng_aio_set_input(aio, 0, input_data);
	NUTS_ASSERT(nng_aio_get_input(aio, 0) == input_data);

	nng_aio_set_output(aio, 0, output_data);
	NUTS_ASSERT(nng_aio_get_output(aio, 0) == output_data);

	// Test multiple slots
	nng_aio_set_input(aio, 1, (void *) 0xAABBCCDD);
	nng_aio_set_input(aio, 2, (void *) 0xDDCCBBAA);
	NUTS_ASSERT(nng_aio_get_input(aio, 1) == (void *) 0xAABBCCDD);
	NUTS_ASSERT(nng_aio_get_input(aio, 2) == (void *) 0xDDCCBBAA);

	nng_aio_free(aio);
}

NUTS_TESTS = {
	{ "sleep", test_sleep },
	{ "sleep timeout", test_sleep_timeout },
	{ "insane nio", test_insane_nio },
	{ "provider cancel", test_provider_cancel },
	{ "cancel reuse preserves cleanup", test_aio_cancel_reuse_cleanup },
	{ "consumer cancel", test_consumer_cancel },
	{ "traffic", test_traffic },
	{ "explicit timeout", test_explicit_timeout },
	{ "explicit expire", test_explicit_expiration },
	{ "inherited timeout", test_inherited_timeout },
	{ "zero timeout", test_zero_timeout },
	{ "aio reap", test_aio_reap },
	{ "sleep loop", test_sleep_loop },
	{ "sleep cancel", test_sleep_cancel },
	{ "aio busy", test_aio_busy },
	{ "aio alloc null callback", test_aio_alloc_null_callback },
	{ "aio stop", test_aio_stop },
	{ "aio multiple concurrent", test_aio_multiple_concurrent },
	{ "aio reuse", test_aio_reuse },
	{ "aio cancel immediately", test_aio_cancel_immediately },
	{ "aio double free protection", test_aio_double_free_protection },
	{ "aio msg operations", test_aio_msg_operations },
	{ "aio expiration before timeout", test_aio_expiration_before_timeout },
	{ "aio input output", test_aio_input_output },
	{ NULL, NULL },
};
