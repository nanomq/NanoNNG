//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include "http_api.h"

#include <nuts.h>

extern void nni_http_conn_test_reset_fini_count(void);
extern int  nni_http_conn_test_get_fini_count(void);
extern void nni_http_conn_test_stop_write(nni_http_conn *);

void
test_http_conn_fini_stopped_write(void)
{
	nni_http_conn *conn = NULL;

	NUTS_PASS(nni_init());
	nni_http_conn_test_reset_fini_count();
	NUTS_PASS(nni_http_conn_init(&conn, NULL));
	nni_http_conn_test_stop_write(conn);
	nni_http_conn_fini(conn);
	nni_reap_drain();
	NUTS_TRUE(nni_http_conn_test_get_fini_count() == 1);
}

void
test_http_conn_fini_canceled_read(void)
{
	nng_stream_listener *l     = NULL;
	nng_stream_dialer   *d     = NULL;
	nng_aio             *laio  = NULL;
	nng_aio             *daio  = NULL;
	nng_aio             *raio  = NULL;
	nng_stream          *s1    = NULL;
	nng_stream          *s2    = NULL;
	nni_http_conn       *conn  = NULL;
	nng_sockaddr         sa;
	char                 addr[64];
	uint8_t              buf[16];
	nng_iov              iov = { .iov_buf = buf, .iov_len = sizeof(buf) };

	NUTS_PASS(nni_init());
	NUTS_PASS(nng_aio_alloc(&laio, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&daio, NULL, NULL));
	NUTS_PASS(nng_aio_alloc(&raio, NULL, NULL));
	NUTS_PASS(nng_stream_listener_alloc(&l, "tcp://127.0.0.1:0"));
	NUTS_PASS(nng_stream_listener_listen(l));
	NUTS_PASS(nng_stream_listener_get_addr(l, NNG_OPT_LOCADDR, &sa));
	uint8_t *p = (void *) &sa.s_in.sa_port;
	snprintf(addr, sizeof(addr), "tcp://127.0.0.1:%u",
	    (unsigned) (((unsigned) p[0] << 8) | p[1]));
	NUTS_PASS(nng_stream_dialer_alloc(&d, addr));

	nni_http_conn_test_reset_fini_count();
	for (int i = 0; i < 32; i++) {
		nng_stream_listener_accept(l, laio);
		nng_stream_dialer_dial(d, daio);
		nng_aio_wait(laio);
		nng_aio_wait(daio);
		NUTS_PASS(nng_aio_result(laio));
		NUTS_PASS(nng_aio_result(daio));
		s1 = nng_aio_get_output(laio, 0);
		s2 = nng_aio_get_output(daio, 0);

		NUTS_PASS(nni_http_conn_init(&conn, s1));
		NUTS_PASS(nng_aio_set_iov(raio, 1, &iov));
		nni_http_read(conn, raio);
		// Race peer close + user read cancel + immediate fini.
		nng_stream_close(s2);
		nng_aio_cancel(raio);
		nni_http_conn_fini(conn);
		nng_aio_wait(raio);
		nng_stream_free(s2);
	}
	nni_reap_drain();
	NUTS_TRUE(nni_http_conn_test_get_fini_count() == 32);

	nng_stream_dialer_free(d);
	nng_stream_listener_free(l);
	nng_aio_free(laio);
	nng_aio_free(daio);
	nng_aio_free(raio);
}

NUTS_TESTS = {
	{ "HTTP connection fini with stopped write AIO",
	    test_http_conn_fini_stopped_write },
	{ "HTTP connection fini with canceled/busy read AIO",
	    test_http_conn_fini_canceled_read },
	{ NULL, NULL },
};
