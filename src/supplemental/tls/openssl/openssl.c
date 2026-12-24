//
// Copyright 2024 NanoMQ Team, Inc. <wangwei@emqx.io>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/crypto.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

// Follow the suggestion from Sliepen. https://stackoverflow.com/questions/69079419/how-i-can-read-more-than-16384-bytes-using-openssl-tls
#define OPEN_BUF_SZ 16000

//#define OPEN_DEBUG 1
//#define OPEN_TRACE 1

#ifdef OPEN_TRACE

#define trace(format, arg...)                                                 \
	do {                                                                  \
		fprintf(stderr, ">>>[%s] " format "\n", __FUNCTION__, ##arg); \
	} while (0)

#else

#define trace(format, arg...)                                                 \
	do {                                                                  \
	} while (0)

#endif

#ifdef OPEN_DEBUG

static void
print_hex(char *str, const uint8_t *data, size_t len)
{
	if (len == 0)
		return;
	fprintf(stderr, " %s (%ld): ", str, len);
	for (size_t i=0; i<len; ++i) fprintf(stderr, "%x ", data[i]);
	fprintf(stderr, "\n");
}

#else

static void
print_hex(char *str, const uint8_t *data, size_t len)
{
	(void) str;
	(void) data;
	(void) len;
}

#endif

#include <openssl/evp.h>
#include <openssl/ec.h>
#include <openssl/x509.h>
#include <openssl/bio.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#include "core/nng_impl.h"
#include "nng/nng.h"
#include "nng/supplemental/tls/tls.h"
#include <nng/supplemental/tls/engine.h>

#ifdef TLS_EXTERN_PRIVATE_KEY
#if defined(ENABLE_ANDROID_KEYSTORE2)
#include "pki_adapter.h"
#else
#include <nng/supplemental/tls/tee.h>
#endif
#endif


#ifdef TLS_EXTERN_PRIVATE_KEY

#if defined(ENABLE_ANDROID_KEYSTORE2)

// 旧版 BoringSSL（2017，TLS1.3 draft-18）以 TLS1_3_DRAFT_VERSION 表示 TLS1.3，
// 且默认把协议上限锁在 TLS1.2。这种库无法与要求 RFC 8446 的服务端互通，
// 但代码仍能编译通过，这里提前在编译期拦截。
#if defined(TLS1_3_DRAFT_VERSION)
#error "Android Keystore2 mTLS requires a modern BoringSSL with RFC 8446 TLS 1.3; upgrade the vendored BoringSSL."
#endif

// 运行时可覆盖的 Keystore2 配置 (初始化为宏默认值)
static char g_keystore2_alias[256]  = NANOMQ_KEYSTORE2_ALIAS;
static int  g_keystore2_namespace   = NANOMQ_KEYSTORE2_NAMESPACE;
#if KEYSTORE2_USE_DIGEST_NONE
static bool g_keystore2_digest_none = true;
#else
static bool g_keystore2_digest_none = false;
#endif

void
keystore2_engine_set_config(const char *alias, int namespace_id, bool digest_none)
{
	snprintf(g_keystore2_alias, sizeof(g_keystore2_alias), "%s",
	         alias ? alias : NANOMQ_KEYSTORE2_ALIAS);
	g_keystore2_namespace = namespace_id;
	g_keystore2_digest_none = digest_none;
	keystore2_set_digest_none(digest_none);
	log_info("[mTLS] Keystore2 config: alias=%s namespace=%d digest_none=%d",
	         g_keystore2_alias, g_keystore2_namespace, (int)g_keystore2_digest_none);
}

static enum ssl_private_key_result_t
keystore2_private_key_sign(SSL *ssl, uint8_t *out, size_t *out_len,
                           size_t max_out, uint16_t signature_algorithm,
                           const uint8_t *in, size_t in_len)
{
    log_info("TLS-PRIVKEY-SIGN sigalg=0x%04x in_len=%zu max_out=%zu",
        signature_algorithm, in_len, max_out);
    int ret = keystore2_sign(g_keystore2_alias, g_keystore2_namespace,
                             in, (int)in_len, signature_algorithm, out, (int)max_out);
    log_info("TLS-PRIVKEY-SIGN ret=%d", ret);
    if (ret > 0) {
        *out_len = (size_t)ret;
        return ssl_private_key_success;
    }
    return ssl_private_key_failure;
}

// 新版 BoringSSL 的 SSL_PRIVATE_KEY_METHOD 只有 sign/decrypt/complete 三个
// 回调：密钥类型由 SSL_CTX 上安装的证书公钥推断，签名缓冲区由库按签名算法
// 分配（不再需要 type / max_signature_len），因此这里只注册 sign。
static const SSL_PRIVATE_KEY_METHOD keystore2_private_key_method = {
    .sign               = keystore2_private_key_sign,
    .decrypt            = NULL,
    .complete           = NULL,
};

#else  // !ENABLE_ANDROID_KEYSTORE2 — CSMW/Desay PKI path

#ifdef DEBUG_PKI_LOCAL

RSA *
create_rsa_key_from_file(const char *private_key_file)
{
	FILE   *file  = NULL;
	RSA    *key = NULL;

	// Open the private key file
	file = fopen(private_key_file, "r");
	if (!file) {
		fprintf(stderr, "Failed to open private key: %s\n",
		    private_key_file);
		return NULL;
	}

	// Read the EC private key
	key = PEM_read_RSAPrivateKey(file, NULL, NULL, NULL);
	if (!key) {
		fprintf(stderr, "Failed to read RSA private key: %s\n",
		    ERR_error_string(ERR_get_error(), NULL));
		fclose(file);
		return NULL;
	}

	fclose(file);

	// Verify that the key has both private and public components
	if (!RSA_check_key(key)) {
		fprintf(stderr, "Invalid RSA key: %s\n",
		    ERR_error_string(ERR_get_error(), NULL));
		RSA_free(key);
		return NULL;
	}

fprintf(stderr, "---------Loaded Private key from file----\n");
	return key;
}

EC_KEY *
create_ec_key_from_file(const char *private_key_file)
{
	FILE   *file  = NULL;
	EC_KEY *eckey = NULL;

	// Open the private key file
	file = fopen(private_key_file, "r");
	if (!file) {
		fprintf(stderr, "Failed to open private key: %s\n",
		    private_key_file);
		return NULL;
	}

	// Read the EC private key
	eckey = PEM_read_ECPrivateKey(file, NULL, NULL, NULL);
	if (!eckey) {
		fprintf(stderr, "Failed to read EC private key: %s\n",
		    ERR_error_string(ERR_get_error(), NULL));
		fclose(file);
		return NULL;
	}

	fclose(file);

	// Verify that the EC key has both private and public components
	if (!EC_KEY_check_key(eckey)) {
		fprintf(stderr, "Invalid EC key: %s\n",
		    ERR_error_string(ERR_get_error(), NULL));
		EC_KEY_free(eckey);
		return NULL;
	}

fprintf(stderr, "---------Loaded Private key from file----\n");
	return eckey;
}

int
getPrivatekeyToSign(const char *v, const uint8_t *dgst, int dlen,
    uint8_t *sig, int sigmaxlen)
{
	NNI_ARG_UNUSED(v);
	NNI_ARG_UNUSED(sigmaxlen);
	RSA *rsakey = create_rsa_key_from_file("/home/wangha/Documents/NanoMQ_mirror/etc/certs/client-key.pem");
	uint8_t hash[2048];
	int sig_len = sigmaxlen;
	if (SHA256((unsigned char *)dgst, dlen, hash) == NULL) {
        log_error("Error hashing the data.\n");
    }
	if (RSA_sign(NID_sha256, hash, 2048, sig, (unsigned int *)&sig_len, rsakey) != 1) {
		log_error("Error signing the data.\n");
	}
	return sig_len;
	/*
	EC_KEY *eckey = create_ec_key_from_file("/home/wangha/Downloads/geely/ssl_tee_test/certs/client.key");
	// ECDSA_SIG *signature = ECDSA_do_sign_ex(dgst, dlen, kinv, r, eckey);
	ECDSA_SIG *signature = ECDSA_do_sign(dgst, dlen, eckey);
	if (!signature) {
		fprintf(stderr, "ECDSA_do_sign_ex failed: %s\n",
		    ERR_error_string(ERR_get_error(), NULL));
		return 0; // Failure
	}
	// Encode the signature into DER format
	unsigned char *der    = sig;
	int            derlen = i2d_ECDSA_SIG(signature, &der);
	if (derlen <= 0) {
		fprintf(stderr, "i2d_ECDSA_SIG failed: %s\n",
		    ERR_error_string(ERR_get_error(), NULL));
		ECDSA_SIG_free(signature);
		return 0; // Failure
	}

	ECDSA_SIG_free(signature);
	EC_KEY_free(eckey);
	return derlen;
	*/
}

int
getCertificateFromKeystore(const char* alias, uint8_t* out, int outlen_chk)
{
	(void) outlen_chk;
	(void) alias;
	char cert[2048];
	sprintf(cert, "-----BEGIN CERTIFICATE-----\n"
"MIIDEzCCAfugAwIBAgIBATANBgkqhkiG9w0BAQsFADA/MQswCQYDVQQGEwJDTjER"
"MA8GA1UECAwIaGFuZ3pob3UxDDAKBgNVBAoMA0VNUTEPMA0GA1UEAwwGUm9vdENB"
"MB4XDTIwMDUwODA4MDY1N1oXDTMwMDUwNjA4MDY1N1owPzELMAkGA1UEBhMCQ04x"
"ETAPBgNVBAgMCGhhbmd6aG91MQwwCgYDVQQKDANFTVExDzANBgNVBAMMBkNsaWVu"
"dDCCASIwDQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBAMy4hoksKcZBDbY680u6"
"TS25U51nuB1FBcGMlF9B/t057wPOlxF/OcmbxY5MwepS41JDGPgulE1V7fpsXkiW"
"1LUimYV/tsqBfymIe0mlY7oORahKji7zKQ2UBIVFhdlvQxunlIDnw6F9popUgyHt"
"dMhtlgZK8oqRwHxO5dbfoukYd6J/r+etS5q26sgVkf3C6dt0Td7B25H9qW+f7oLV"
"PbcHYCa+i73u9670nrpXsC+Qc7Mygwa2Kq/jwU+ftyLQnOeW07DuzOwsziC/fQZa"
"nbxR+8U9FNftgRcC3uP/JMKYUqsiRAuaDokARZxVTV5hUElfpO6z6/NItSDvvh3i"
"eikCAwEAAaMaMBgwCQYDVR0TBAIwADALBgNVHQ8EBAMCBeAwDQYJKoZIhvcNAQEL"
"BQADggEBABchYxKo0YMma7g1qDswJXsR5s56Czx/I+B41YcpMBMTrRqpUC0nHtLk"
"M7/tZp592u/tT8gzEnQjZLKBAhFeZaR3aaKyknLqwiPqJIgg0pgsBGITrAK3Pv4z"
"5/YvAJJKgTe5UdeTz6U4lvNEux/4juZ4pmqH4qSFJTOzQS7LmgSmNIdd072rwXBd"
"UzcSHzsJgEMb88u/LDLjj1pQ7AtZ4Tta8JZTvcgBFmjB0QUi6fgkHY6oGat/W4kR"
"jSRUBlMUbM/drr2PVzRc2dwbFIl3X+ZE6n5Sl3ZwRAC/s92JU6CPMRW02muVu6xl"
"goraNgPISnrbpR6KjxLZkVembXzjNNc=\n"
"-----END CERTIFICATE-----\n");
	BIO * biocert = BIO_new_mem_buf(cert, strlen(cert));
	X509 * xcert = PEM_read_bio_X509(biocert, NULL, 0, NULL);
	if (!xcert) {
		log_error("Null xcert");
	}
	int len = i2d_X509(xcert, &out);
	BIO_free(biocert);
	X509_free(xcert);
	return len;
}

#else

#include <thirdparty/csmwDesayPki.h>

#endif // DEBUG_PKI_LOCAL

typedef int (*SignFunction)(int type, const unsigned char *dgst, int dlen,
    unsigned char *sig, unsigned int *siglen, const BIGNUM *kinv,
    const BIGNUM *r, EC_KEY *eckey);

typedef int (*SignSetup)(
    EC_KEY *eckey, BN_CTX *ctx_in, BIGNUM **kinvp, BIGNUM **rp);

typedef ECDSA_SIG *(*SignSig)(const unsigned char *dgst, int dgst_len,
    const BIGNUM *in_kinv, const BIGNUM *in_r, EC_KEY *eckey);

int
gSign_open(int type, const unsigned char *dgst, int dlen, unsigned char *sig,
    unsigned int *siglen, const BIGNUM *kinv, const BIGNUM *r, EC_KEY *eckey)
{
	(void) type;
	(void) kinv;
	(void) r;
	(void) eckey;

	if (dlen > INT_MAX) {
		return 0;
	}

#ifdef OPEN_DEBUG
fprintf(stderr, "dgst(%d):", dlen);
for (int i = 0; i < dlen; ++i)
	fprintf(stderr, "%x", dgst[i]);
fprintf(stderr, "\n");
#endif

#ifndef NANOMQ_TLS_VENDOR
#define NANOMQ_TLS_VENDOR "VENDOR"
#endif

	log_info("v:%s,dlen:%d,sigmax:%d", NANOMQ_TLS_VENDOR, dlen, 0);

	int ret = getPrivatekeyToSign(NANOMQ_TLS_VENDOR, dgst, (int) dlen, sig, 0);
	if (ret <= 0) {
		return 0;
	}

#ifdef OPEN_DEBUG
fprintf(stderr, "sigDER(%d):", ret);
for (int i = 0; i < ret; ++i)
	fprintf(stderr, "%x", sig[i]);
fprintf(stderr, "\n");
#endif

	*siglen = ret;

	return 1;
}

static enum ssl_private_key_result_t
gSign_boring(SSL* ssl, uint8_t* out, size_t* out_len, size_t max_out,
	uint16_t signature_algorithm, const uint8_t* in, size_t in_len)
{
    (void)ssl;
    (void)signature_algorithm;

#ifdef OPEN_DEBUG
fprintf(stderr, "in(%ld):", in_len);
for (int i = 0; i < (int)in_len; ++i)
	fprintf(stderr, "%x", in[i]);
fprintf(stderr, "\n");
#endif

#ifndef NANOMQ_TLS_VENDOR
#define NANOMQ_TLS_VENDOR "VENDOR"
#endif

    log_info("v:%s,in_len:%d,max_out:%d", NANOMQ_TLS_VENDOR, in_len, max_out);
    if (in_len > INT_MAX || max_out > INT_MAX) {
        return ssl_private_key_failure;
    }
    int ret = getPrivatekeyToSign(NANOMQ_TLS_VENDOR, in, (int)in_len, out, (int)max_out);
    log_info("getPrivatekeyToSign: %d", ret);
    if (ret <= 0) {
        return ssl_private_key_failure;
    }
    *out_len = ret;

#ifdef OPEN_DEBUG
fprintf(stderr, "out(%d):", ret);
for (int i = 0; i < ret; ++i)
	fprintf(stderr, "%x", out[i]);
fprintf(stderr, "\n");
#endif

    return ssl_private_key_success;
}

static SSL_PRIVATE_KEY_METHOD my_ssl_private_key_method = {
	.sign = gSign_boring,
	.decrypt = NULL,
	.complete = NULL
};

#endif // !ENABLE_ANDROID_KEYSTORE2 — end CSMW path
#endif // TLS_EXTERN_PRIVATE_KEY

static void
open_log_ssl_error(const char *where, int ssl_error)
{
	unsigned long err;
	char          errbuf[256];
	bool          has_error = false;

	while ((err = ERR_get_error()) != 0) {
		ERR_error_string_n(err, errbuf, sizeof(errbuf));
		log_error("%s ssl_error=%d openssl_error=0x%lx %s",
		    where, ssl_error, err, errbuf);
		has_error = true;
	}

	if (!has_error) {
		log_error("%s ssl_error=%d openssl_error=none", where,
		    ssl_error);
	}
}

static bool
open_ssl_error_is_established_close(unsigned long err)
{
	int reason = ERR_GET_REASON(err);

	return reason == SSL_R_WRONG_VERSION_NUMBER ||
#ifdef SSL_R_SHUTDOWN_WHILE_IN_INIT
	    reason == SSL_R_SHUTDOWN_WHILE_IN_INIT ||
#endif
	    reason == SSL_R_SSLV3_ALERT_BAD_CERTIFICATE;
}

struct nng_tls_engine_conn {
	void    *tls; // parent conn
	SSL     *ssl;
	BIO     *rbio; /* SSL reads from, we write to. */
	BIO     *wbio; /* SSL writes to, we read from. */
	// 2 * OPEN_BUF_SZ should be enough to put encrypted data
	char     rbuf[2 * OPEN_BUF_SZ];
	char     wbuf[2 * OPEN_BUF_SZ];
	char    *wnext;
	int      wnsz;
	int      wntcpsz;
	int      running;
	int      ok;
};

struct nng_tls_engine_config {
	SSL_CTX     *ctx;
	nng_tls_mode mode;
	char        *pass;
	char        *server_name;
	char        *alpns;
	int          auth_mode;
	nni_list     psks;
};

static int open_conn_handshake(nng_tls_engine_conn *ec);
static X509 *open_conn_get_peer_cert(nng_tls_engine_conn *ec);

/************************* SSL Connection ***********************/

static void
open_conn_fini(nng_tls_engine_conn *ec)
{
	trace("start");
	nng_free(ec->wnext, 0);
	SSL_free(ec->ssl);
	trace("end");
}

static int
open_net_read(void *ctx, char *buf, int len) {
	trace("start");
	size_t sz = len;
	int    rv;

	rv = nng_tls_engine_recv(ctx, (uint8_t *) buf, &sz);
	if (rv == 0)
		log_debug("NNG-TLS-NET-RD" "Read From TCP %ld/%d rv%d", sz, len, rv);
	trace("end");
	switch (rv) {
	case 0:
		return ((int) sz);
	case NNG_EAGAIN:
		return 0 - (SSL_ERROR_WANT_READ);
		// return (WOLFSSL_CBIO_ERR_WANT_READ);
	case NNG_ECLOSED:
		return 0 - (SSL_ERROR_WANT_CONNECT);
		// return (WOLFSSL_CBIO_ERR_CONN_CLOSE);
	case NNG_ECONNSHUT:
		return 0 - (SSL_ERROR_WANT_CONNECT);
		// return (WOLFSSL_CBIO_ERR_CONN_RST);
	default:
		return 0 - (SSL_ERROR_WANT_CONNECT);
		// return (WOLFSSL_CBIO_ERR_GENERAL);
	}
}

/** Passes encrypted bytes to the transport and maps NNG results to the
 * negated SSL_ERROR_* codes understood by the engine's I/O loop. */
static int
open_net_write(void *ctx, const char *buf, int len) {
	trace("start %d", len);
	size_t sz = len;
	int    rv;

	rv = nng_tls_engine_send(ctx, (const uint8_t *) buf, &sz);
	log_debug("NNG-TLS-NET-WR" "Sent To TCP %ld/%d rv%d", sz, len, rv);
	trace("end");
	switch (rv) {
	case 0:
		return ((int) sz);

	case NNG_EAGAIN:
		return 0 - (SSL_ERROR_WANT_WRITE);
		// return (WOLFSSL_CBIO_ERR_WANT_WRITE);
	case NNG_ECLOSED:
		return 0 - (SSL_ERROR_WANT_CONNECT);
		// return (WOLFSSL_CBIO_ERR_CONN_CLOSE);
	case NNG_ECONNSHUT:
		return 0 - (SSL_ERROR_WANT_CONNECT);
		// return (WOLFSSL_CBIO_ERR_CONN_RST);
	default:
		return 0 - (SSL_ERROR_WANT_CONNECT);
		// return (WOLFSSL_CBIO_ERR_GENERAL);
	}
}

/** Creates a TLS connection and configures the expected server identity. */
static int
open_conn_init(nng_tls_engine_conn *ec, void *tls, nng_tls_engine_config *cfg)
{
	trace("start");
	ec->running = 0;
	ec->ok = 0;
	ec->tls = tls;
	if ((ec->ssl = SSL_new(cfg->ctx)) == NULL) {
		log_error("NNG-TLS-CONN-INIT" "error in new SSL connection");
		return (NNG_ENOMEM); // most likely
	}

	log_info("NNG-TLS-CONN-INIT" "%s",
			cfg->mode == NNG_TLS_MODE_SERVER ? "SSL Server Mode":"SSL Client Mode");

	ec->rbio = BIO_new(BIO_s_mem());
	ec->wbio = BIO_new(BIO_s_mem());
	if (!ec->rbio || !ec->wbio) {
		BIO_free(ec->rbio);
		BIO_free(ec->wbio);
		log_error("NNG-TLS-CONN-INIT" "error in new BIO for connection");
		return (NNG_ENOMEM); // most likely
	}
	SSL_set_bio(ec->ssl, ec->rbio, ec->wbio);

	if (cfg->mode == NNG_TLS_MODE_CLIENT)
		SSL_set_connect_state(ec->ssl);
	else
		SSL_set_accept_state(ec->ssl);

	ec->wnext = NULL;

	if (cfg->mode == NNG_TLS_MODE_CLIENT && cfg->server_name != NULL &&
	    cfg->server_name[0] != '\0') {
		const char        *name = cfg->server_name;
		const char        *ip   = name;
		X509_VERIFY_PARAM *param = SSL_get0_param(ec->ssl);
		const char        *zone  = strchr(name, '%');
		char               addr[64];

		// A dialed scoped IPv6 address carries a zone, which
		// certificates never do, so match the address without it.
		if (zone != NULL && (size_t) (zone - name) < sizeof(addr)) {
			memcpy(addr, name, (size_t) (zone - name));
			addr[zone - name] = '\0';
			ip                = addr;
		}
		// IP literals must match IP SANs and must not be sent as SNI.
		// A leading dot would let OpenSSL match any subdomain.
		if (X509_VERIFY_PARAM_set1_ip_asc(param, ip) != 1) {
			ERR_clear_error();
			if (name[0] == '.' || strchr(name, ':') != NULL ||
			    X509_VERIFY_PARAM_set1_host(param, name, strlen(name)) != 1 ||
			    SSL_set_tlsext_host_name(ec->ssl, name) != 1) {
				return (NNG_EINVAL);
			}
		}
	}
	trace("end");

	return (0);
}

// 将 BoringSSL 错误队列导出到 nanomq 日志。
// 替代 ERR_print_errors_fp(stderr)：stderr 不进日志文件，实车上无法看到具体错误原因。
static void
nng_tls_dump_ssl_errors(const char *tag)
{
	unsigned long err;
	char          buf[256];
	while ((err = ERR_get_error()) != 0) {
		ERR_error_string_n(err, buf, sizeof(buf));
		log_error("TLS-ERR[%s] %s", tag, buf);
	}
}

// 握手失败瞬间的快照：验证结果 + 协商状态 + 对端证书身份
static void
nng_tls_log_hs_failure(nng_tls_engine_conn *ec, const char *tag)
{
	long vr = SSL_get_verify_result(ec->ssl);
	log_error("TLS-HS-FAIL[%s] verify_result=%ld(%s) ssl_version=%d", tag, vr,
	    X509_verify_cert_error_string(vr), SSL_version(ec->ssl));
	const SSL_CIPHER *c = SSL_get_current_cipher(ec->ssl);
	if (c) {
		log_error("TLS-HS-FAIL[%s] cipher=%s", tag, SSL_CIPHER_get_name(c));
	}
	X509 *peer = SSL_get_peer_certificate(ec->ssl);
	if (peer) {
		char subj[256] = {0}, iss[256] = {0};
		X509_NAME_oneline(X509_get_subject_name(peer), subj, sizeof(subj));
		X509_NAME_oneline(X509_get_issuer_name(peer), iss, sizeof(iss));
		log_error("TLS-HS-FAIL[%s] peer subject=[%s] issuer=[%s]", tag, subj,
		    iss);
		X509_free(peer);
	} else {
		log_error("TLS-HS-FAIL[%s] no peer certificate", tag);
	}
}

// 链校验回调：逐层打印每张证书的校验结果，不改变校验结果
static int
nng_tls_verify_cb(int preverify_ok, X509_STORE_CTX *ctx)
{
	X509 *cur   = X509_STORE_CTX_get_current_cert(ctx);
	int   depth = X509_STORE_CTX_get_error_depth(ctx);
	int   err   = X509_STORE_CTX_get_error(ctx);
	char  subj[256] = {0}, iss[256] = {0};
	if (cur) {
		X509_NAME_oneline(X509_get_subject_name(cur), subj, sizeof(subj));
		X509_NAME_oneline(X509_get_issuer_name(cur), iss, sizeof(iss));
	}
	log_warn("TLS-VERIFY depth=%d ok=%d err=%d(%s) subj=[%s] iss=[%s]", depth,
	    preverify_ok, err, X509_verify_cert_error_string(err), subj, iss);
	return preverify_ok;
}

static int open_conn_handshake_flush(nng_tls_engine_conn *ec);

/** Sends close_notify, as the mbedTLS engine does, before the TCP connection
 * is closed. A peer that starts its next receive only after seeing the TCP
 * close then still finds the close_notify record and fails that receive. */
static void
open_conn_close(nng_tls_engine_conn *ec)
{
	trace("start");
	if (ec->wnext) {
		// Retained records carry the tail of a record whose head is
		// already on the wire; close_notify may only follow a record
		// boundary. The transports can also close a reaped pipe a
		// second time, so clear the retained state either way.
		int rv = open_net_write(ec->tls, ec->wnext, ec->wnsz);
		int sz = ec->wnsz;

		nng_free(ec->wnext, 0);
		ec->wnext   = NULL;
		ec->wnsz    = 0;
		ec->wntcpsz = 0;
		if (rv != sz) {
			// The transport did not take the whole record, so a
			// close_notify behind it would arrive garbled.
			trace("end");
			return;
		}
	}
	SSL_shutdown(ec->ssl);
	// Consume only what the transport accepts; a plain BIO_read would
	// discard whatever part of the close_notify TCP has no room for.
	(void) open_conn_handshake_flush(ec);
	trace("end");
}

static int
open_conn_handshake_flush(nng_tls_engine_conn *ec)
{
	char *buf;
	long  pending;
	int   rv;

	while ((pending = BIO_get_mem_data(ec->wbio, &buf)) > 0) {
		size_t sz = pending > OPEN_BUF_SZ ?
		    OPEN_BUF_SZ :
		    (size_t) pending;
		// Consume only bytes accepted by the transport.
		if ((rv = nng_tls_engine_send(
		         ec->tls, (const uint8_t *) buf, &sz)) != 0) {
			return (rv);
		}
		if (sz == 0) {
			return (NNG_EAGAIN);
		}
		if (sz > (size_t) pending ||
		    BIO_read(ec->wbio, ec->rbuf, (int) sz) != (int) sz) {
			open_log_ssl_error(
			    "NNG-TLS-CONN-HANDSHAKE drain output BIO", 0);
			return (NNG_ECRYPTO);
		}
	}
	if (pending < 0) {
		open_log_ssl_error(
		    "NNG-TLS-CONN-HANDSHAKE inspect output BIO", 0);
		return (NNG_ECRYPTO);
	}
	return (0);
}

static int
open_conn_handshake(nng_tls_engine_conn *ec)
{
	int rv;
	int ssl_error;

	if (ec->ok == 1) {
		return (0);
	}
	for (;;) {
		ERR_clear_error();
		rv = SSL_do_handshake(ec->ssl);
		ssl_error = SSL_get_error(ec->ssl, rv);
		if (rv != 1 && ssl_error != SSL_ERROR_WANT_READ &&
		    ssl_error != SSL_ERROR_WANT_WRITE) {
			open_log_ssl_error(
			    "NNG-TLS-CONN-HANDSHAKE SSL_do_handshake", ssl_error);
			nng_tls_log_hs_failure(ec, "SSL_do_handshake");
			return (NNG_ECRYPTO);
		}

		if ((rv = open_conn_handshake_flush(ec)) != 0) {
			return (rv);
		}
		if (ssl_error == SSL_ERROR_NONE) {
			log_warn("NNG-TLS-CONN-HANDSHAKE"
				 "openssl do handshake successfully");
			ec->ok = 1;
			return (0);
		}
		if (ssl_error == SSL_ERROR_WANT_WRITE) {
			return (NNG_EAGAIN);
		}

		size_t sz = OPEN_BUF_SZ;
		if ((rv = nng_tls_engine_recv(
		         ec->tls, (uint8_t *) ec->wbuf, &sz)) != 0) {
			return (rv);
		}
		if (sz == 0) {
			return (NNG_ECLOSED);
		}
		if (BIO_write(ec->rbio, ec->wbuf, (int) sz) != (int) sz) {
			open_log_ssl_error(
			    "NNG-TLS-CONN-HANDSHAKE BIO_write", 0);
			return (NNG_ECRYPTO);
		}
	}
}

/** Receives plaintext after progressing the handshake and draining TCP input. */
static int
open_conn_recv(nng_tls_engine_conn *ec, uint8_t *buf, size_t *szp)
{
	trace("start");
	int rv;
	int ensz = OPEN_BUF_SZ;

	// SSL_read can only advance the handshake into the memory BIOs; the
	// handshake routine is what moves those records over TCP.
	if (!ec->ok && (rv = open_conn_handshake(ec)) != 0) {
		return (rv);
	}

	// Move everything TCP has buffered into the BIO. Bytes left in the TCP
	// buffer keep tls_tcp_recv_start from receiving more, so a record
	// split across that boundary would never complete.
	for (;;) {
		rv = open_net_read(ec->tls, ec->wbuf, OPEN_BUF_SZ);
		if (rv == 0 - SSL_ERROR_WANT_READ ||
		    rv == 0 - SSL_ERROR_WANT_WRITE) {
			break;
		} else if (rv < 0) {
			return (NNG_ECLOSED);
		}

		int written = 0;
		while ((ensz = BIO_write(ec->rbio, ec->wbuf + written, rv - written)) > 0) {
			written += ensz;
			if (written == rv)
				break;
		}
		if (written != rv) {
			// The bytes are already consumed from the TCP buffer;
			// a record stream with a gap cannot recover, and a
			// memory BIO refuses only when out of memory, so a
			// retry cannot restore them either.
			log_error("NNG-TLS-CONN-RECV"
				"openssl BIO write failed rv%d", ensz);
			open_log_ssl_error("NNG-TLS-CONN-RECV BIO_write", 0);
			return (NNG_ECRYPTO);
		}
		log_debug("NNG-TLS-CONN-RECV"
				"recv %d from tcp and written %d to BIO", rv, written);
	}

	ERR_clear_error();
	rv = SSL_read(ec->ssl, buf, (int) *szp);
	if (rv <= 0) {
		int ssl_rv = SSL_get_error(ec->ssl, rv);
		// TODO return codes according openssl documents
		if (ssl_rv == SSL_ERROR_WANT_READ ||
		    ssl_rv == SSL_ERROR_WANT_WRITE) {
			*szp = 0;
		} else if (ssl_rv == SSL_ERROR_ZERO_RETURN) {
			log_debug("NNG-TLS-CONN-RECV"
			    "openssl read closed by TLS close_notify rv%d ssl_rv%d",
			    rv, ssl_rv);
			return (NNG_ECLOSED);
		} else if (ssl_rv == SSL_ERROR_SYSCALL &&
		    ERR_peek_error() == 0) {
			log_debug("NNG-TLS-CONN-RECV"
			    "openssl read closed by peer EOF rv%d ssl_rv%d",
			    rv, ssl_rv);
			return (NNG_ECLOSED);
		} else if (ec->ok && ssl_rv == SSL_ERROR_SSL &&
		    open_ssl_error_is_established_close(ERR_peek_error())) {
			unsigned long err = ERR_peek_error();
			char          errbuf[256];

			ERR_error_string_n(err, errbuf, sizeof(errbuf));
			log_warn("NNG-TLS-CONN-RECV"
			    "openssl read mapped to closed after established TLS rv%d ssl_rv%d openssl_error=0x%lx %s",
			    rv, ssl_rv, err, errbuf);
			ERR_clear_error();
			return (NNG_ECLOSED);
		} else {
			log_error("NNG-TLS-CONN-RECV"
				"openssl read failed rv%d ssl_rv%d", rv,
				ssl_rv);
			open_log_ssl_error("NNG-TLS-CONN-RECV SSL_read", ssl_rv);
			return (NNG_ECRYPTO);
		}
	} else {
		*szp = (size_t) rv;
	}
	print_hex("recv buffer:", (const uint8_t *)buf, *szp);
	if (*szp == 0) {
		trace("end eagain");
		return NNG_EAGAIN;
	}

	trace("end");
	return (0);
}

/** Sends plaintext, retaining encrypted records until TCP can accept them.
 * Retained records belong to the buffer being sent: the call returns
 * NNG_EAGAIN, and the caller presents the same buffer again, which resumes
 * behind the plaintext those records already carry. The TLS stream keeps
 * that send at the head of its queue until the engine completes it;
 * cancelling it fails the connection instead of swapping the buffer. */
static int
open_conn_send(nng_tls_engine_conn *ec, const uint8_t *buf, size_t *szp)
{
	int rv;
	int sz = *szp;
	int batchsz = OPEN_BUF_SZ;
	int written2ssl = 0;
	int written2tcp = 0;
	trace("start");

	if (!ec->ok && (rv = open_conn_handshake(ec)) != 0) {
		return (rv);
	}

	if (ec->wnext) {
		log_debug("NNG-TLS-CONN-SEND"
			"write last remaining payload first %d", ec->wnsz);
		char *wnext = ec->wnext;
		rv = open_net_write(ec->tls, wnext, ec->wnsz);
		if (rv > 0) {
			ec->wnext = NULL;
			if (rv != ec->wnsz) {
				int dm = ec->wnsz - rv;
				ec->wnext = wnext;
				memmove(wnext, wnext + rv, dm);
				ec->wnsz = dm;
				log_debug("NNG-TLS-CONN-SEND"
					"written%d remain%d bytes to put to kernel", rv, dm);
				return NNG_EAGAIN;
			}
			nng_free(wnext, 0);
			// The records carried this many bytes of buf, so
			// continue behind them with the rest of the buffer.
			written2tcp = ec->wntcpsz;
			ec->wntcpsz = 0;
			log_debug("writing done%d written2tcp%d", ec->wnsz, written2tcp);
		} else if (rv == 0 - SSL_ERROR_WANT_READ || rv == 0 - SSL_ERROR_WANT_WRITE) {
			trace("end3");
			return (NNG_EAGAIN);
		} else {
			return (NNG_ECLOSED);
		}
	}

	print_hex("send buffer:", buf, sz);

	while (written2tcp < sz) {
		log_debug("NNG-TLS-CONN-SEND"
			"written2tcp %d sz %d", written2tcp, sz);
		int remain = sz - written2tcp;
		batchsz = OPEN_BUF_SZ > remain ? remain : OPEN_BUF_SZ;

		if ((rv = SSL_write(ec->ssl, buf + written2tcp, batchsz)) <= 0) {
			// TODO return codes according openssl documents
			rv = SSL_get_error(ec->ssl, rv);
			if (rv != SSL_ERROR_WANT_READ && rv != SSL_ERROR_WANT_WRITE) {
				log_error("NNG-TLS-CONN-SEND" "error in ssl write%d", rv);
				return (NNG_ECRYPTO);
			}
			rv = 0;
		}
		// Update the actual length written to ssl
		written2ssl = rv;

		// We would better to read all bufs first then send.
		// Clamp each read to the room left in rbuf; a fixed-size read
		// could run past its end. A later drain picks up any records
		// still in the BIO.
		int ensz;
		int read2buf = 0;
		while (read2buf < (int) sizeof(ec->rbuf) &&
		    (ensz = BIO_read(ec->wbio, ec->rbuf + read2buf,
		         (int) sizeof(ec->rbuf) - read2buf)) > 0) {
			log_debug("NNG-TLS-CONN-SEND" "BIO read ensz%d", ensz);
			read2buf += ensz;
		}
		if (ensz < 0) {
			//trace("ensz%d", ensz);
			if (!BIO_should_retry(ec->wbio)) {
				log_error("NNG-TLS-CONN-SEND"
					"BIO read failed rv%d", ensz);
				return (NNG_ECRYPTO);
			}
		}

		if (read2buf == 0) {
			// SSL_write neither took data nor produced records.
			break;
		}

		rv = open_net_write(ec->tls, ec->rbuf, read2buf);
		if (rv == 0 - SSL_ERROR_WANT_READ || rv == 0 - SSL_ERROR_WANT_WRITE) {
			// The TCP send buffer is full. SSL has consumed the
			// plaintext already, so the records must not be dropped.
			rv = 0;
		} else if (rv < 0) {
			return (NNG_ECLOSED);
		}
		if (rv != read2buf) {
			int dm = read2buf - rv;
			if ((ec->wnext = nng_alloc(dm)) == NULL) {
				return (NNG_ENOMEM);
			}
			memcpy(ec->wnext, ec->rbuf + rv, dm);
			ec->wnsz = dm;
			log_debug("NNG-TLS-CONN-SEND"
				"tcp%d ssl%d written%d remain%dbytes to put to kernel",
				written2tcp, read2buf, rv, dm);
			// SSL consumed the plaintext up to here. A partial count
			// would complete this send and credit the retained records
			// to whatever buffer comes next, so hold the send until
			// they are out and resume behind them.
			ec->wntcpsz = written2tcp + written2ssl;
			return (NNG_EAGAIN);
		}
		written2tcp += written2ssl;
		// A special case before handshake finished
		if (written2tcp == 0) {
			goto end;
		}
	}
end:
	trace("end written2tcp%d", written2tcp);
	if (written2tcp == 0)
		return NNG_EAGAIN;
	*szp = (size_t) written2tcp;
	return (0);
}

/** Reports whether the peer supplied a certificate that passed verification. */
static bool
open_conn_verified(nng_tls_engine_conn *ec)
{
	// SSL_get_verify_result() is X509_V_OK when the peer sent no
	// certificate at all, so that alone does not mean verified.
	X509 *cert = open_conn_get_peer_cert(ec);
	long  rv   = SSL_get_verify_result(ec->ssl);

	log_info("NNG-TLS-CONN-VERIFY" "verified result: %ld", rv);
	if (cert == NULL) {
		return (false);
	}
	X509_free(cert);
	return (X509_V_OK == rv);
}

/** Returns an owned peer-certificate reference, or NULL if none was supplied.
 * The caller must release a returned reference with X509_free(). */
static X509 *
open_conn_get_peer_cert(nng_tls_engine_conn *ec)
{
#if OPENSSL_VERSION_MAJOR < 3
	return (SSL_get_peer_certificate(ec->ssl));
#else
	return (SSL_get1_peer_certificate(ec->ssl));
#endif
}

// Returns the first commonName attribute of the peer certificate subject. As
// in the mbedTLS engine, only string types whose bytes are already
// ASCII/UTF-8 are accepted and values containing NUL are refused, so both
// engines give the same result for the same certificate and the value is
// never truncated.
static char *
open_conn_peer_cn(nng_tls_engine_conn *ec)
{
	X509 *cert = open_conn_get_peer_cert(ec);
	if (cert == NULL) {
		return (NULL);
	}

	X509_NAME *name = X509_get_subject_name(cert);
	int idx = X509_NAME_get_index_by_NID(name, NID_commonName, -1);
	char *rv = NULL;
	if (idx >= 0) {
		ASN1_STRING *val =
		    X509_NAME_ENTRY_get_data(X509_NAME_get_entry(name, idx));
#if defined(OPENSSL_IS_BORINGSSL)
		const unsigned char *data = ASN1_STRING_data(val);
#else
		const unsigned char *data = ASN1_STRING_get0_data(val);
#endif
		int                  len  = ASN1_STRING_length(val);
		int                  type = ASN1_STRING_type(val);
		if (len > 0 &&
		    (type == V_ASN1_UTF8STRING ||
		        type == V_ASN1_PRINTABLESTRING ||
		        type == V_ASN1_IA5STRING) &&
		    memchr(data, '\0', (size_t) len) == NULL &&
		    (rv = malloc((size_t) len + 1)) != NULL) {
			memcpy(rv, data, (size_t) len);
			rv[len] = '\0';
		}
	}
	X509_free(cert);
	return (rv);
}

/** Returns the peer certificate subject in RFC 2253 form, allocated with
 * malloc for the caller, or NULL without a peer certificate. */
static char *
open_conn_peer_subject(nng_tls_engine_conn *ec)
{
	X509 *cert = open_conn_get_peer_cert(ec);
	if (cert == NULL) {
		return (NULL);
	}

	BIO *bio = BIO_new(BIO_s_mem());
	if (bio == NULL) {
		X509_free(cert);
		return (NULL);
	}

	char *rv = NULL;
	if (X509_NAME_print_ex(bio, X509_get_subject_name(cert), 0,
	        XN_FLAG_RFC2253) > 0) {
		char *data;
		long  len = BIO_get_mem_data(bio, &data);
		if (len > 0 && (rv = malloc((size_t) len + 1)) != NULL) {
			memcpy(rv, data, (size_t) len);
			rv[len] = '\0';
		}
	}
	BIO_free(bio);
	X509_free(cert);
	return (rv);
}

/************************* SSL Configuration ***********************/

// open_psk holds an identity and preshared key, as in the mbedTLS engine.
typedef struct {
	char         *identity;
	uint8_t      *key;
	size_t        keylen;
	nni_list_node node;
} open_psk;

/** Releases an unlinked PSK entry and its owned identity and key storage. */
static void
open_psk_free(open_psk *p)
{
	if (p != NULL) {
		NNI_ASSERT(!nni_list_node_active(&p->node));
		if (p->identity != NULL) {
			nni_strfree(p->identity);
		}
		if (p->key != NULL && p->keylen != 0) {
			nni_free(p->key, p->keylen);
		}
		NNI_FREE_STRUCT(p);
	}
}

#if !defined(OPENSSL_NO_PSK) && !defined(TLS_EXTERN_PRIVATE_KEY) && \
    !defined(OPENSSL_IS_BORINGSSL)
#define NNG_OPENSSL_PSK 1
/** Client side: offers the most recently configured identity and key. */
static unsigned int
open_psk_client_cb(SSL *ssl, const char *hint, char *identity,
    unsigned int max_identity_len, unsigned char *key, unsigned int max_key_len)
{
	nng_tls_engine_config *cfg = SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl));
	open_psk              *psk = nni_list_last(&cfg->psks);

	NNI_ARG_UNUSED(hint);
	if (psk == NULL || strlen(psk->identity) >= max_identity_len ||
	    psk->keylen > max_key_len) {
		return (0);
	}
	memcpy(identity, psk->identity, strlen(psk->identity) + 1);
	memcpy(key, psk->key, psk->keylen);
	return ((unsigned int) psk->keylen);
}

/** Server side: selects the key that belongs to the client's identity. */
static unsigned int
open_psk_server_cb(SSL *ssl, const char *identity, unsigned char *key,
    unsigned int max_key_len)
{
	nng_tls_engine_config *cfg = SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl));
	open_psk              *psk;

	if (identity == NULL) {
		return (0);
	}
	NNI_LIST_FOREACH (&cfg->psks, psk) {
		if (strcmp(identity, psk->identity) == 0 &&
		    psk->keylen <= max_key_len) {
			memcpy(key, psk->key, psk->keylen);
			return ((unsigned int) psk->keylen);
		}
	}
	return (0);
}
#endif

static void
open_config_fini(nng_tls_engine_config *cfg)
{
	open_psk *psk;
	while ((psk = nni_list_first(&cfg->psks)) != NULL) {
		nni_list_remove(&cfg->psks, psk);
		open_psk_free(psk);
	}
	SSL_CTX_free(cfg->ctx);
	if (cfg->server_name != NULL) {
		nng_strfree(cfg->server_name);
	}
	if (cfg->pass != NULL) {
		nng_strfree(cfg->pass);
	}
	if (cfg->alpns)
		nng_free(cfg->alpns, 0);
	trace("end");
}

static int
open_config_init(nng_tls_engine_config *cfg, enum nng_tls_mode mode)
{
	int               auth_mode;
	int               nng_auth;
	const SSL_METHOD *method;
	trace("start");
#if defined(ENABLE_ANDROID_KEYSTORE2)
	keystore2_init();
#endif
	cfg->mode = mode;
	NNI_LIST_INIT(&cfg->psks, open_psk, node);
	if (mode == NNG_TLS_MODE_SERVER) {
		// BoringSSL 已移除 SSLv23_server_method，TLS_method 由
		// SSL_set_accept_state()（conn_init 中调用）决定服务端模式。
		method    = TLS_method();
		auth_mode = SSL_VERIFY_NONE;
		nng_auth  = NNG_TLS_AUTH_MODE_NONE;
	} else {
		// 同理，客户端模式由 SSL_set_connect_state() 决定。
		method    = TLS_method();
		auth_mode = SSL_VERIFY_PEER;
		nng_auth  = NNG_TLS_AUTH_MODE_REQUIRED;
	}

	cfg->ctx = SSL_CTX_new(method);
	if (cfg->ctx == NULL) {
		log_error("NNG-TLS-CFG-INIT" "error in new ctx");
		return (NNG_ENOMEM);
	}
	// 显式声明协议范围：TLS1.2 ~ TLS1.3。新版 BoringSSL 默认已启用
	// TLS1.3，这里固定下限以禁止回退到 TLS1.0/1.1，并为仅支持
	// TLS1.2 的对端保留兼容性。
	if (SSL_CTX_set_min_proto_version(cfg->ctx, TLS1_2_VERSION) != 1 ||
	    SSL_CTX_set_max_proto_version(cfg->ctx, TLS1_3_VERSION) != 1) {
		log_error("NNG-TLS-CFG-INIT" "error setting TLS version range");
		SSL_CTX_free(cfg->ctx);
		return (NNG_EINVAL);
	}

#ifdef NNG_OPENSSL_PSK
	SSL_CTX_set_app_data(cfg->ctx, cfg);
#endif
	SSL_CTX_set_verify(cfg->ctx, auth_mode, nng_tls_verify_cb);
	//SSL_CTX_set_mode(cfg->ctx, SSL_MODE_AUTO_RETRY);
	//SSL_CTX_set_options(cfg->ctx, SSL_OP_ALL|SSL_OP_NO_SSLv2|SSL_OP_NO_SSLv3);

#if defined(TLS_EXTERN_PRIVATE_KEY) && defined(ENABLE_ANDROID_KEYSTORE2)
	if (mode == NNG_TLS_MODE_CLIENT) {


		// 从 Keystore2 加载公钥证书 (DER 格式)，先解码为 X509 再注入
		uint8_t cert_buf[4096];
		int cert_len = keystore2_get_cert(g_keystore2_alias,
		    g_keystore2_namespace,
		    cert_buf, sizeof(cert_buf));
		if (cert_len > 0 && cert_len <= (int)sizeof(cert_buf)) {
			log_info("NNG-TLS-CFG-INIT: " "Loaded certificate from Keystore2, length: %d", cert_len);
			const uint8_t *p = cert_buf;
			X509 *xcert = d2i_X509(NULL, &p, (long)cert_len);
			if (xcert != NULL) {
				if (SSL_CTX_use_certificate(cfg->ctx, xcert) != 1) {
					log_error("NNG-TLS-CFG-INIT: " "SSL_CTX_use_certificate failed");
				}
				{
					char subj[256] = {0}, iss[256] = {0};
					X509_NAME_oneline(X509_get_subject_name(xcert), subj,
					    sizeof(subj));
					X509_NAME_oneline(X509_get_issuer_name(xcert), iss,
					    sizeof(iss));
					ASN1_TIME *nb = X509_get_notBefore(xcert);
					ASN1_TIME *na = X509_get_notAfter(xcert);
					log_info("NNG-TLS-CFG-INIT: " "keystore cert subject=[%s] issuer=[%s] notBefore=%.*s notAfter=%.*s",
					    subj, iss, nb ? (int) ASN1_STRING_length(nb) : 0,
					    nb ? (const char *) ASN1_STRING_data(nb) : "",
					    na ? (int) ASN1_STRING_length(na) : 0,
					    na ? (const char *) ASN1_STRING_data(na) : "");
				}
				X509_free(xcert);
				log_info("NNG-TLS-CFG-INIT: " "Keystore2 certificate installed successfully");
			SSL_CTX_set_private_key_method(cfg->ctx,
			    &keystore2_private_key_method);
			} else {
				log_error("NNG-TLS-CFG-INIT: " "d2i_X509 failed to parse Keystore2 cert");
			}
		} else {
			log_error("NNG-TLS-CFG-INIT: " "keystore2_get_cert failed: %d", cert_len);
		}
	}
#endif

	trace("start end %p ctx %p", cfg, cfg->ctx);
	cfg->auth_mode = nng_auth;
	cfg->alpns = NULL;
	return (0);
}

static int
open_config_server(nng_tls_engine_config *cfg, const char *name)
{
	char *dup;
	trace("start");
	if ((dup = nng_strdup(name)) == NULL) {
		return (NNG_ENOMEM);
	}
	if (cfg->server_name) {
		nng_strfree(cfg->server_name);
	}
	cfg->server_name = dup;
	trace("end");
	return (0);
}

static int
open_config_psk(nng_tls_engine_config *cfg, const char *identity,
    const uint8_t *key, size_t key_len)
{
#ifndef NNG_OPENSSL_PSK
	NNI_ARG_UNUSED(cfg);
	NNI_ARG_UNUSED(identity);
	NNI_ARG_UNUSED(key);
	NNI_ARG_UNUSED(key_len);
	return (NNG_ENOTSUP);
#else
	open_psk *srch;
	open_psk *newpsk;
	size_t    max_identity = PSK_MAX_IDENTITY_LEN;

	// A client offers the identity through open_psk_client_cb, which
	// has to fit the terminator into the same PSK_MAX_IDENTITY_LEN bytes.
	if (cfg->mode != NNG_TLS_MODE_SERVER) {
		max_identity--;
	}
	if (key_len > PSK_MAX_PSK_LEN || strlen(identity) > max_identity) {
		return (NNG_ECRYPTO);
	}
	if (((newpsk = NNI_ALLOC_STRUCT(newpsk)) == NULL) ||
	    ((newpsk->identity = nni_strdup(identity)) == NULL) ||
	    ((newpsk->key = nni_alloc(key_len)) == NULL)) {
		open_psk_free(newpsk);
		return (NNG_ENOMEM);
	}
	newpsk->keylen = key_len;
	memcpy(newpsk->key, key, key_len);

	if (cfg->mode == NNG_TLS_MODE_SERVER) {
		SSL_CTX_set_psk_server_callback(cfg->ctx, open_psk_server_cb);
	} else {
		SSL_CTX_set_psk_client_callback(cfg->ctx, open_psk_client_cb);
	}

	NNI_LIST_FOREACH (&cfg->psks, srch) {
		if (strcmp(srch->identity, identity) == 0) {
			nni_list_remove(&cfg->psks, srch);
			open_psk_free(srch);
			break;
		}
	}
	nni_list_append(&cfg->psks, newpsk);
	return (0);
#endif
}

static int
open_config_auth_mode(nng_tls_engine_config *cfg, nng_tls_auth_mode mode)
{
	cfg->auth_mode = mode;
	// XXX: REMOVE ME
	switch (mode) {
	case NNG_TLS_AUTH_MODE_NONE:
		SSL_CTX_set_verify(cfg->ctx, SSL_VERIFY_NONE, nng_tls_verify_cb);
		log_info("NNG-TLS-CFG-AUTH" "AUTH MODE: NONE");
		return (0);
	case NNG_TLS_AUTH_MODE_OPTIONAL:
		SSL_CTX_set_verify(cfg->ctx, SSL_VERIFY_PEER, nng_tls_verify_cb);
		log_info("NNG-TLS-CFG-AUTH" "AUTH MODE: OPTION");
		return (0);
	case NNG_TLS_AUTH_MODE_REQUIRED:
	default:
		SSL_CTX_set_verify(cfg->ctx,
		    SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nng_tls_verify_cb);
		log_info("NNG-TLS-CFG-AUTH" "AUTH MODE: REQUIRE");
		return (0);
	}
	log_error("NNG-TLS-CFG-AUTH" "AUTH MODE: Unknown");
	return (NNG_EINVAL);
}

#if defined(ENABLE_ANDROID_KEYSTORE2)
static int
open_config_try_keystore2_ca_chain(
    nng_tls_engine_config *cfg, bool *loaded)
{
	uint8_t chain_buf[8192] = { 0 };
	int     chain_len;

	*loaded  = false;
	chain_len = keystore2_get_cert_chain(
	    g_keystore2_alias, g_keystore2_namespace,
	    chain_buf, sizeof(chain_buf));

	if (chain_len <= 0) {
		log_warn("[mTLS] certificateChain not available, "
		         "server verification may not work");
		return (0);
	}

	const uint8_t *cp = chain_buf;
	long           remaining = (long) chain_len;
	X509_STORE    *store = X509_STORE_new();
	if (!store) {
		log_error("[mTLS] X509_STORE_new() failed (OOM)");
		return (NNG_ENOMEM);
	}

	int cert_idx = 0;
	int ca_count = 0;
	while (remaining > 0) {
		const uint8_t *before = cp;
		X509          *cert   = d2i_X509(NULL, &cp, remaining);
		if (!cert)
			break;
		remaining -= (cp - before);

		// 判断是否可作为信任锚：
		// - 自签名 → root CA，始终作为信任锚
		// - cert_idx > 0 → 非首个证书（中间 CA），作为信任锚
		int is_self_signed =
		    (X509_check_issued(cert, cert) == X509_V_OK);
		if (is_self_signed || cert_idx > 0) {
			const char *cert_type = is_self_signed ?
			    "self-signed root CA" : "intermediate CA";
			int store_ok = X509_STORE_add_cert(store, cert);
			int chain_ok = SSL_CTX_add1_chain_cert(cfg->ctx, cert);
			if (store_ok) {
				log_info("[mTLS] Trust anchor at cert [%d]: %s",
				    cert_idx, cert_type);
				ca_count++;
			} else {
				unsigned long err = ERR_peek_last_error();
				log_error("[mTLS] X509_STORE_add_cert failed at cert [%d] (%s): %s",
				    cert_idx, cert_type,
				    ERR_reason_error_string(err));
			}
			if (!chain_ok) {
				log_warn("[mTLS] SSL_CTX_add1_chain_cert failed at cert [%d]",
				    cert_idx);
			}
		}
		X509_free(cert);
		cert_idx++;
	}

	if (ca_count > 0) {
		SSL_CTX_set_cert_store(cfg->ctx, store);
		log_info("[mTLS] Built trust store from Keystore2: %d trust anchors",
		    ca_count);
		*loaded = true;
		return (0);
	}

	X509_STORE_free(store);
	log_warn("[mTLS] certificateChain has %d cert(s) but 0 trust anchors",
	    cert_idx);
	log_warn("[mTLS] Server verification needs external CA (set cacertfile in config)");
	return (0);
}
#endif

static int
open_config_ca_chain(
    nng_tls_engine_config *cfg, const char *certs, const char *crl)
{
	size_t len;
	trace("start");

#ifndef NANOMQ_TLS_VENDOR
#define NANOMQ_TLS_VENDOR "VENDOR"
#endif

#if defined(TLS_EXTERN_PRIVATE_KEY) && !defined(ENABLE_ANDROID_KEYSTORE2)
	// overwrite certs
	log_info("teeGetCA start");
	len = teeGetCA((char **)&certs);
#else
	if (certs == NULL) {
#if defined(ENABLE_ANDROID_KEYSTORE2)
		// 降级：外部未配置 CA 证书时，从 Keystore2 certificateChain 构建信任锚
		if (cfg->mode == NNG_TLS_MODE_CLIENT) {
			bool loaded = false;
			int  rv     = open_config_try_keystore2_ca_chain(cfg, &loaded);
			if (rv != 0) {
				return (rv);
			}
			if (loaded) {
				return (0);
			}
		}
#endif
		// 无 CA 证书且降级未成功
		// 若 auth_mode 要求验证对端证书则报错，否则允许不验证服务端的连接
		if (cfg->auth_mode != NNG_TLS_AUTH_MODE_NONE) {
			log_error("open_config_ca_chain" "No CA certs but peer verification required!");
			return (NNG_ECRYPTO);
		}
		log_info("open_config_ca_chain" "NULL certs detected, auth_mode=NONE, continuing");
		return (0);
	}
	len = strlen(certs);
#endif //TLS_EXTERN_PRIVATE_KEY
	log_debug("cacertlen:%zu", len);

	BIO *bio = BIO_new_mem_buf(certs, len);
	if (!bio) {
		log_error("NNG-TLS-CFG-CACHAIN" "Failed to create BIO");
		return (NNG_ENOMEM);
	}

	X509 *cert = NULL;
	X509_STORE *store = SSL_CTX_get_cert_store(cfg->ctx);
	int nca = 0;
	int rv = 0;
	ERR_clear_error();

	while ((cert = PEM_read_bio_X509(bio, NULL, 0, NULL)) != NULL) {
		nca++;
		if (X509_STORE_add_cert(store, cert) == 0) {
			log_error("NNG-TLS-CFG-CACHAIN" "Failed to add certificate to store");
			X509_free(cert);
			rv = NNG_ECRYPTO;
			break;
		}
		X509_free(cert);
	}
	if (cert == NULL) {
		unsigned long err = ERR_peek_last_error();
		if (ERR_GET_LIB(err) == ERR_LIB_PEM &&
			ERR_GET_REASON(err) == PEM_R_NO_START_LINE) {
			ERR_clear_error(); /* normal EOF */
		} else {
			rv = NNG_ECRYPTO;
		}
	}
	log_info("cacert parsed %d certificates", nca);

	BIO_free(bio);

#if defined(TLS_EXTERN_PRIVATE_KEY) && !defined(ENABLE_ANDROID_KEYSTORE2)
	if (certs)
		nng_free((void *)certs, len);
#endif //TLS_EXTERN_PRIVATE_KEY

	if (nca == 0 || rv != 0) {
		return (NNG_ECRYPTO);
	}
	if (crl == NULL) {
		trace("end without crl");
		return (0);
	}

#ifdef NNG_OPENSSL_HAVE_CRL
	log_warn("CRL is NOT supported yet");
	/* TODO
	len = strlen(crl);
	rv  = wolfSSL_CTX_LoadCRLBuffer(
	    cfg->ctx, (void *) crl, len, SSL_FILETYPE_PEM);
	if (rv != SSL_SUCCESS) {
	        return (NNG_ECRYPTO);
	}
	*/
#else
#endif
	trace("end");

	return (0);
}

static int
open_get_password(char *passwd, int size, int rw, void *ctx)
{
	nng_tls_engine_config *cfg = ctx;
	size_t                 len;

	(void) rw;

	if ((cfg == NULL) || (cfg->pass == NULL) || (size <= 0)) {
		return (0);
	}
	len = strlen(cfg->pass);
	if (len >= (size_t) size) {
		len = (size_t) size - 1;
	}
	memcpy(passwd, cfg->pass, len);
	passwd[len] = '\0';
	return ((int) len);
}

static int
open_config_own_cert(nng_tls_engine_config *cfg, const char *cert,
    const char *key, const char *pass)
{
	int len;
	int rv = 0;
	BIO *biokey = NULL;
	BIO *biocert = NULL;
	X509 *xcert = NULL;
	EVP_PKEY *pkey = NULL;

#if defined(ENABLE_ANDROID_KEYSTORE2)
	// Keystore2 模式：证书已在 open_config_init 中通过 keystore2_get_cert 加载
	// 私钥签名由 SSL_PRIVATE_KEY_METHOD 劫持到 TEE，此处不需要 PEM 证书/密钥
	(void) cert;
	(void) key;
	(void) pass;
	return (0);
#endif

	char *dup = NULL;
	if (pass != NULL) {
		if ((dup = nng_strdup(pass)) == NULL) {
			return (NNG_ENOMEM);
		}
	}
	if (cfg->pass != NULL) {
		nng_strfree(cfg->pass);
	}
	cfg->pass = dup;
	SSL_CTX_set_default_passwd_cb_userdata(cfg->ctx, cfg);
	SSL_CTX_set_default_passwd_cb(cfg->ctx, open_get_password);

#if defined(TLS_EXTERN_PRIVATE_KEY) && !defined(ENABLE_ANDROID_KEYSTORE2)
	//int getCertificateFromKeystore(const char* alias, uint8_t* out, int outlen_chk);
	// overwrite cert
	NNI_ARG_UNUSED(cert);
	log_info("Try to read Certs from keystore(%s)", NANOMQ_TLS_VENDOR);
	char *cert1 = malloc(sizeof(char) * 4096);
	memset(cert1, 0, 4096);
	len = getCertificateFromKeystore(NANOMQ_TLS_VENDOR, (uint8_t *)cert1, 4096);
	if (len <= 0) {
		log_warn("open_config_ca_chain" "Failed to read Certs from keystore");
	}
#else
	if (cert == NULL || key == NULL) {
		return (NNG_EINVAL);
	}
	const char *cert1 = cert;
	len = strlen(cert1);
#endif // TLS_EXTERN_PRIVATE_KEY
	log_warn("certlen:%d", len);
	biocert = BIO_new_mem_buf(cert1, len);
	if (!biocert) {
		log_error("NNG-TLS-CFG-OWNCHAIN" "Failed to create BIO");
		rv = NNG_ENOMEM;
		goto error;
	}

#if defined(TLS_EXTERN_PRIVATE_KEY) && !defined(ENABLE_ANDROID_KEYSTORE2)
	if (len > 5 && 0 == strncmp(cert1, "-----", 5)) {
		xcert = PEM_read_bio_X509(biocert, NULL, NULL, NULL);
		if (!xcert) {
			log_error("NNG-TLS-CFG-OWNCHAIN" "Fail to convert pem certificate to x509");
			rv = NNG_EINVAL;
			goto error;
		}
	} else {
		xcert = d2i_X509_bio(biocert, NULL);
		if (!xcert) {
			log_error("NNG-TLS-CFG-OWNCHAIN" "Fail to convert der certificate to x509");
			rv = NNG_EINVAL;
			goto error;
		}
	}
	rv = SSL_CTX_clear_mode(cfg->ctx, SSL_MODE_NO_AUTO_CHAIN);
#else
	xcert = PEM_read_bio_X509(biocert, NULL, 0, NULL);
	if (xcert == NULL) {
		rv = NNG_ECRYPTO;
		goto error;
	}
#endif // TLS_EXTERN_PRIVATE_KEY

	log_info("ctx %p cert %p rv%d", cfg->ctx, xcert, rv);
	if ((rv = SSL_CTX_use_certificate(cfg->ctx, xcert)) <= 0) {
		log_error("NNG-TLS-CFG-OWNCHAIN" "Failed to set certificate to SSL_CTX %d", rv);
		nng_tls_dump_ssl_errors("ownchain");
		rv = NNG_ECRYPTO;
		goto error;
	}
	rv = 0;

#if defined(TLS_EXTERN_PRIVATE_KEY) && !defined(ENABLE_ANDROID_KEYSTORE2)
	char *cacerts;
	log_info("teeGetCA start");
	len = teeGetCA((char **)&cacerts);
	log_warn("cacert(%d)", len);

	BIO *cabio = BIO_new_mem_buf(cacerts, len);
	if (!cabio) {
		log_error("NNG-TLS-CFG-CACHAIN" "Failed to create BIO");
		return (NNG_ENOMEM);
	}

	X509 *cacert = NULL;
	while ((cacert = PEM_read_bio_X509(cabio, NULL, 0, NULL)) != NULL) {
		log_info("Add a CACert to Certs");
		if (SSL_CTX_add1_chain_cert(cfg->ctx, cacert) == 0) {
			log_error("NNG-TLS-CFG-CACHAIN" "Failed to add certificate to store");
			X509_free(cacert);
			BIO_free(cabio);
			return (NNG_ECRYPTO);
		}
		X509_free(cacert);
	}
	if (cacert == NULL) {
		unsigned long err = ERR_peek_last_error();
		if (ERR_GET_LIB(err) == ERR_LIB_PEM &&
			ERR_GET_REASON(err) == PEM_R_NO_START_LINE) {
			ERR_clear_error(); /* normal EOF */
		}
	}
	if (cacerts)
		free(cacerts);
	BIO_free(cabio);
#endif

#ifdef TLS_EXTERN_PRIVATE_KEY
#if !defined(ENABLE_ANDROID_KEYSTORE2)
	NNI_ARG_UNUSED(key);
	log_debug("NNG-TLS-CFG-CACHAIN" "Ready to set private key");
	SSL_CTX_set_private_key_method(cfg->ctx, &my_ssl_private_key_method);
#endif
#else
	// certfile may contain intermediate CA certs after the leaf; load
	// them as the server's own chain (independent of cacertfile/CA store,
	// which is only for verifying peer certs) so the full chain is
	// always presented to clients, matching what SSL_CTX_use_certificate
	// alone does not do.
	if (biocert != NULL) {
		X509 *extra;
		while ((extra = PEM_read_bio_X509(biocert, NULL, 0, NULL)) !=
		    NULL) {
			if (SSL_CTX_add_extra_chain_cert(cfg->ctx, extra) ==
			    0) {
				log_error("NNG-TLS-CFG-OWNCHAIN"
				    "Failed to add chain certificate to SSL_CTX");
				X509_free(extra);
				rv = NNG_ECRYPTO;
				goto error;
			}
			// ownership transferred to cfg->ctx on success
		}
		// PEM_R_NO_START_LINE means we simply ran out of certs;
		// anything else means a malformed trailing certificate.
		if (ERR_GET_REASON(ERR_peek_last_error()) !=
		    PEM_R_NO_START_LINE) {
			open_log_ssl_error(
			    "NNG-TLS-CFG-OWNCHAIN PEM_read_bio_X509", 0);
			rv = NNG_ECRYPTO;
			goto error;
		}
		ERR_clear_error();
	}

	len = strlen(key);
	biokey = BIO_new_mem_buf(key, len);
	if (!biokey) {
		rv = NNG_ENOMEM;
		goto error;
	}
	pkey = PEM_read_bio_PrivateKey(biokey, NULL, open_get_password, cfg);
	if (!pkey) {
		rv = NNG_ECRYPTO;
		goto error;
	}
	if (SSL_CTX_use_PrivateKey(cfg->ctx, pkey) <= 0) {
		log_error("NNG-TLS-CFG-OWNCHAIN" "Failed to set key to SSL_CTX");
		rv = NNG_ECRYPTO;
		goto error;
	}

	if (SSL_CTX_check_private_key(cfg->ctx) != 1) {
		log_error("NNG-TLS-CFG-OWNCHAIN" "Failed to check key in SSL_CTX");
		rv = NNG_ECRYPTO;
		goto error;
	}
#endif // TLS_EXTERN_PRIVATE_KEY

error:
#if defined(TLS_EXTERN_PRIVATE_KEY) && !defined(ENABLE_ANDROID_KEYSTORE2)
	nng_free(cert1, len);
#endif // TLS_EXTERN_PRIVATE_KEY
	if (xcert)
		X509_free(xcert);
	if (biocert)
		BIO_free(biocert);
	if (pkey)
		EVP_PKEY_free(pkey);
	if (biokey)
		BIO_free(biokey);

	log_debug("NNG-TLS-CFG-CACHAIN" "done setting");
	trace("end");
	return rv;
}

static int
open_config_version(nng_tls_engine_config *cfg, nng_tls_version min_ver,
    nng_tls_version max_ver)
{
	if ((min_ver < NNG_TLS_1_2) || (min_ver > max_ver) ||
	    (max_ver > NNG_TLS_1_3)) {
		return (NNG_ENOTSUP);
	}
	if (!SSL_CTX_set_min_proto_version(cfg->ctx, min_ver) ||
	    !SSL_CTX_set_max_proto_version(cfg->ctx, max_ver)) {
		return (NNG_ECRYPTO);
	}
	return (0);
}

static int alpn_select_cb(SSL *ssl, const unsigned char **out,
		unsigned char *outlen, const unsigned char *in,
		unsigned int inlen, void *arg)
{
	NNI_ARG_UNUSED(ssl);
	nng_tls_engine_config *cfg = arg;
	int rv = SSL_select_next_proto((unsigned char **)out, outlen,
			(const unsigned char *)cfg->alpns, strlen(cfg->alpns), in, inlen);
	if (rv != OPENSSL_NPN_NEGOTIATED) {
		// No overlap between client and server protocols.
		// Return FATAL_ALERT to terminate the connection.
		return SSL_TLSEXT_ERR_ALERT_FATAL;
	}
	return SSL_TLSEXT_ERR_OK;
}

static int
open_config_option(nng_tls_engine_config *cfg, const char *name, void *v, size_t sz)
{
	if (!name)
		return NNG_EINVAL;
	if (0 == strcmp(name, NNG_OPT_TLS_ALPN)) {
		if (!v)
			return NNG_EINVAL;
		char **alpn_list = v;
		size_t alpn_len = 0;
		char * alpn_str = NULL;
		size_t alpn_idx = 0;
		for (char *proto = alpn_list[0]; proto != NULL; proto = *(++ alpn_list))
			alpn_len += (1+strlen(proto));
		if (alpn_len == 0)
			return NNG_EINVAL;
		if ((alpn_str = nng_alloc(sizeof(char) * (alpn_len + 1))) == NULL)
			return NNG_ENOMEM;
		alpn_list = v;
		for (char *proto = alpn_list[0]; proto != NULL; proto = *(++ alpn_list)){
			if (strlen(proto) > 255 || strlen(proto) == 0) {
				log_warn("proto length over 255 or eq 0 is NOT supported (%s). Skip", proto);
				continue;
			}
			alpn_str[alpn_idx++] = (unsigned char)strlen(proto);
			memcpy(alpn_str + alpn_idx, proto, strlen(proto));
			alpn_idx += strlen(proto);
		}
		alpn_str[alpn_idx] = '\0';
		if (cfg->alpns)
			nng_free(cfg->alpns, 0);
		cfg->alpns = alpn_str;
		if (cfg->mode == NNG_TLS_MODE_SERVER) {
			SSL_CTX_set_alpn_select_cb(cfg->ctx, alpn_select_cb, cfg);
		} else {
			if (SSL_CTX_set_alpn_protos(cfg->ctx,
						(const unsigned char *)cfg->alpns, alpn_idx) != 0) {
				nng_tls_dump_ssl_errors("alpn");
				return NNG_ECRYPTO;
			}
		}
		return 0;
	}

	NNI_ARG_UNUSED(sz);
	return (NNG_ENOTSUP);
}

static nng_tls_engine_config_ops open_config_ops = {
	.init     = open_config_init,
	.fini     = open_config_fini,
	.size     = sizeof(nng_tls_engine_config),
	.auth     = open_config_auth_mode,
	.ca_chain = open_config_ca_chain,
	.own_cert = open_config_own_cert,
	.server   = open_config_server,
	.psk      = open_config_psk,
	.version  = open_config_version,
	.option   = open_config_option,
};

static nng_tls_engine_conn_ops open_conn_ops = {
	.size         = sizeof(nng_tls_engine_conn),
	.init         = open_conn_init,
	.fini         = open_conn_fini,
	.close        = open_conn_close,
	.recv         = open_conn_recv,
	.send         = open_conn_send,
	.handshake    = open_conn_handshake,
	.verified     = open_conn_verified,
	.peer_cn      = open_conn_peer_cn,
	.peer_subject = open_conn_peer_subject,
};

static nng_tls_engine open_engine = {
	.version     = NNG_TLS_ENGINE_VERSION,
	.config_ops  = &open_config_ops,
	.conn_ops    = &open_conn_ops,
	.name        = "open",
	.description = "OpenSSL 1.1.1",
	.fips_mode   = false, // commercial users only
};

int
nng_tls_engine_init_open(void)
{
	int rv;
	SSL_library_init();
	SSL_load_error_strings();
	rv = OpenSSL_add_ssl_algorithms();

#if OPENSSL_VERSION_MAJOR < 3
	ERR_load_BIO_strings(); // deprecated since OpenSSL 3.0
#endif
	ERR_load_crypto_strings();

	switch (rv) {
	case 1:
		break;
	default:
		// Best guess...
		EVP_cleanup();
		return (NNG_EINTERNAL);
	}
	return (nng_tls_engine_register(&open_engine));
}

void
nng_tls_engine_fini_open(void)
{
	trace("start");
	EVP_cleanup();
	trace("end");
}
