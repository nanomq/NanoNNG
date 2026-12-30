//
// Copyright 2021 Staysail Systems, Inc. <info@staysail.tech>
// Copyright 2018 Capitar IT Group BV <info@capitar.com>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

// Basic HTTP client tests.

#ifndef _WIN32
#include <arpa/inet.h>
#endif

#include <nng/nng.h>
#include <nng/supplemental/http/http.h>
#include <nng/supplemental/tls/tls.h>

#include "core/nng_impl.h"
#include "supplemental/http/http_api.h"
#include "convey.h"
#include "trantest.h"

static const char redirect_reply[] =
	"HTTP/1.1 301 Moved Permanently\r\nLocation: /elsewhere\r\n"
	"Content-Type: text/plain\r\nContent-Length: 8\r\n\r\nredirect";

// Use a raw TCP peer to send real chunked data. The static NNG handlers
// tested below always emit a Content-Length, even at the /chunked path.
static const char chunked_body[] = "chunked transfer works fine!!";

// Exercise reads spanning the headers, chunk lengths, data and trailer.
static const char *chunked_reply[] = {
	"HTTP/1.1 200 OK\r\nContent-Type: text/pl",
	"ain\r\nTransfer-Encoding: chunked\r\n\r",
	"\n8;nng=1\r",
	"\nchunked ",
	"\r\na\r\ntransfer w\r\nB\r\norks fine!",
	"!\r\n0\r\nX-Chunk-Trailer: nng\r",
	"\n\r\n",
	NULL,
};

// The reply above is served over TCP, which does not preserve write
// boundaries, so that exchange cannot guarantee that
// nni_http_chunks_parse() ever had to resume mid token.  The streams below
// are handed to the parser directly instead, in every piece size from a
// single byte up to the whole stream, which does guarantee it.  Between
// them they cover single and multi digit sizes, both hex letter cases,
// chunk extensions, several trailer fields and no trailer at all.
#define CHUNK_A "The quick brown fox jumps over " // 31 == 0x1f
#define CHUNK_B "the lazy dog!!!"                 // 15 == 0xF
#define CHUNK_C " Pack my box XYZ"                // 16 == 0x10

static const char chunked_multi[] = "1f\r\n" CHUNK_A "\r\nF\r\n" CHUNK_B
                                    "\r\n10\r\n" CHUNK_C
                                    "\r\n0\r\nX-A: 1\r\nX-B: 2\r\n\r\n";
static const char chunked_multi_body[] = CHUNK_A CHUNK_B CHUNK_C;

static const char chunked_ext[]      = "1F;a=b;c\r\n" CHUNK_A "\r\n0\r\n\r\n";
static const char chunked_ext_body[] = CHUNK_A;

// Malformed streams; the parser has to reject every one of these.
static const char *chunked_bad[] = {
	"2\r\nabXX0\r\n\r\n",               // data not followed by CRLF
	"2\r\nab\r\nzz\r\n\r\n",            // bad hex digit in a size line
	"8;x\nchunked \r\n0\r\n\r\n",       // bare LF in a chunk extension
	"1\r\na\r\n0\r\nX-\x01: 1\r\n\r\n", // control byte in the trailer
	"8\rXchunked \r\n0\r\n\r\n",        // CR in a size line, no LF
	"\r\n0\r\n\r\n",                    // size line starts with CR
	";x=y\r\n0\r\n\r\n",                // size line starts with an extension
	NULL,
};

// Parses one stream in fixed size pieces, so that the parser has to resume
// wherever the piece boundaries fall.  Collects the chunk data into out.
// A parse that finishes early, or that stops making progress, is a failure.
static int
chunk_feed(const char *str, size_t n, size_t piece, char *out, size_t outsz,
    size_t *outlen)
{
	nni_http_chunks *cl;
	nni_http_chunk * ch  = NULL;
	size_t           i   = 0;
	size_t           off = 0;
	int              rv  = NNG_EAGAIN;

	*outlen = 0;
	if ((rv = nni_http_chunks_init(&cl, 0)) != 0) {
		return (rv);
	}
	while (i < n) {
		size_t len = 0;
		size_t k   = piece < (n - i) ? piece : (n - i);

		rv = nni_http_chunks_parse(cl, (void *) (str + i), k, &len);
		if ((rv != 0) && (rv != NNG_EAGAIN)) {
			nni_http_chunks_free(cl);
			return (rv);
		}
		if ((rv == NNG_EAGAIN) && (len == 0)) {
			nni_http_chunks_free(cl); // no forward progress
			return (NNG_ESTATE);
		}
		i += len;
		if (rv == 0) {
			break;
		}
	}
	// A finished parse has to land exactly on the end of the stream;
	// stopping short means the parser lost track of where it was.
	if ((rv == 0) && (i != n)) {
		nni_http_chunks_free(cl);
		return (NNG_ESTATE);
	}
	while ((rv == 0) &&
	    ((ch = nni_http_chunks_iter(cl, ch)) != NULL)) {
		if ((off + nni_http_chunk_size(ch)) > outsz) {
			nni_http_chunks_free(cl);
			return (NNG_EMSGSIZE);
		}
		memcpy(out + off, nni_http_chunk_data(ch),
		    nni_http_chunk_size(ch));
		off += nni_http_chunk_size(ch);
	}
	*outlen = off;
	nni_http_chunks_free(cl);
	return (rv);
}

// Runs one good stream through every piece size.  Returns the piece size
// that failed, or zero if all of them parsed to the expected body.
static size_t
chunk_check_splits(const char *wire, const char *body)
{
	char   out[128];
	size_t n = strlen(wire);
	size_t piece;

	for (piece = 1; piece <= n; piece++) {
		size_t len = 0;
		int    rv;

		rv = chunk_feed(wire, n, piece, out, sizeof(out), &len);
		if (rv != 0) {
			printf("piece %u: parse failed: %s\n",
			    (unsigned) piece, nng_strerror(rv));
			return (piece);
		}
		if ((len != strlen(body)) || (memcmp(out, body, len) != 0)) {
			printf("piece %u: body mismatch, got %u bytes\n",
			    (unsigned) piece, (unsigned) len);
			return (piece);
		}
	}
	return (0);
}

// Returns the piece size at which a malformed stream was wrongly accepted,
// or zero if it was rejected at every piece size.
static size_t
chunk_check_rejected(const char *wire)
{
	char   out[128];
	size_t n = strlen(wire);
	size_t piece;

	for (piece = 1; piece <= n; piece++) {
		size_t len = 0;

		if (chunk_feed(wire, n, piece, out, sizeof(out), &len) !=
		    NNG_EPROTO) {
			printf("piece %u: bad stream was not rejected\n",
			    (unsigned) piece);
			return (piece);
		}
	}
	return (0);
}

// Consumes a request, up to and including the end of its headers.  Every
// request of this test is a GET of the root that names the server as its
// host; anything else is a protocol error.
static int
raw_read_req(nng_stream *s, nng_aio *aio, const char *host)
{
	char   buf[1024];
	size_t got = 0;

	while (got < sizeof(buf) - 1) {
		nng_iov iov;
		int     rv;

		iov.iov_buf = buf + got;
		iov.iov_len = sizeof(buf) - 1 - got;
		if ((rv = nng_aio_set_iov(aio, 1, &iov)) != 0) {
			return (rv);
		}
		nng_stream_recv(s, aio);
		nng_aio_wait(aio);
		if ((rv = nng_aio_result(aio)) != 0) {
			return (rv);
		}
		got += nng_aio_count(aio);
		buf[got] = '\0';
		if (strstr(buf, "\r\n\r\n") != NULL) {
			if ((strncmp(buf, "GET / HTTP/1.1\r\n", 16) != 0) ||
			    (strstr(buf, host) == NULL)) {
				return (NNG_EPROTO);
			}
			return (0);
		}
	}
	return (NNG_EMSGSIZE);
}

// Writes the whole buffer, tolerating short sends.
static int
raw_write_all(nng_stream *s, nng_aio *aio, const char *data, size_t len)
{
	while (len > 0) {
		nng_iov iov;
		int     rv;

		iov.iov_buf = (void *) data;
		iov.iov_len = len;
		if ((rv = nng_aio_set_iov(aio, 1, &iov)) != 0) {
			return (rv);
		}
		nng_stream_send(s, aio);
		nng_aio_wait(aio);
		if ((rv = nng_aio_result(aio)) != 0) {
			return (rv);
		}
		data += nng_aio_count(aio);
		len -= nng_aio_count(aio);
	}
	return (0);
}

// ----------------------------------------------------------------------
// Tests
// ----------------------------------------------------------------------

TestMain("HTTP Client", {
    // 提升所有指针的作用域，根除 ASan 的 stack-use-after-scope 报错
    nng_aio *        aio = NULL;
    nng_http_client *cli = NULL;
    nng_http_conn *  http = NULL;
    nng_url *        url = NULL;
    nng_http_req *   req = NULL;
    nng_http_res *   res = NULL;
    nng_http_res *   res1 = NULL;
    nng_http_res *   res2 = NULL;
    void *           data = NULL;
    size_t           sz = 0;
    nng_http_conn *  conn = NULL;

    // Server Variables
    nng_http_server * svr = NULL;
    nng_url *         svr_url = NULL;
    nng_http_handler *h200 = NULL;
    nng_http_handler *h301 = NULL;
    nng_http_handler *hchunk = NULL;
    char              url_200[64];
    char              url_301[64];
    char              url_chunked[64];

    Convey("Given a mock HTTP server", {
        svr_url = NULL; svr = NULL;
        h200 = NULL; h301 = NULL; hchunk = NULL;

        So(nng_url_parse(&svr_url, "http://127.0.0.1:0") == 0);
        So(nng_http_server_hold(&svr, svr_url) == 0);

        // 使用 NNG 原生的 static handler，彻底避免 AIO 阻塞或内存泄漏
        So(nng_http_handler_alloc_static(&h200, "/200", "hello", 5, "text/plain") == 0);
        So(nng_http_server_add_handler(svr, h200) == 0);

        So(nng_http_handler_alloc_static(&h301, "/301", "redirect", 8, "text/plain") == 0);
        So(nng_http_server_add_handler(svr, h301) == 0);

        So(nng_http_handler_alloc_static(&hchunk, "/chunked", "chunked_data", 12, "text/plain") == 0);
        So(nng_http_server_add_handler(svr, hchunk) == 0);

        So(nng_http_server_start(svr) == 0);

        nng_sockaddr addr;
        So(nng_http_server_get_addr(svr, &addr) == 0);
        uint16_t port = 0;
        
        // 安全获取系统分配的动态端口 (NNG 内部 sa_port 使用网络字节序)
        if (addr.s_family == NNG_AF_INET) {
            port = ntohs(addr.s_in.sa_port);
        } else if (addr.s_family == NNG_AF_INET6) {
            port = ntohs(addr.s_in6.sa_port);
        }

        snprintf(url_200, sizeof(url_200), "http://127.0.0.1:%u/200", port);
        snprintf(url_301, sizeof(url_301), "http://127.0.0.1:%u/301", port);
        snprintf(url_chunked, sizeof(url_chunked), "http://127.0.0.1:%u/chunked", port);

        Reset({
            if (svr) nng_http_server_release(svr);
            if (svr_url) nng_url_free(svr_url);
        });

        Convey("Given a TCP connection to local server", {
            aio = NULL; cli = NULL; http = NULL; url = NULL;

            So(nng_aio_alloc(&aio, NULL, NULL) == 0);
            So(nng_url_parse(&url, url_200) == 0);

            nng_aio_set_timeout(aio, 10000);
            So(nng_http_client_alloc(&cli, url) == 0);
            nng_http_client_connect(cli, aio);
            nng_aio_wait(aio);
            So(nng_aio_result(aio) == 0); 
            http = nng_aio_get_output(aio, 0);
            
            Reset({
                if (http) { nng_http_conn_close(http); }
                if (cli)  { nng_http_client_free(cli); }
                if (aio)  { nng_aio_free(aio); }
                if (url)  { nng_url_free(url); }
            });

            Convey("We can initiate a message", {
                req = NULL; res = NULL;

                So(http != NULL);

                So(nng_http_req_alloc(&req, url) == 0);
                So(nng_http_res_alloc(&res) == 0);
                Reset({
                    if (req) nng_http_req_free(req);
                    if (res) nng_http_res_free(res);
                });
                
                nng_http_conn_write_req(http, req, aio);
                nng_aio_wait(aio);
                So(nng_aio_result(aio) == 0);
                
                nng_http_conn_read_res(http, res, aio);
                nng_aio_wait(aio);
                So(nng_aio_result(aio) == 0);
                So(nng_http_res_get_status(res) == 200);

                Convey("The message contents are correct", {
                    const char *cstr;
                    nng_iov     iov;

                    data = NULL; sz = 0;

                    cstr = nng_http_res_get_header(res, "Content-Length");
                    So(cstr != NULL);
                    sz = atoi(cstr);
                    So(sz == 5);

                    data = nng_alloc(sz);
                    So(data != NULL);
                    Reset({ if (data) nng_free(data, sz); });

                    iov.iov_buf = data;
                    iov.iov_len = sz;
                    So(nng_aio_set_iov(aio, 1, &iov) == 0);

                    nng_http_conn_read_all(http, aio);
                    nng_aio_wait(aio);
                    So(nng_aio_result(aio) == 0);
                    So(nng_aio_count(aio) == sz);

                    So(memcmp(data, "hello", 5) == 0); 
                });
            });
        });

        Convey("Given a client", {
            aio = NULL; cli = NULL; url = NULL;

            So(nng_aio_alloc(&aio, NULL, NULL) == 0);
            So(nng_url_parse(&url, url_301) == 0);
            So(nng_http_client_alloc(&cli, url) == 0);
            nng_aio_set_timeout(aio, 10000); 

            Reset({
                if (cli) nng_http_client_free(cli);
                if (url) nng_url_free(url);
                if (aio) nng_aio_free(aio);
            });

            Convey("One off exchange works", {
                req = NULL; res = NULL; data = NULL;
                size_t  len = 0;

                So(nng_http_req_alloc(&req, url) == 0);
                So(nng_http_res_alloc(&res) == 0);
                Reset({
                    if (req) nng_http_req_free(req);
                    if (res) nng_http_res_free(res);
                });

                nng_http_client_transact(cli, req, res, aio);
                nng_aio_wait(aio);
                So(nng_aio_result(aio) == 0);
                So(nng_http_res_get_status(res) == 200); // 统一验证 200
                
                nng_http_res_get_data(res, &data, &len);
                So(len == 8);
                So(memcmp(data, "redirect", 8) == 0);
            });

            Convey("Connection reuse works", {
                req = NULL; res1 = NULL; res2 = NULL; conn = NULL; data = NULL;
                size_t len = 0;

                So(nng_http_req_alloc(&req, url) == 0);
                So(nng_http_res_alloc(&res1) == 0);
                So(nng_http_res_alloc(&res2) == 0);
                Reset({
                    if (req)  nng_http_req_free(req);
                    if (res1) nng_http_res_free(res1);
                    if (res2) nng_http_res_free(res2);
                });

                nng_http_client_connect(cli, aio);
                nng_aio_wait(aio);
                So(nng_aio_result(aio) == 0);
                conn = nng_aio_get_output(aio, 0);
                
                nng_aio_set_timeout(aio, 1400);
                nng_http_conn_transact(conn, req, res1, aio);
                nng_aio_wait(aio);
                So(nng_aio_result(aio) == 0);
                So(nng_http_res_get_status(res1) == 200);
                nng_http_res_get_data(res1, &data, &len);
                So(len == 8);
                So(memcmp(data, "redirect", 8) == 0);

                nng_aio_set_timeout(aio, 1400);
                nng_http_conn_transact(conn, req, res2, aio);
                nng_aio_wait(aio);
                So(nng_aio_result(aio) == 0);
                So(nng_http_res_get_status(res2) == 200);
                nng_http_res_get_data(res2, &data, &len);
                So(len == 8);
                So(memcmp(data, "redirect", 8) == 0);
                
                if (conn != NULL) {
                    nng_http_conn_close(conn);
                }
            });
        });

        Convey("Static handler with a fixed length body", {
            aio = NULL; cli = NULL; url = NULL;

            So(nng_aio_alloc(&aio, NULL, NULL) == 0);
            So(nng_url_parse(&url, url_chunked) == 0);
            So(nng_http_client_alloc(&cli, url) == 0);
            nng_aio_set_timeout(aio, 10000);

            Reset({
                if (cli) nng_http_client_free(cli);
                if (url) nng_url_free(url);
                if (aio) nng_aio_free(aio);
            });

            Convey("One off exchange works", {
                req = NULL; res = NULL; data = NULL;
                size_t len = 0;

                So(nng_http_req_alloc(&req, url) == 0);
                So(nng_http_res_alloc(&res) == 0);
                Reset({
                    if (req) nng_http_req_free(req);
                    if (res) nng_http_res_free(res);
                });

                nng_http_client_transact(cli, req, res, aio);
                nng_aio_wait(aio);
                So(nng_aio_result(aio) == 0);
                So(nng_http_res_get_status(res) == 200);
                
                nng_http_res_get_data(res, &data, &len);
                So(len == 12);
                So(memcmp(data, "chunked_data", 12) == 0);
            });
        });
    });

	// Keep the peer and its I/O separate from the client's transaction.
	nng_stream_listener *listener = NULL;
	nng_stream          *peer = NULL;
	nng_stream          *once = NULL;
	nng_aio             *io = NULL;

	Convey("Raw HTTP responses on a persistent connection", {
		char target[64];
		char host[64];
		int  port;

		So(nng_stream_listener_alloc(
			   &listener, "tcp://127.0.0.1:0") == 0);
		So(nng_stream_listener_listen(listener) == 0);
		So(nng_stream_listener_get_int(
			   listener, NNG_OPT_TCP_BOUND_PORT, &port) == 0);
		snprintf(target, sizeof(target), "http://127.0.0.1:%d/", port);
		snprintf(host, sizeof(host), "\r\nHost: 127.0.0.1:%d\r\n", port);
		So(nng_url_parse(&url, target) == 0);
		So(nng_http_client_alloc(&cli, url) == 0);
		So(nng_http_req_alloc(&req, url) == 0);
		So(nng_http_res_alloc(&res) == 0);
		So(nng_aio_alloc(&io, NULL, NULL) == 0);
		So(nng_aio_alloc(&aio, NULL, NULL) == 0);
		nng_aio_set_timeout(io, 3000);
		nng_aio_set_timeout(aio, 3000);
		nng_stream_listener_accept(listener, io);
		nng_http_client_connect(cli, aio);
		nng_aio_wait(aio);
		So(nng_aio_result(aio) == 0);
		conn = nng_aio_get_output(aio, 0);
		nng_aio_wait(io);
		So(nng_aio_result(io) == 0);
		peer = nng_aio_get_output(io, 0);

		Reset({
			nng_http_conn_close(conn);
			nng_aio_free(aio);
			nng_aio_free(io);
			nng_stream_free(peer);
			nng_stream_listener_free(listener);
			nng_http_client_free(cli);
			nng_http_req_free(req);
			nng_http_res_free(res);
			nng_url_free(url);
		});

		Convey("One-off client transaction reads a chunked body", {
			// The client API opens its own connection.
			nng_stream_listener_accept(listener, io);
			nng_http_client_transact(cli, req, res, aio);
			nng_aio_wait(io);
			So(nng_aio_result(io) == 0);
			once = nng_aio_get_output(io, 0);
			Reset({ nng_stream_free(once); });
			So(raw_read_req(once, io, host) == 0);
			for (int i = 0; chunked_reply[i] != NULL; i++) {
				const char *part = chunked_reply[i];
				So(raw_write_all(once, io, part, strlen(part)) == 0);
			}
			nng_aio_wait(aio);
			So(nng_aio_result(aio) == 0);
			So(nng_http_res_get_status(res) == 200);
			const char *type = nng_http_res_get_header(res, "Content-Type");
			So(type != NULL && strcmp(type, "text/plain") == 0);
			nng_http_res_get_data(res, &data, &sz);
			So(sz == strlen(chunked_body));
			So(memcmp(data, chunked_body, sz) == 0);
		});

		Convey("Interim responses, chunked body and redirect", {
			const char *value;
			const char  interim[] =
				"HTTP/1.1 103 Early Hints\r\nX-Interim: yes\r\n\r\n"
				"HTTP/1.1 100 Continue\r\n\r\n";

			nng_http_conn_transact(conn, req, res, aio);
			So(raw_read_req(peer, io, host) == 0);
			So(raw_write_all(
				   peer, io, interim, sizeof(interim) - 1) == 0);
			for (int i = 0; chunked_reply[i] != NULL; i++) {
				const char *part = chunked_reply[i];
				So(raw_write_all(peer, io, part,
				       strlen(part)) == 0);
			}
			nng_aio_wait(aio);
			So(nng_aio_result(aio) == 0);
			So(nng_http_res_get_status(res) == 200);
			So(nng_http_res_get_header(res, "X-Interim") == NULL);
			value = nng_http_res_get_header(res, "Content-Type");
			So(value != NULL);
			So(strcmp(value, "text/plain") == 0);
			nng_http_res_get_data(res, &data, &sz);
			So(sz == strlen(chunked_body));
			So(memcmp(data, chunked_body, sz) == 0);

			nng_http_conn_transact(conn, req, res, aio);
			So(raw_read_req(peer, io, host) == 0);
			So(raw_write_all(peer, io, redirect_reply,
				   sizeof(redirect_reply) - 1) == 0);
			nng_aio_wait(aio);
			So(nng_aio_result(aio) == 0);
			So(nng_http_res_get_status(res) == 301);
			value = nng_http_res_get_header(res, "Location");
			So(value != NULL);
			So(strcmp(value, "/elsewhere") == 0);
			nng_http_res_get_data(res, &data, &sz);
			So(sz == strlen("redirect"));
			So(memcmp(data, "redirect", sz) == 0);
		});

		Convey("A protocol switch completes the transaction", {
			const char switching[] =
				"HTTP/1.1 101 Switching Protocols\r\n"
				"Connection: Upgrade\r\nUpgrade: sample\r\n\r\n";

			nng_http_conn_transact(conn, req, res, aio);
			So(raw_read_req(peer, io, host) == 0);
			So(raw_write_all(
				   peer, io, switching, sizeof(switching) - 1) == 0);
			nng_aio_wait(aio);
			So(nng_aio_result(aio) == 0);
			So(nng_http_res_get_status(res) ==
				NNG_HTTP_STATUS_SWITCHING);
		});

		Convey("Client times out waiting for a response", {
			nng_http_conn_write_req(conn, req, aio);
			nng_aio_wait(aio);
			So(nng_aio_result(aio) == 0);
			So(raw_read_req(peer, io, host) == 0);
			nng_aio_set_timeout(aio, 100);
			nng_http_conn_read_res(conn, res, aio);
			nng_aio_wait(aio);
			So(nng_aio_result(aio) == NNG_ETIMEDOUT);
		});
	});

	Convey("Chunk parser resumes at every boundary", {
		char        wire[256];
		const char *chunks;
		int         i;

		wire[0] = '\0';
		for (i = 0; chunked_reply[i] != NULL; i++) {
			So(strlen(wire) + strlen(chunked_reply[i]) <
			    sizeof(wire));
			strcat(wire, chunked_reply[i]);
		}
		So((chunks = strstr(wire, "\r\n\r\n")) != NULL);
		chunks += 4; // skip the status line and headers

		So(chunk_check_splits(chunks, chunked_body) == 0);
		So(chunk_check_splits(chunked_multi, chunked_multi_body) == 0);
		So(chunk_check_splits(chunked_ext, chunked_ext_body) == 0);

		for (i = 0; chunked_bad[i] != NULL; i++) {
			So(chunk_check_rejected(chunked_bad[i]) == 0);
		}
	});
})
