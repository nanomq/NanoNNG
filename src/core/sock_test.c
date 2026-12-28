//
// Copyright 2020 Staysail Systems, Inc. <info@staysail.tech>
// Copyright 2018 Capitar IT Group BV <info@capitar.com>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include "core/nng_impl.h"
#include <nuts.h>
#ifdef NNG_HAVE_MQTT_QUIC_CLIENT
#include <nng/mqtt/mqtt_quic_client.h>
#endif

void
test_recv_timeout(void)
{
	nng_socket s1;
	uint64_t   now;
	nng_msg *  msg = NULL;

	NUTS_OPEN(s1);
	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_RECVTIMEO, 10));
	NUTS_CLOCK(now);
	NUTS_FAIL(nng_recvmsg(s1, &msg, 0), NNG_ETIMEDOUT);
	NUTS_TRUE(msg == NULL);
	NUTS_BEFORE(now + 500);
	NUTS_AFTER(now + 9);
	NUTS_CLOSE(s1);
}

void
test_recv_nonblock(void)
{
	nng_socket s1;
	uint64_t   now;
	nng_msg *  msg = NULL;

	NUTS_OPEN(s1);
	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_RECVTIMEO, 10));
	NUTS_CLOCK(now);
	NUTS_FAIL(nng_recvmsg(s1, &msg, NNG_FLAG_NONBLOCK), NNG_EAGAIN);
	NUTS_TRUE(msg == NULL);
	NUTS_BEFORE(now + 500);
	NUTS_CLOSE(s1);
}

void
test_send_timeout(void)
{
	nng_socket s1;
	uint64_t   now;
	nng_msg *  msg;

	NUTS_OPEN(s1);
	NUTS_PASS(nng_msg_alloc(&msg, 0));
	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_SENDTIMEO, 100));
	NUTS_CLOCK(now);
	NUTS_FAIL(nng_sendmsg(s1, msg, 0), NNG_ETIMEDOUT);
	NUTS_BEFORE(now + 500);
	NUTS_AFTER(now + 9);
	nng_msg_free(msg);
	NUTS_CLOSE(s1);
}

void
test_send_nonblock(void)
{
	nng_socket s1;
	uint64_t   now;
	nng_msg *  msg;

	NUTS_OPEN(s1);
	NUTS_PASS(nng_msg_alloc(&msg, 0));
	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_SENDTIMEO, 500));
	NUTS_CLOCK(now);
	NUTS_FAIL(nng_sendmsg(s1, msg, NNG_FLAG_NONBLOCK), NNG_EAGAIN);
	NUTS_BEFORE(now + 100);
	nng_msg_free(msg);
	NUTS_CLOSE(s1);
}

void
test_readonly_options(void)
{
	nng_socket s1;
	NUTS_OPEN(s1);
	NUTS_FAIL(nng_socket_set_int(s1, NNG_OPT_RECVFD, 0), NNG_EREADONLY);
	NUTS_FAIL(nng_socket_set_int(s1, NNG_OPT_SENDFD, 0), NNG_EREADONLY);
	NUTS_CLOSE(s1);
}

void
test_socket_base(void)
{
	nng_socket s1 = NNG_SOCKET_INITIALIZER;

	NUTS_TRUE(nng_socket_id(s1) < 0);
	NUTS_PASS(nng_pair1_open(&s1));
	NUTS_TRUE(nng_socket_id(s1) > 0);

	// Cannot set bogus options
	NUTS_FAIL(nng_socket_set_bool(s1, "BAD_OPT", false), NNG_ENOTSUP);

	NUTS_CLOSE(s1);
}

void
test_socket_name(void)
{
	nng_socket s1;
	char       name[128]; // 64 is max
	char *     str;
	long       id;
	char *     end;
	size_t     sz;

	sz = sizeof(name);
	NUTS_OPEN(s1);
	NUTS_PASS(nng_socket_get(s1, NNG_OPT_SOCKNAME, name, &sz));
	NUTS_TRUE(sz > 0 && sz < 64);
	NUTS_TRUE(sz == strlen(name) + 1);
	id = strtol(name, &end, 10);
	NUTS_TRUE(id == (long) s1.id);
	NUTS_TRUE(end != NULL && *end == '\0');

	NUTS_PASS(nng_socket_set(s1, NNG_OPT_SOCKNAME, "hello", 6));
	sz = sizeof(name);
	NUTS_PASS(nng_socket_get(s1, NNG_OPT_SOCKNAME, name, &sz));
	NUTS_TRUE(sz == 6);
	NUTS_MATCH(name, "hello");

	memset(name, 'A', 64);
	name[64] = '\0';

	// strings must be NULL terminated
	NUTS_FAIL(nng_socket_set(s1, NNG_OPT_SOCKNAME, name, 5), NNG_EINVAL);

	NUTS_PASS(nng_socket_get_string(s1, NNG_OPT_SOCKNAME, &str));
	NUTS_ASSERT(str != NULL);
	NUTS_TRUE(strlen(str) == 5);
	NUTS_MATCH(str, "hello");
	nng_strfree(str);

	NUTS_CLOSE(s1);
}

void
test_socket_name_oversize(void)
{
	nng_socket s1;
	char       name[256]; // 64 is max
	size_t     sz = sizeof(name);

	memset(name, 'A', sz);
	NUTS_OPEN(s1);

	NUTS_FAIL(nng_socket_set(s1, NNG_OPT_SOCKNAME, name, sz), NNG_EINVAL);
	name[sz - 1] = '\0';
	NUTS_FAIL(nng_socket_set(s1, NNG_OPT_SOCKNAME, name, sz), NNG_EINVAL);

	strcpy(name, "hello");
	NUTS_PASS(nng_socket_set(s1, NNG_OPT_SOCKNAME, name, sz));
	sz = sizeof(name);
	memset(name, 'B', sz);
	NUTS_PASS(nng_socket_get(s1, NNG_OPT_SOCKNAME, name, &sz));
	NUTS_TRUE(sz == 6);
	NUTS_MATCH(name, "hello");
	NUTS_CLOSE(s1);
}

void
test_send_recv(void)
{
	nng_socket   s1;
	nng_socket   s2;
	int          len;
	size_t       sz;
	nng_duration to = 3000; // 3 seconds
	char *       buf;
	char *       a = "inproc://t1";

	NUTS_OPEN(s1);
	NUTS_OPEN(s2);

	NUTS_PASS(nng_socket_set_int(s1, NNG_OPT_RECVBUF, 1));
	NUTS_PASS(nng_socket_get_int(s1, NNG_OPT_RECVBUF, &len));
	NUTS_TRUE(len == 1);

	NUTS_PASS(nng_socket_set_int(s1, NNG_OPT_SENDBUF, 1));
	NUTS_PASS(nng_socket_set_int(s2, NNG_OPT_SENDBUF, 1));

	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_SENDTIMEO, to));
	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_RECVTIMEO, to));
	NUTS_PASS(nng_socket_set_ms(s2, NNG_OPT_SENDTIMEO, to));
	NUTS_PASS(nng_socket_set_ms(s2, NNG_OPT_RECVTIMEO, to));

	NUTS_PASS(nng_listen(s1, a, NULL, 0));
	NUTS_PASS(nng_dial(s2, a, NULL, 0));

	NUTS_PASS(nng_send(s1, "abc", 4, 0));
	NUTS_PASS(nng_recv(s2, &buf, &sz, NNG_FLAG_ALLOC));
	NUTS_TRUE(buf != NULL);
	NUTS_TRUE(sz == 4);
	NUTS_TRUE(memcmp(buf, "abc", 4) == 0);
	nng_free(buf, sz);

	NUTS_CLOSE(s1);
	NUTS_CLOSE(s2);
}

void
test_send_recv_zero_length(void)
{
	nng_socket   s1;
	nng_socket   s2;
	int          len;
	size_t       sz;
	nng_duration to = 3000; // 3 seconds
	char *       buf;
	char *       a = "inproc://send-recv-zero-length";

	NUTS_OPEN(s1);
	NUTS_OPEN(s2);

	NUTS_PASS(nng_socket_set_int(s1, NNG_OPT_RECVBUF, 1));
	NUTS_PASS(nng_socket_get_int(s1, NNG_OPT_RECVBUF, &len));
	NUTS_TRUE(len == 1);

	NUTS_PASS(nng_socket_set_int(s1, NNG_OPT_SENDBUF, 1));
	NUTS_PASS(nng_socket_set_int(s2, NNG_OPT_SENDBUF, 1));

	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_SENDTIMEO, to));
	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_RECVTIMEO, to));
	NUTS_PASS(nng_socket_set_ms(s2, NNG_OPT_SENDTIMEO, to));
	NUTS_PASS(nng_socket_set_ms(s2, NNG_OPT_RECVTIMEO, to));

	NUTS_PASS(nng_listen(s1, a, NULL, 0));
	NUTS_PASS(nng_dial(s2, a, NULL, 0));

	NUTS_PASS(nng_send(s1, "", 0, 0));
	NUTS_PASS(nng_recv(s2, &buf, &sz, NNG_FLAG_ALLOC));
	NUTS_TRUE(buf == NULL);
	NUTS_TRUE(sz == 0);
	nng_free(buf, sz);

	NUTS_CLOSE(s1);
	NUTS_CLOSE(s2);
}

void
test_connection_refused(void)
{
	nng_socket s1;

	NUTS_OPEN(s1);
	NUTS_FAIL(nng_dial(s1, "inproc://no", NULL, 0), NNG_ECONNREFUSED);
	NUTS_CLOSE(s1);
}

void
test_late_connection(void)
{
	char *     buf;
	size_t     sz;
	nng_socket s1;
	nng_socket s2;
	char *     a = "inproc://asy";

	NUTS_OPEN(s1);
	NUTS_OPEN(s2);

	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_RECONNMINT, 10));
	NUTS_PASS(nng_socket_set_ms(s1, NNG_OPT_RECONNMAXT, 10));

	NUTS_PASS(nng_dial(s1, a, NULL, NNG_FLAG_NONBLOCK));
	NUTS_PASS(nng_listen(s2, a, NULL, 0));
	nng_msleep(100);
	NUTS_PASS(nng_send(s1, "abc", 4, 0));
	NUTS_PASS(nng_recv(s2, &buf, &sz, NNG_FLAG_ALLOC));
	NUTS_TRUE(sz == 4);
	NUTS_TRUE(memcmp(buf, "abc", 4) == 0);
	nng_free(buf, sz);

	NUTS_CLOSE(s1);
	NUTS_CLOSE(s2);
}

void
test_address_busy(void)
{
	char *       a = "inproc://eaddrinuse";
	nng_listener l = NNG_LISTENER_INITIALIZER;
	nng_dialer   d = NNG_DIALER_INITIALIZER;
	nng_socket   s1;
	nng_socket   s2;

	NUTS_OPEN(s1);
	NUTS_OPEN(s2);

	NUTS_TRUE(nng_listener_id(l) < 0);
	NUTS_PASS(nng_listen(s1, a, &l, 0));
	NUTS_TRUE(nng_listener_id(l) > 0);

	// Cannot start another one.
	NUTS_FAIL(nng_listen(s1, a, NULL, 0), NNG_EADDRINUSE);

	// We can't restart it -- it's already running
	NUTS_FAIL(nng_listener_start(l, 0), NNG_ESTATE);

	// We can connect to it.
	NUTS_TRUE(nng_dialer_id(d) < 0);
	NUTS_PASS(nng_dial(s2, a, &d, 0));
	NUTS_TRUE(nng_dialer_id(d) > 0);

	NUTS_CLOSE(s1);
	NUTS_CLOSE(s2);
}

void
test_endpoint_types(void)
{
	nng_socket   s1;
	nng_dialer   d = NNG_DIALER_INITIALIZER;
	nng_listener l = NNG_LISTENER_INITIALIZER;
	nng_dialer   d2;
	nng_listener l2;
	char *       a = "inproc://mumble...";
	bool         b;

	NUTS_OPEN(s1);

	NUTS_TRUE(nng_dialer_id(d) < 0);
	NUTS_PASS(nng_dialer_create(&d, s1, a));
	NUTS_TRUE(nng_dialer_id(d) > 0);

	// Forge a listener
	l2.id = nng_dialer_id(d);
	NUTS_FAIL(nng_listener_get_bool(l2, NNG_OPT_RAW, &b), NNG_ENOENT);
	NUTS_FAIL(nng_listener_close(l2), NNG_ENOENT);
	NUTS_PASS(nng_dialer_close(d));

	NUTS_TRUE(nng_listener_id(l) < 0);
	NUTS_PASS(nng_listener_create(&l, s1, a));
	NUTS_TRUE(nng_listener_id(l) > 0);

	// Forge a dialer
	d2.id = nng_listener_id(l);
	NUTS_FAIL(nng_dialer_get_bool(d2, NNG_OPT_RAW, &b), NNG_ENOENT);
	NUTS_FAIL(nng_dialer_close(d2), NNG_ENOENT);
	NUTS_PASS(nng_listener_close(l));

	NUTS_CLOSE(s1);
}

void
test_bad_url(void)
{
	nng_socket s1;

	NUTS_OPEN(s1);
	NUTS_FAIL(nng_dial(s1, "bogus://1", NULL, 0), NNG_ENOTSUP);
	NUTS_FAIL(nng_listen(s1, "bogus://2", NULL, 0), NNG_ENOTSUP);
	NUTS_CLOSE(s1);
}

void
test_url_option(void)
{
	nng_socket   s1;
	char         url[NNG_MAXADDRLEN];
	nng_listener l;
	nng_dialer   d;
	size_t       sz;

	NUTS_OPEN(s1);

	// Listener
	NUTS_PASS(nng_listener_create(&l, s1, "inproc://url1"));
	memset(url, 0, sizeof(url));
	sz = sizeof(url);
	NUTS_PASS(nng_listener_get(l, NNG_OPT_URL, url, &sz));
	NUTS_MATCH(url, "inproc://url1");
	NUTS_FAIL(nng_listener_set(l, NNG_OPT_URL, url, sz), NNG_EREADONLY);
	sz = sizeof(url);

	// Dialer
	NUTS_PASS(nng_dialer_create(&d, s1, "inproc://url2"));
	NUTS_PASS(nng_dialer_get(d, NNG_OPT_URL, url, &sz));
	NUTS_MATCH(url, "inproc://url2");
	NUTS_FAIL(nng_dialer_set(d, NNG_OPT_URL, url, sz), NNG_EREADONLY);

	NUTS_CLOSE(s1);
}

void
test_listener_options(void)
{
	nng_socket   s1;
	nng_listener l;
	size_t       sz;

	NUTS_OPEN(s1);

#ifndef NNG_ELIDE_DEPRECATED
	// Create a listener with the specified options
	NUTS_PASS(nng_socket_set_size(s1, NNG_OPT_RECVMAXSZ, 543));
	NUTS_PASS(nng_listener_create(&l, s1, "inproc://listener_opts"));
	NUTS_PASS(nng_listener_get_size(l, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 543);

	// Verify endpoint overrides
	NUTS_PASS(nng_listener_set_size(l, NNG_OPT_RECVMAXSZ, 678));
	NUTS_PASS(nng_listener_get_size(l, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 678);
	NUTS_PASS(nng_socket_get_size(s1, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 543);

	// And socket overrides again
	NUTS_PASS(nng_socket_set_size(s1, NNG_OPT_RECVMAXSZ, 911));
	NUTS_PASS(nng_listener_get_size(l, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 911);
#else
	NUTS_PASS(nng_listener_create(&l, s1, "inproc://listener_opts"));
	NUTS_PASS(nng_listener_set_size(l, NNG_OPT_RECVMAXSZ, 678));
	NUTS_PASS(nng_listener_get_size(l, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 678);
#endif

	// Cannot set invalid options
	NUTS_FAIL(nng_listener_set_size(l, "BAD_OPT", 1), NNG_ENOTSUP);
	NUTS_FAIL(
	    nng_listener_set_bool(l, NNG_OPT_RECVMAXSZ, true), NNG_EBADTYPE);
	NUTS_FAIL(nng_listener_set(l, NNG_OPT_RECVMAXSZ, &sz, 1), NNG_EINVAL);

	// Cannot set inappropriate options
	NUTS_FAIL(
	    nng_listener_set_string(l, NNG_OPT_SOCKNAME, "1"), NNG_ENOTSUP);

	NUTS_FAIL(nng_listener_set_bool(l, NNG_OPT_RAW, true), NNG_ENOTSUP);
	NUTS_FAIL(nng_listener_set_ms(l, NNG_OPT_RECONNMINT, 1), NNG_ENOTSUP);
	NUTS_FAIL(nng_listener_set_string(l, NNG_OPT_SOCKNAME, "bogus"),
	    NNG_ENOTSUP);

	// Read only options
	NUTS_FAIL(nng_listener_set_string(l, NNG_OPT_URL, "inproc://junk"),
	    NNG_EREADONLY);

	NUTS_CLOSE(s1);
}

void
test_dialer_options(void)
{
	nng_socket s1;
	nng_dialer d;
	size_t     sz;

	NUTS_OPEN(s1);

#ifndef NNG_ELIDE_DEPRECATED
	// NOTE: This test will fail if eliding deprecated behavior.
	// Create a dialer with the specified options
	NUTS_PASS(nng_socket_set_size(s1, NNG_OPT_RECVMAXSZ, 543));
	NUTS_PASS(nng_dialer_create(&d, s1, "inproc://dialer_opts"));
	NUTS_PASS(nng_dialer_get_size(d, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 543);

	// Verify endpoint overrides
	NUTS_PASS(nng_dialer_set_size(d, NNG_OPT_RECVMAXSZ, 678));
	NUTS_PASS(nng_dialer_get_size(d, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 678);
	NUTS_PASS(nng_socket_get_size(s1, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 543);

	// And socket overrides again
	NUTS_PASS(nng_socket_set_size(s1, NNG_OPT_RECVMAXSZ, 911));
	NUTS_PASS(nng_dialer_get_size(d, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 911);
#else
	NUTS_PASS(nng_dialer_create(&d, s1, "inproc://dialer_opts"));
	NUTS_PASS(nng_dialer_set_size(d, NNG_OPT_RECVMAXSZ, 678));
	NUTS_PASS(nng_dialer_get_size(d, NNG_OPT_RECVMAXSZ, &sz));
	NUTS_TRUE(sz == 678);
#endif

	// Cannot set invalid options
	NUTS_FAIL(nng_dialer_set_size(d, "BAD_OPT", 1), NNG_ENOTSUP);
	NUTS_FAIL(
	    nng_dialer_set_bool(d, NNG_OPT_RECVMAXSZ, true), NNG_EBADTYPE);
	NUTS_FAIL(nng_dialer_set(d, NNG_OPT_RECVMAXSZ, &sz, 1), NNG_EINVAL);

	// Cannot set inappropriate options
	NUTS_FAIL(
	    nng_dialer_set_string(d, NNG_OPT_SOCKNAME, "1"), NNG_ENOTSUP);
	NUTS_FAIL(nng_dialer_set_bool(d, NNG_OPT_RAW, true), NNG_ENOTSUP);
	NUTS_FAIL(nng_dialer_set_ms(d, NNG_OPT_SENDTIMEO, 1), NNG_ENOTSUP);
	NUTS_FAIL(
	    nng_dialer_set_string(d, NNG_OPT_SOCKNAME, "bogus"), NNG_ENOTSUP);

	// Read only options
	NUTS_FAIL(nng_dialer_set_string(d, NNG_OPT_URL, "inproc://junk"),
	    NNG_EREADONLY);

	NUTS_CLOSE(s1);
}

void
test_endpoint_absent_options(void)
{
	size_t       s;
	int          i;
	nng_duration t;
	bool         b;
	nng_dialer   d;
	nng_listener l;
	d.id = 1999;
	l.id = 1999;

	NUTS_FAIL(nng_dialer_set_size(d, NNG_OPT_RECVMAXSZ, 10), NNG_ENOENT);
	NUTS_FAIL(nng_listener_set_size(l, NNG_OPT_RECVMAXSZ, 10), NNG_ENOENT);

	NUTS_FAIL(nng_dialer_get_bool(d, NNG_OPT_RAW, &b), NNG_ENOENT);
	NUTS_FAIL(nng_listener_get_bool(l, NNG_OPT_RAW, &b), NNG_ENOENT);

	NUTS_FAIL(nng_dialer_get_size(d, NNG_OPT_RECVMAXSZ, &s), NNG_ENOENT);
	NUTS_FAIL(nng_listener_get_size(l, NNG_OPT_RECVMAXSZ, &s), NNG_ENOENT);

	NUTS_FAIL(nng_dialer_get_int(d, NNG_OPT_RAW, &i), NNG_ENOENT);
	NUTS_FAIL(nng_listener_get_int(l, NNG_OPT_RAW, &i), NNG_ENOENT);

	NUTS_FAIL(nng_dialer_get_ms(d, NNG_OPT_RECVTIMEO, &t), NNG_ENOENT);
	NUTS_FAIL(nng_listener_get_ms(l, NNG_OPT_SENDTIMEO, &t), NNG_ENOENT);
}

void
test_timeout_options(void)
{
	nng_socket   s1;
	nng_duration to;
	size_t       sz;

	char *cases[] = {
		NNG_OPT_RECVTIMEO,
		NNG_OPT_SENDTIMEO,
		NNG_OPT_RECONNMAXT,
		NNG_OPT_RECONNMINT,
		NULL,
	};

	NUTS_OPEN(s1);
	for (int i = 0; cases[i] != NULL; i++) {
		bool b;
		TEST_CASE(cases[i]);

		// Can't receive a duration into zero bytes.
		sz = 0;
		NUTS_FAIL(nng_socket_get(s1, cases[i], &to, &sz), NNG_EINVAL);

		// Type mismatches
		NUTS_FAIL(nng_socket_get_bool(s1, cases[i], &b), NNG_EBADTYPE);
		sz = 1;
		NUTS_FAIL(nng_socket_get(s1, cases[i], &b, &sz), NNG_EINVAL);

		// Can set a valid duration
		NUTS_PASS(nng_socket_set_ms(s1, cases[i], 1234));
		NUTS_PASS(nng_socket_get_ms(s1, cases[i], &to));
		NUTS_TRUE(to == 1234);

		to = 0;
		sz = sizeof(to);
		NUTS_PASS(nng_socket_get(s1, cases[i], &to, &sz));
		NUTS_TRUE(to == 1234);
		NUTS_TRUE(sz == sizeof(to));

		// Can't set a negative duration
		NUTS_FAIL(nng_socket_set_ms(s1, cases[i], -5), NNG_EINVAL);

		// Can't pass a buf too small for duration
		sz = sizeof(to) - 1;
		to = 1;
		NUTS_FAIL(nng_socket_set(s1, cases[i], &to, sz), NNG_EINVAL);
	}
	NUTS_CLOSE(s1);
}

void
test_size_options(void)
{
	nng_socket s1;
	size_t     val;
	size_t     sz;
	char *     opt;

	char *cases[] = {
		NNG_OPT_RECVMAXSZ,
		NULL,
	};

	NUTS_OPEN(s1);
	for (int i = 0; (opt = cases[i]) != NULL; i++) {
		TEST_CASE(opt);

		// Can't receive a size into zero bytes.
		sz = 0;
		NUTS_FAIL(nng_socket_get(s1, opt, &val, &sz), NNG_EINVAL);

		// Can set a valid duration
		NUTS_PASS(nng_socket_set_size(s1, opt, 1234));
		NUTS_PASS(nng_socket_get_size(s1, opt, &val));
		NUTS_TRUE(val == 1234);

		val = 0;
		sz  = sizeof(val);
		NUTS_PASS(nng_socket_get(s1, opt, &val, &sz));
		NUTS_TRUE(val == 1234);
		NUTS_TRUE(sz == sizeof(val));

		// Can't pass a buf too small for size
		sz  = sizeof(val) - 1;
		val = 1;
		NUTS_FAIL(nng_socket_set(s1, opt, &val, sz), NNG_EINVAL);

		// We limit the limit to 4GB. Clear it if you want to
		// ship more than 4GB at a time.
#if defined(_WIN64) || defined(_LP64)
		val = 0x10000u;
		val <<= 30u;
		NUTS_FAIL(nng_socket_set_size(s1, opt, val), NNG_EINVAL);
		NUTS_PASS(nng_socket_get_size(s1, opt, &val));
		NUTS_TRUE(val == 1234);
#endif
	}
	NUTS_CLOSE(s1);
}

static struct {
	nng_socket     src, dst;
	nng_ctx        ctx;
	void         (*fini)(void *);
	int            lookup_rv;
	int            replace_rv;
	int            close_rv;
	nni_atomic_int finished;
} migration;

// Simulate a protocol callback that reenters the context API during fini.
static void
lookup_on_fini(void *data)
{
	nng_duration timeout;

	migration.lookup_rv = nng_ctx_get_ms(
	    migration.ctx, NNG_OPT_RECVTIMEO, &timeout);
	migration.fini(data);
}

static void
replace_thread(void *arg)
{
	NNI_ARG_UNUSED(arg);
	migration.replace_rv = nng_sock_replace(migration.src, migration.dst);
	nni_atomic_inc(&migration.finished);
}

static void
close_destination_thread(void *arg)
{
	NNI_ARG_UNUSED(arg);
	migration.close_rv = nng_close(migration.dst);
	nni_atomic_inc(&migration.finished);
}

// The caller holds a source reference. Wait until replacement has reserved
// both sockets and is waiting for that reference.
static void
start_blocked_replace(nni_thr *thread)
{
	nng_duration timeout;
	uint64_t     deadline;
	int          rv;

	nni_atomic_init(&migration.finished);
	NUTS_PASS(nni_thr_init(thread, replace_thread, NULL));
	nni_thr_run(thread);
	deadline = nuts_clock() + 2000;
	while ((rv = nng_ctx_get_ms(migration.ctx, NNG_OPT_RECVTIMEO,
	            &timeout)) == 0 && nuts_clock() < deadline) {
		nuts_sleep(1);
	}
	NUTS_TRUE(rv == NNG_EBUSY);
}

static void
test_replace_context(void)
{
	nni_ctx      *held;
	nni_thr       thread;
	nng_duration  timeout;
	nng_ctx       other, extra;

	NUTS_PASS(nng_rep0_open(&migration.src));
	NUTS_PASS(nng_rep0_open(&migration.dst));
	NUTS_FAIL(nng_sock_replace(migration.src, migration.src), NNG_EINVAL);
	NUTS_PASS(nng_socket_set_ms(migration.dst, NNG_OPT_RECVTIMEO, 42));
	NUTS_PASS(nng_ctx_open(&migration.ctx, migration.src));
	NUTS_PASS(nng_ctx_open(&other, migration.dst));
	NUTS_PASS(nni_ctx_find(&held, migration.ctx.id, false));
	migration.fini                    = nni_ctx_proto_ops(held)->ctx_fini;
	nni_ctx_proto_ops(held)->ctx_fini = lookup_on_fini;

	start_blocked_replace(&thread);
	NUTS_FAIL(nng_ctx_open(&extra, migration.src), NNG_EBUSY);
	NUTS_FAIL(nng_ctx_open(&extra, migration.dst), NNG_EBUSY);
	NUTS_FAIL(nng_ctx_close(migration.ctx), NNG_EBUSY);
	NUTS_FAIL(nng_sock_replace(migration.dst, migration.src), NNG_EBUSY);
	// The destination is reserved against another migration, but its
	// independent contexts are still usable.
	NUTS_PASS(nng_ctx_get_ms(other, NNG_OPT_RECVTIMEO, &timeout));
	NUTS_TRUE(timeout == 42);
	NUTS_PASS(nng_ctx_close(other));
	nni_ctx_rele(held);
	nni_thr_fini(&thread);
	NUTS_PASS(migration.replace_rv);
	NUTS_TRUE(migration.lookup_rv == NNG_EBUSY);
	NUTS_CLOSE(migration.src);

	NUTS_PASS(nng_ctx_get_ms(migration.ctx, NNG_OPT_RECVTIMEO, &timeout));
	NUTS_TRUE(timeout == 42);
	NUTS_PASS(nni_ctx_find(&held, migration.ctx.id, false));
	nni_ctx_proto_ops(held)->ctx_fini = lookup_on_fini;
	nni_ctx_rele(held);
	NUTS_CLOSE(migration.dst);
	NUTS_TRUE(migration.lookup_rv == NNG_ECLOSED);
}

static void
test_replace_destination_shutdown(void)
{
	nni_ctx *held;
	nni_thr  replace, closer;
	uint64_t deadline;

	NUTS_PASS(nng_rep0_open(&migration.src));
	NUTS_PASS(nng_rep0_open(&migration.dst));
	NUTS_PASS(nng_ctx_open(&migration.ctx, migration.src));
	NUTS_PASS(nni_ctx_find(&held, migration.ctx.id, false));
	start_blocked_replace(&replace);
	NUTS_PASS(nni_thr_init(&closer, close_destination_thread, NULL));
	nni_thr_run(&closer);

	// Both calls must return with the reference still held. Release it
	// even on timeout so we can join both threads and report the failure.
	deadline = nuts_clock() + 2000;
	while (nni_atomic_get(&migration.finished) != 2 &&
	    nuts_clock() < deadline) {
		nuts_sleep(1);
	}
	NUTS_TRUE(nni_atomic_get(&migration.finished) == 2);
	nni_ctx_rele(held);
	nni_thr_fini(&replace);
	nni_thr_fini(&closer);
	NUTS_PASS(migration.close_rv);
	NUTS_FAIL(migration.replace_rv, NNG_ECLOSED);
	NUTS_PASS(nng_ctx_close(migration.ctx));
	NUTS_CLOSE(migration.src);
}

static void
test_replace_closed_destination(void)
{
	nng_socket src, dst;
	nng_ctx    ctx;

	NUTS_PASS(nng_rep0_open(&src));
	NUTS_PASS(nng_rep0_open(&dst));
	NUTS_PASS(nng_ctx_open(&ctx, src));
	NUTS_PASS(nng_close(dst));
	NUTS_FAIL(nng_sock_replace(src, dst), NNG_ECLOSED);
	NUTS_PASS(nng_ctx_close(ctx));
	// Closing must not wait on a reference leaked by the failed lookup.
	NUTS_CLOSE(src);
}

#ifdef NNG_HAVE_MQTT_QUIC_CLIENT
static void
test_replace_quic_v5_context(void)
{
	nng_socket src, dst;
	nng_ctx    ctx[2];
	nng_aio   *recv[2];

	NUTS_PASS(nng_mqttv5_quic_client_open(&src));
	NUTS_PASS(nng_mqttv5_quic_client_open(&dst));
	for (int i = 0; i < 2; i++) {
		NUTS_PASS(nng_ctx_open(&ctx[i], src));
		NUTS_PASS(nng_aio_alloc(&recv[i], NULL, NULL));
		nng_ctx_recv(ctx[i], recv[i]);
	}
	NUTS_PASS(nng_sock_replace(src, dst));
	NUTS_CLOSE(src);
	for (int i = 0; i < 2; i++) {
		nng_aio_wait(recv[i]);
		NUTS_FAIL(nng_aio_result(recv[i]), NNG_ECLOSED);
		nng_ctx_recv(ctx[i], recv[i]);
	}
	NUTS_CLOSE(dst);
	for (int i = 0; i < 2; i++) {
		nng_aio_wait(recv[i]);
		NUTS_FAIL(nng_aio_result(recv[i]), NNG_ECLOSED);
		nng_aio_free(recv[i]);
	}
}
#endif

NUTS_TESTS = {
	{ "replace context", test_replace_context },
	{ "replace destination shutdown", test_replace_destination_shutdown },
	{ "replace closed destination", test_replace_closed_destination },
#ifdef NNG_HAVE_MQTT_QUIC_CLIENT
	{ "replace QUIC v5 context", test_replace_quic_v5_context },
#endif
	{ "recv timeout", test_recv_timeout },
	{ "recv non-block", test_recv_nonblock },
	{ "send timeout", test_send_timeout },
	{ "send non-block", test_send_nonblock },
	{ "read only options", test_readonly_options },
	{ "socket base", test_socket_base },
	{ "socket name", test_socket_name },
	{ "socket name oversize", test_socket_name_oversize },
	{ "send recv", test_send_recv },
	{ "send recv zero length", test_send_recv_zero_length },
	{ "connection refused", test_connection_refused },
	{ "late connection", test_late_connection },
	{ "address busy", test_address_busy },
	{ "bad url", test_bad_url },
	{ "url option", test_url_option },
	{ "listener options", test_listener_options },
	{ "dialer options", test_dialer_options },
	{ "timeout options", test_timeout_options },
	{ "size options", test_size_options },
	{ "endpoint absent options", test_endpoint_absent_options },
	{ "endpoint types", test_endpoint_types },

	{ NULL, NULL },
};
