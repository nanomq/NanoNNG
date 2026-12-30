// SPDX-License-Identifier: MIT
//
// End-to-end test for HTTP server and HTTP client over Unix Domain Sockets
// (http+uds://), including socket permissions, server hold deduplication,
// Host/URI decoupling (curl --unix-socket semantics), and Expect: 100-continue.
//

#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nng/nng.h>
#include <nng/supplemental/http/http.h>

#include "convey.h"

static void
http_uds_echo_handler(nng_aio *aio)
{
	nng_http_req *req  = nng_aio_get_input(aio, 0);
	nng_http_res *res  = NULL;
	void         *data = NULL;
	size_t        sz   = 0;
	const char   *host = nng_http_req_get_header(req, "Host");
	int           rv;

	if ((rv = nng_http_res_alloc(&res)) != 0) {
		nng_aio_finish(aio, rv);
		return;
	}
	nng_http_res_set_status(res, NNG_HTTP_STATUS_OK);
	if (host != NULL) {
		nng_http_res_set_header(res, "X-Received-Host", host);
	}
	nng_http_res_set_header(
	    res, "X-Received-Uri", nng_http_req_get_uri(req));
	nng_http_req_get_data(req, &data, &sz);
	if (sz > 0 && data != NULL) {
		nng_http_res_copy_data(res, data, sz);
	} else {
		const char *ok = "uds-get-ok";
		nng_http_res_copy_data(res, ok, strlen(ok));
	}
	nng_aio_set_output(aio, 0, res);
	nng_aio_finish(aio, 0);
}

static void
run_http_uds_test(const char *path, mode_t perms)
{
	char              uds_url_str[256];
	nng_url          *uds_url = NULL;
	nng_url          *req_url = NULL;
	nng_http_server  *srv     = NULL;
	nng_http_server  *srv2    = NULL;
	nng_http_handler *h       = NULL;
	nng_http_client  *cli     = NULL;
	nng_http_conn    *conn    = NULL;
	nng_http_req     *req     = NULL;
	nng_http_res     *res     = NULL;
	nng_aio          *aio     = NULL;
	struct stat       st;
	void             *rdata   = NULL;
	size_t            rsz     = 0;
	nng_sockaddr      addr;

	snprintf(uds_url_str, sizeof(uds_url_str), "http+uds://%s", path);
	So(nng_url_parse(&uds_url, uds_url_str) == 0);
	So(nng_http_server_hold(&srv, uds_url) == 0);
	So(nng_http_server_hold(&srv2, uds_url) == 0);
	So(srv2 == srv);
	nng_http_server_release(srv2);

	So(nng_http_req_alloc(&req, uds_url) == 0);
	So(strcmp(nng_http_req_get_header(req, "Host"), "localhost") == 0);
	So(strcmp(nng_http_req_get_uri(req), "/") == 0);
	nng_http_req_free(req);

	So(nng_http_server_set_uds_permissions(srv, 01000) == NNG_EINVAL);
	So(nng_http_server_set_uds_permissions(srv, perms) == 0);

	So(nng_http_handler_alloc(&h, "/api/v4", http_uds_echo_handler) == 0);
	So(nng_http_handler_set_tree(h) == 0);
	So(nng_http_handler_set_method(h, NULL) == 0);
	So(nng_http_handler_collect_body(h, true, 1024 * 1024) == 0);
	So(nng_http_server_add_handler(srv, h) == 0);
	So(nng_http_server_start(srv) == 0);

	So(nng_http_server_set_uds_permissions(srv, 0600) == NNG_EBUSY);
	So(nng_http_server_get_addr(srv, &addr) == 0);
	So(addr.s_family == NNG_AF_IPC);
	So(strcmp(addr.s_ipc.sa_path, path) == 0);
	So(stat(path, &st) == 0);
	So(S_ISSOCK(st.st_mode));
	So((st.st_mode & 0777) == perms);

	// 1) GET request: dial http+uds://, send http://localhost/api/v4/brokers
	So(nng_aio_alloc(&aio, NULL, NULL) == 0);
	nng_aio_set_timeout(aio, 3000);
	So(nng_http_client_alloc(&cli, uds_url) == 0);
	nng_http_client_connect(cli, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	conn = nng_aio_get_output(aio, 0);
	So(conn != NULL);

	So(nng_url_parse(&req_url, "http://localhost/api/v4/brokers") == 0);
	So(nng_http_req_alloc(&req, req_url) == 0);
	So(nng_http_req_set_header(req, "Connection", "close") == 0);
	So(nng_http_res_alloc(&res) == 0);

	nng_http_conn_transact(conn, req, res, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	So(nng_http_res_get_status(res) == NNG_HTTP_STATUS_OK);
	So(strcmp(nng_http_res_get_header(res, "X-Received-Host"),
	       "localhost") == 0);
	So(strcmp(nng_http_res_get_header(res, "X-Received-Uri"),
	       "/api/v4/brokers") == 0);
	nng_http_res_get_data(res, &rdata, &rsz);
	So(rsz == strlen("uds-get-ok"));
	So(memcmp(rdata, "uds-get-ok", rsz) == 0);

	nng_http_conn_close(conn);
	nng_http_req_free(req);
	nng_http_res_free(res);
	nng_http_client_free(cli);
	nng_url_free(req_url);

	// 2) POST with Expect: 100-continue (> 2KB body), matching libcurl behavior
	const size_t body_len = 4096;
	char        *body     = malloc(body_len);
	So(body != NULL);
	for (size_t i = 0; i < body_len; i++) {
		body[i] = (char) ('A' + (i % 26));
	}

	So(nng_http_client_alloc(&cli, uds_url) == 0);
	// The high-level transaction must consume the interim response.
	So(nng_http_req_alloc(&req, uds_url) == 0);
	So(nng_http_req_set_method(req, "POST") == 0);
	So(nng_http_req_set_uri(req, "/api/v4/mqtt/publish") == 0);
	So(nng_http_req_set_header(req, "Expect", "100-continue") == 0);
	So(nng_http_req_set_data(req, body, body_len) == 0);
	So(nng_http_res_alloc(&res) == 0);
	nng_http_client_transact(cli, req, res, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	So(nng_http_res_get_status(res) == NNG_HTTP_STATUS_OK);
	nng_http_res_get_data(res, &rdata, &rsz);
	So(rsz == body_len);
	So(memcmp(rdata, body, body_len) == 0);
	nng_http_req_free(req);
	nng_http_res_free(res);

	nng_http_client_connect(cli, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	conn = nng_aio_get_output(aio, 0);
	So(conn != NULL);

	char hdr[512];
	int  hlen = snprintf(hdr, sizeof(hdr),
	    "POST /api/v4/mqtt/publish HTTP/1.1\r\n"
	    "Host: localhost\r\n"
	    "Content-Type: application/json\r\n"
	    "Expect: 100-continue\r\n"
	    "Content-Length: %zu\r\n"
	    "Connection: close\r\n"
	    "\r\n",
	    body_len);
	So(hlen > 0);

	nng_iov iov;
	iov.iov_buf = hdr;
	iov.iov_len = (size_t) hlen;
	So(nng_aio_set_iov(aio, 1, &iov) == 0);
	nng_http_conn_write_all(conn, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);

	// Read the interim response before sending the body. The AIO
	// timeout provides the bound even on slower CI machines.
	// Expect immediate "HTTP/1.1 100 Continue\r\n\r\n"
	const char *want_100 = "HTTP/1.1 100 Continue\r\n\r\n";
	char        got_100[64];
	memset(got_100, 0, sizeof(got_100));
	iov.iov_buf = got_100;
	iov.iov_len = strlen(want_100);
	So(nng_aio_set_iov(aio, 1, &iov) == 0);
	nng_http_conn_read_all(conn, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	So(memcmp(got_100, want_100, strlen(want_100)) == 0);

	// Remove the handler while the body is pending. This request has
	// already selected it and owns a reference through completion.
	So(nng_http_server_del_handler(srv, h) == 0);
	nng_http_handler_free(h);

	// Now send body and read 200 OK response
	iov.iov_buf = body;
	iov.iov_len = body_len;
	So(nng_aio_set_iov(aio, 1, &iov) == 0);
	nng_http_conn_write_all(conn, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);

	So(nng_http_res_alloc(&res) == 0);
	nng_http_conn_read_res(conn, res, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	So(nng_http_res_get_status(res) == NNG_HTTP_STATUS_OK);

	const char *cl = nng_http_res_get_header(res, "Content-Length");
	So(cl != NULL);
	size_t rlen = (size_t) strtoull(cl, NULL, 10);
	So(rlen == body_len);
	char *rbuf = malloc(rlen);
	So(rbuf != NULL);
	iov.iov_buf = rbuf;
	iov.iov_len = rlen;
	So(nng_aio_set_iov(aio, 1, &iov) == 0);
	nng_http_conn_read_all(conn, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	So(memcmp(rbuf, body, body_len) == 0);

	free(rbuf);
	free(body);
	nng_http_conn_close(conn);
	nng_http_res_free(res);
	nng_http_client_free(cli);
	nng_aio_free(aio);

	nng_http_server_stop(srv);
	nng_http_server_release(srv);
	nng_url_free(uds_url);
	So(access(path, F_OK) != 0);
}

TestMain("HTTP over UDS", {
	Convey("Same path can be restarted with a different mode", {
		char dir[] = "/tmp/nng-http-uds-XXXXXX";
		char path[128];
		So(mkdtemp(dir) != NULL);
		snprintf(path, sizeof(path), "%s/rest.sock", dir);
		run_http_uds_test(path, 0600);
		run_http_uds_test(path, 0660);
		run_http_uds_test(path, 0666);
		So(rmdir(dir) == 0);
	});
	Convey("Distinct paths and TCP use separate servers", {
		nng_http_server *a;
		nng_http_server *b;
		nng_http_server *tcp;
		nng_url         *url;

		So(nng_url_parse(&url, "http+uds:///tmp/a.sock") == 0);
		So(nng_http_server_hold(&a, url) == 0);
		nng_url_free(url);
		So(nng_url_parse(&url, "http+uds:///tmp/b.sock") == 0);
		So(nng_http_server_hold(&b, url) == 0);
		nng_url_free(url);
		So(a != b);

		So(nng_url_parse(&url, "http://127.0.0.1:0") == 0);
		So(nng_http_server_hold(&tcp, url) == 0);
		nng_url_free(url);
		So(tcp != a && tcp != b);
		So(nng_http_server_set_uds_permissions(tcp, 0600) == NNG_ENOTSUP);
		nng_http_server_release(tcp);
		nng_http_server_release(a);
		nng_http_server_release(b);
	});
})
