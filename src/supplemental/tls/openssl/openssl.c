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

#include "nng/supplemental/tls/tls.h"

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
#include <openssl/x509.h>
#include <openssl/bio.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#include "core/nng_impl.h"
#include "nng/nng.h"
#include "nng/supplemental/tls/tls.h"
#include <nng/supplemental/tls/engine.h>

#ifdef TLS_EXTERN_PRIVATE_KEY
#include <nng/supplemental/tls/tee.h>
#endif

#ifdef TLS_EXTERN_JT_SSLCTX
#include "jiterrno.h"
#include "jitinterface.h"
#include "jitsealapi.h"
#include "ca_api.h"
#endif

#ifdef TLS_EXTERN_PRIVATE_KEY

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
	// The TLS stream serializes engine calls under its connection lock.
	uint8_t  scratch[16384];
	size_t   pending; // plaintext already encrypted for the head send
	bool     ok;
};

struct nng_tls_engine_config {
	SSL_CTX     *ctx;
	nng_tls_mode mode;
	char        *server_name;
	char        *alpns;
	int          auth_mode;
	nni_list     psks;
};

static int open_conn_handshake(nng_tls_engine_conn *ec);

/************************* SSL Connection ***********************/

static void
open_conn_fini(nng_tls_engine_conn *ec)
{
	trace("start");
	SSL_free(ec->ssl);
	trace("end");
}

static int
open_conn_init(nng_tls_engine_conn *ec, void *tls, nng_tls_engine_config *cfg)
{
	trace("start");
	ec->pending = 0;
	ec->ok = false;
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

	if (cfg->mode == NNG_TLS_MODE_CLIENT && cfg->server_name != NULL &&
	    cfg->server_name[0] != '\0') {
		const char        *name = cfg->server_name;
		const char        *ip   = name;
		X509_VERIFY_PARAM *param = SSL_get0_param(ec->ssl);
		const char        *zone  = strchr(name, '%');
		char               addr[64];

		// A dialed scoped IPv6 address carries a zone, which
		// certificates never do, so match the address without it.
		if (zone != NULL && strchr(name, ':') != NULL &&
		    (size_t) (zone - name) < sizeof(addr)) {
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

// Leave unaccepted ciphertext in the BIO. The transport may accept a
// partial record, or no bytes at all, when its send buffer is full.
static int
open_flush_wbio(nng_tls_engine_conn *ec)
{
	char *data;
	long  available;

	while ((available = BIO_get_mem_data(ec->wbio, &data)) > 0) {
		size_t len = (size_t) available;
		int    rv;
		if (len > sizeof(ec->scratch)) {
			len = sizeof(ec->scratch);
		}
		if ((rv = nng_tls_engine_send(
		         ec->tls, (const uint8_t *) data, &len)) != 0) {
			return (rv);
		}
		if (len == 0) {
			return (NNG_EAGAIN);
		}
		if (BIO_read(ec->wbio, ec->scratch, (int) len) != (int) len) {
			return (NNG_ECRYPTO);
		}
	}
	return (available < 0 ? NNG_ECRYPTO : 0);
}

static void
open_conn_close(nng_tls_engine_conn *ec)
{
	// Never append an alert behind a partially flushed TLS record.
	if (!ec->ok || (SSL_get_shutdown(ec->ssl) & SSL_SENT_SHUTDOWN) ||
	    open_flush_wbio(ec) != 0) {
		return;
	}
	// SSL_shutdown writes close_notify to the memory BIO. Forward it
	// before TCP closes, without waiting for the peer's reply.
	ERR_clear_error();
	(void) SSL_shutdown(ec->ssl);
	(void) open_flush_wbio(ec);
}

static int
open_feed_rbio(nng_tls_engine_conn *ec)
{
	size_t len = sizeof(ec->scratch);
	int    rv;

	if ((rv = nng_tls_engine_recv(ec->tls, ec->scratch, &len)) != 0) {
		return (rv);
	}
	if (len == 0) {
		return (NNG_ECLOSED);
	}
	if (BIO_write(ec->rbio, ec->scratch, (int) len) != (int) len) {
		open_log_ssl_error("OpenSSL BIO_write", 0);
		return (NNG_ECRYPTO);
	}
	return (0);
}

static int
open_conn_handshake(nng_tls_engine_conn *ec)
{
	int rv;

	while (!ec->ok) {
		ERR_clear_error();
		rv = SSL_do_handshake(ec->ssl);
		int err = SSL_get_error(ec->ssl, rv);
		if (err != SSL_ERROR_NONE && err != SSL_ERROR_WANT_READ &&
		    err != SSL_ERROR_WANT_WRITE) {
			open_log_ssl_error("SSL_do_handshake", err);
			return (NNG_ECRYPTO);
		}
		// The last handshake flight must reach TCP before application
		// data can be accepted, even if OpenSSL already reports success.
		if ((rv = open_flush_wbio(ec)) != 0) {
			return (rv);
		}
		if (err == SSL_ERROR_NONE) {
			ec->ok = true;
			return (0);
		}
		if (err == SSL_ERROR_WANT_WRITE) {
			return (NNG_EAGAIN);
		}
		if ((rv = open_feed_rbio(ec)) != 0) {
			return (rv);
		}
	}
	return (0);
}

static int
open_conn_recv(nng_tls_engine_conn *ec, uint8_t *buf, size_t *szp)
{
	int rv;

	if (!ec->ok && (rv = open_conn_handshake(ec)) != 0) {
		return (rv);
	}
	for (;;) {
		ERR_clear_error();
		rv = SSL_read(ec->ssl, buf, *szp > INT_MAX ? INT_MAX : (int) *szp);
		if (rv > 0) {
			*szp = (size_t) rv;
			print_hex("recv buffer:", buf, *szp);
			return (0);
		}
		int ssl_rv = SSL_get_error(ec->ssl, rv);
		if (ssl_rv == SSL_ERROR_WANT_READ) {
			// A TLS record can span TCP reads. Only the transport
			// knows whether more bytes are already buffered.
			if ((rv = open_feed_rbio(ec)) != 0) {
				return (rv);
			}
			continue;
		} else if (ssl_rv == SSL_ERROR_WANT_WRITE) {
			if ((rv = open_flush_wbio(ec)) != 0) {
				return (rv);
			}
			continue;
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
	}
}

static int
open_conn_send(nng_tls_engine_conn *ec, const uint8_t *buf, size_t *szp)
{
	int rv;

	if (!ec->ok && (rv = open_conn_handshake(ec)) != 0) {
		return (rv);
	}

	// On EAGAIN tls_do_send keeps the same AIO at the head of the
	// queue. Resume its encrypted record before accepting more bytes.
	if (ec->pending == 0) {
		int len = *szp > OPEN_BUF_SZ ? OPEN_BUF_SZ : (int) *szp;
		print_hex("send buffer:", buf, len);
		ERR_clear_error();
		rv = SSL_write(ec->ssl, buf, len);
		if (rv <= 0) {
			int err = SSL_get_error(ec->ssl, rv);
			if (err != SSL_ERROR_WANT_READ &&
			    err != SSL_ERROR_WANT_WRITE) {
				open_log_ssl_error("SSL_write", err);
				return (NNG_ECRYPTO);
			}
			if ((rv = open_flush_wbio(ec)) != 0) {
				return (rv);
			}
			return (NNG_EAGAIN);
		}
		ec->pending = (size_t) rv;
	}
	if ((rv = open_flush_wbio(ec)) != 0) {
		return (rv);
	}
	*szp = ec->pending;
	ec->pending = 0;
	return (0);
}

static bool
open_conn_verified(nng_tls_engine_conn *ec)
{
	// SSL_get_verify_result() also returns X509_V_OK when an optional
	// client certificate was never presented.
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
	X509 *cert = SSL_get1_peer_certificate(ec->ssl);
#else
	X509 *cert = SSL_get_peer_certificate(ec->ssl);
#endif
	if (cert == NULL) {
		return (false);
	}
	X509_free(cert);
	return (SSL_get_verify_result(ec->ssl) == X509_V_OK);
}

/** Returns an owned peer-certificate reference, or NULL if none was supplied.
 * The caller must release a returned reference with X509_free(). */
static X509 *
open_conn_get_peer_cert(nng_tls_engine_conn *ec)
{
#if OPENSSL_VERSION_NUMBER < 0x30000000L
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
#if OPENSSL_VERSION_NUMBER < 0x10100000L || defined(TLS_EXTERN_PRIVATE_KEY)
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
			OPENSSL_cleanse(p->key, p->keylen);
			nni_free(p->key, p->keylen);
		}
		NNI_FREE_STRUCT(p);
	}
}

#ifdef NNG_SUPP_TLS_PSK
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
	trace("start cfg %p ctx %p", cfg, cfg->ctx);
	open_psk *psk;
	while ((psk = nni_list_first(&cfg->psks)) != NULL) {
		nni_list_remove(&cfg->psks, psk);
		open_psk_free(psk);
	}
#ifdef TLS_EXTERN_JT_SSLCTX
	if (cfg->ctx != NULL) {
		log_info("free jt sslctx");
		jitiot_sslctx_free(cfg->ctx);
	}
#else
	SSL_CTX_free(cfg->ctx);
#endif
	if (cfg->server_name != NULL) {
		nng_strfree(cfg->server_name);
	}
	if (cfg->alpns)
		nng_free(cfg->alpns, 0);
	trace("end");
}

#ifdef TLS_EXTERN_JT_SSLCTX
static int
open_jit_seal_connect(void)
{
	static bool connected = false;
	jit_seal_default_opt seal_opt = {
		.conn_func       = NULL,
		.disc_func       = NULL,
		.genkey_func     = ca_api_gen_asymm_keypair,
		.getpubkey_func  = ca_api_get_pubkey,
		.sign_func       = ca_api_sign,
		.dec_func        = ca_api_decrypt,
		.write_cert_func = ca_api_write_cert,
		.read_cert_func  = ca_api_read_cert,
		.delete_cert_func = ca_api_delete_cert,
		.write_data_func = ca_api_write_data,
		.read_data_func  = ca_api_read_data,
	};

	if (connected)
		return (0);
	log_info("NNG-TLS-CFG-INIT" "SEAL ready to connect");
	if (jit_seal_assign_default(&seal_opt) != SER_OK ||
	    jitiot_seal_connect() != IOT_OK) {
		log_error("NNG-TLS-CFG-INIT" "SEAL connect failed");
		return (NNG_ECRYPTO);
	}
	connected = true;
	return (0);
}
#endif

static int
open_config_init(nng_tls_engine_config *cfg, enum nng_tls_mode mode)
{
	int               auth_mode;
	int               nng_auth;
	const SSL_METHOD *method;
	trace("start");

	cfg->mode = mode;
	NNI_LIST_INIT(&cfg->psks, open_psk, node);
	if (mode == NNG_TLS_MODE_SERVER) {
		method    = SSLv23_server_method();
		auth_mode = SSL_VERIFY_NONE;
		nng_auth  = NNG_TLS_AUTH_MODE_NONE;
	} else {
		method    = SSLv23_client_method();
		auth_mode = SSL_VERIFY_PEER;
		nng_auth  = NNG_TLS_AUTH_MODE_REQUIRED;
	}

#ifdef TLS_EXTERN_JT_SSLCTX
	NNI_ARG_UNUSED(method);
	if (open_jit_seal_connect() != 0)
		return (NNG_ECRYPTO);
	log_info("NNG-TLS-CFG-INIT" "SEAL connect done and get sslctx");
	if (jitiot_get_sslctx((void **) &cfg->ctx, NULL) != IOT_OK) {
		log_error("NNG-TLS-CFG-INIT" "error in get sslctx by jit");
		return (NNG_ECRYPTO);
	}
	log_info("NNG-TLS-CFG-INIT" "SEAL get sslctx done");
#else
	cfg->ctx = SSL_CTX_new(method);
	if (cfg->ctx == NULL) {
		log_error("NNG-TLS-CFG-INIT" "error in new ctx");
		return (NNG_ENOMEM);
	}
#ifdef NNG_SUPP_TLS_PSK
	if (SSL_CTX_set_app_data(cfg->ctx, cfg) != 1) {
		SSL_CTX_free(cfg->ctx);
		cfg->ctx = NULL;
		return (NNG_ENOMEM);
	}
#endif
#endif
	// Set max/min version TODO

	SSL_CTX_set_verify(cfg->ctx, auth_mode, NULL);
	//SSL_CTX_set_mode(cfg->ctx, SSL_MODE_AUTO_RETRY);
	//SSL_CTX_set_options(cfg->ctx, SSL_OP_ALL|SSL_OP_NO_SSLv2|SSL_OP_NO_SSLv3);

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
	log_info("set openssl SNI to %s", name);
	trace("end");
	return (0);
}

static int
open_config_psk(nng_tls_engine_config *cfg, const char *identity,
    const uint8_t *key, size_t key_len)
{
#ifndef NNG_SUPP_TLS_PSK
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
		SSL_CTX_set_verify(cfg->ctx, SSL_VERIFY_NONE, NULL);
		log_info("NNG-TLS-CFG-AUTH" "AUTH MODE: NONE");
		return (0);
	case NNG_TLS_AUTH_MODE_OPTIONAL:
		SSL_CTX_set_verify(cfg->ctx, SSL_VERIFY_PEER, NULL);
		log_info("NNG-TLS-CFG-AUTH" "AUTH MODE: OPTION");
		return (0);
	case NNG_TLS_AUTH_MODE_REQUIRED:
	default:
		SSL_CTX_set_verify(cfg->ctx,
		    SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
		log_info("NNG-TLS-CFG-AUTH" "AUTH MODE: REQUIRE");
		return (0);
	}
	log_error("NNG-TLS-CFG-AUTH" "AUTH MODE: Unknown");
	return (NNG_EINVAL);
}

static int
open_config_ca_chain(
    nng_tls_engine_config *cfg, const char *certs, const char *crl)
{
	size_t len;
	trace("start");

#ifdef TLS_EXTERN_JT_SSLCTX
	// CA chain is already loaded into ctx by jitiot_get_sslctx
	NNI_ARG_UNUSED(certs);
	NNI_ARG_UNUSED(crl);
	log_info("NNG-TLS-CFG-CHAIN" "config but skip");
	return (0);
#endif

#ifndef NANOMQ_TLS_VENDOR
#define NANOMQ_TLS_VENDOR "VENDOR"
#endif

#ifdef TLS_EXTERN_PRIVATE_KEY
	// overwrite certs
	log_info("teeGetCA start");
	len = teeGetCA((char **)&certs);
#else
	if (certs == NULL) {
		log_info("open_config_ca_chain" "NULL certs detected!");
		return (NNG_EINVAL);
	}
	len = strlen(certs);

#endif //TLS_EXTERN_PRIVATE_KEY
	// Build a replacement store separately. A failed reload must leave the
	// previously configured CA chain intact.
	int         rv = NNG_ECRYPTO;
	BIO        *bio = NULL;
	X509_STORE *store = NULL;
	size_t      count = 0;
	if (certs == NULL || len == 0 || len > INT_MAX) {
		goto done;
	}
	if ((bio = BIO_new_mem_buf(certs, (int) len)) == NULL ||
	    (store = X509_STORE_new()) == NULL) {
		rv = NNG_ENOMEM;
		goto done;
	}
	for (;;) {
		ERR_clear_error();
		X509 *cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
		if (cert == NULL) {
			unsigned long err = ERR_peek_last_error();
			if (count == 0 || ERR_GET_LIB(err) != ERR_LIB_PEM ||
			    ERR_GET_REASON(err) != PEM_R_NO_START_LINE) {
				goto done;
			}
			ERR_clear_error(); // end of a valid PEM chain
			break;
		}
		int added = X509_STORE_add_cert(store, cert);
		X509_free(cert);
		if (added != 1) {
			goto done;
		}
		count++;
	}
	SSL_CTX_set_cert_store(cfg->ctx, store);
	store = NULL; // SSL_CTX owns the new store
	rv = 0;

done:
	X509_STORE_free(store);
	BIO_free(bio);
#ifdef TLS_EXTERN_PRIVATE_KEY
	if (certs)
		nng_free((void *) certs, len);
#endif
	if (rv != 0) {
		log_error("NNG-TLS-CFG-CACHAIN Failed to load CA certificates");
		return (rv);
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

#ifndef TLS_EXTERN_PRIVATE_KEY
// PEM_read_bio_PrivateKey calls this synchronously. Do not keep a copy
// of the passphrase in the TLS config or prompt on a missing passphrase.
static int
open_get_password(char *passwd, int size, int rw, void *ctx)
{
	const char *pass = ctx;
	size_t      len;

	(void) rw;
	if (pass == NULL || size <= 0 || (len = strlen(pass)) >= (size_t) size) {
		return (-1);
	}
	memcpy(passwd, pass, len + 1);
	return ((int) len);
}
#endif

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

#ifdef TLS_EXTERN_JT_SSLCTX
	// Own cert and private key are already loaded into ctx by jitiot_get_sslctx
	NNI_ARG_UNUSED(cert);
	NNI_ARG_UNUSED(key);
	NNI_ARG_UNUSED(pass);
	log_info("NNG-TLS-CFG-OWN-CERT" "config but skip");
	return (0);
#endif

#if NNG_OPENSSL_HAVE_PASSWORD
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
#else
	(void) pass;
#endif

#ifdef TLS_EXTERN_PRIVATE_KEY
	NNI_ARG_UNUSED(pass);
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

#ifdef TLS_EXTERN_PRIVATE_KEY
	if (len > 5 && 0 == strncmp(cert1, "-----", 5)) {
		xcert = PEM_read_bio_X509(biocert, NULL, NULL, NULL);
		if (!xcert) {
			log_error("NNG-TLS-CFG-OWNCHAIN" "Fail to convert pem certificate to x509");
			rv = NNG_ECRYPTO;
			goto error;
		}
	} else {
		xcert = d2i_X509_bio(biocert, NULL);
		if (!xcert) {
			log_error("NNG-TLS-CFG-OWNCHAIN" "Fail to convert der certificate to x509");
			rv = NNG_ECRYPTO;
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
		ERR_print_errors_fp(stderr);
		rv = NNG_ECRYPTO;
		goto error;
	}
	rv = 0;

#ifdef TLS_EXTERN_PRIVATE_KEY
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
	NNI_ARG_UNUSED(key);
	log_debug("NNG-TLS-CFG-CACHAIN" "Ready to set private key");
	SSL_CTX_set_private_key_method(cfg->ctx, &my_ssl_private_key_method);
	log_debug("NNG-TLS-CFG-CACHAIN" "Ready to set private key done");
/*
	log_info("eckey generate start");
	// Generate ECKEY
	EC_KEY *eckey = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
	if (eckey == NULL) {
		log_error("EC_KEY_new_by_curve_name failed");
		goto error;
	}
	// XXX Remove?
	if (0 == EC_KEY_generate_key(eckey)) {
		log_error("EC_KEY_generate_key failed");
		goto error;
	}

	// Update the sign
	const EC_KEY_METHOD *eckeyMethodOld = EC_KEY_get_method(eckey);
	EC_KEY_METHOD *eckeyMethodNew = EC_KEY_METHOD_new(eckeyMethodOld);

	SignFunction sign;
	SignSetup    signsetup;
	SignSig      signsig;
	EC_KEY_METHOD_get_sign(eckeyMethodNew, &sign, &signsetup, &signsig);
	sign = gSign;
	EC_KEY_METHOD_set_sign(eckeyMethodNew, sign, signsetup, signsig);

	if (EC_KEY_set_method(eckey, eckeyMethodNew) != 1) {
		log_error("EC_KEY_set_method failed");
		goto error;
	}

	// Create a fake Private key and set private key to ctx
	X509 *x509 = SSL_CTX_get0_certificate(cfg->ctx);
	if (!x509) {
		log_error("SSL_CTX_get0_certificate failed");
		goto error;
	}
	EVP_PKEY *pubkey = X509_get0_pubkey(x509);
	if (!pubkey) {
		log_error("X509_get0_pubkey failed");
		goto error;
	}
	EC_KEY *pubeckey = EVP_PKEY_get1_EC_KEY(pubkey);
	if (!pubeckey) {
		log_error("EVP_PKEY_get1_EC_KEY failed");
		goto error;
	}
	const EC_POINT *pubecpoint = EC_KEY_get0_public_key((const EC_KEY *)pubeckey);
	if (!pubecpoint) {
		log_error("EC_KEY_get0_public_key failed");
		goto error;
	}
	EVP_PKEY *prik = EVP_PKEY_new();
	if (!prik) {
		log_error("EVP_PKEY_new failed");
		goto error;
	}
	// Load the ECC private key
	if (1 != EC_KEY_set_public_key(eckey, pubecpoint) ||
	    1 != EVP_PKEY_set1_EC_KEY(prik, eckey)) {
		log_error("EC_KEY_set_public_key || EVP_PKEY_set1_EC_KEY failed");
		goto error;
	}
	if (SSL_CTX_use_PrivateKey(cfg->ctx, prik) <= 0) {
		log_error("SSL_CTX_use_PrivateKey failed");
		ERR_print_errors_fp(stderr);
		goto error;
	}

	// check the ECC private key
	if (!SSL_CTX_check_private_key(cfg->ctx)) {
		log_error("Private key does not match the certificate public key");
		goto error;
	}
*/

#else
	// Present intermediates from certfile with this leaf. They are
	// independent of the CA store used to verify the peer.
	if (SSL_CTX_clear_chain_certs(cfg->ctx) != 1) {
		rv = NNG_ECRYPTO;
		goto error;
	}
	for (;;) {
		ERR_clear_error();
		X509 *extra = PEM_read_bio_X509(biocert, NULL, NULL, NULL);
		if (extra == NULL) {
			unsigned long err = ERR_peek_last_error();
			if (ERR_GET_LIB(err) != ERR_LIB_PEM ||
			    ERR_GET_REASON(err) != PEM_R_NO_START_LINE) {
				rv = NNG_ECRYPTO;
				goto error;
			}
			ERR_clear_error();
			break;
		}
		int added = SSL_CTX_add1_chain_cert(cfg->ctx, extra);
		X509_free(extra);
		if (added != 1) {
			rv = NNG_ECRYPTO;
			goto error;
		}
	}
	len = strlen(key);
	biokey = BIO_new_mem_buf(key, len);
	if (!biokey) {
		log_error("NNG-TLS-CFG-OWNCHAIN" "Failed to create key BIO");
		rv = NNG_ENOMEM;
		goto error;
	}
	pkey = PEM_read_bio_PrivateKey(
	    biokey, NULL, open_get_password, (void *) pass);
	if (!pkey) {
		log_error("NNG-TLS-CFG-OWNCHAIN" "Failed to load key from buffer");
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
		ERR_print_errors_fp(stderr);
		rv = NNG_ECRYPTO;
		goto error;
	}
#endif // TLS_EXTERN_PRIVATE_KEY

error:
#ifdef TLS_EXTERN_PRIVATE_KEY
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
	if ((min_ver < NNG_TLS_1_0) || (min_ver > max_ver) ||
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
		for (char **p = alpn_list; *p != NULL; ++p) {
			size_t proto_len = strlen(*p);
			if (proto_len == 0 || proto_len > 255) {
				log_warn("proto length over 255 or eq 0 is NOT supported (%s). Skip", *p);
				return NNG_EINVAL;
			}
			alpn_len += (1 + proto_len);
		}
		if (alpn_len == 0)
			return NNG_EINVAL;
		if ((alpn_str = nng_alloc(sizeof(char) * (alpn_len + 1))) == NULL)
			return NNG_ENOMEM;

		for (char **p = alpn_list; *p != NULL; ++p) {
			size_t proto_len     = strlen(*p);
			alpn_str[alpn_idx++] = (unsigned char) proto_len;
			memcpy(alpn_str + alpn_idx, *p, proto_len);
			alpn_idx += proto_len;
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
				ERR_print_errors_fp(stderr);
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
	.size      = sizeof(nng_tls_engine_conn),
	.init      = open_conn_init,
	.fini      = open_conn_fini,
	.close     = open_conn_close,
	.recv      = open_conn_recv,
	.send      = open_conn_send,
	.handshake = open_conn_handshake,
	.verified  = open_conn_verified,
	.peer_cn   = open_conn_peer_cn,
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
