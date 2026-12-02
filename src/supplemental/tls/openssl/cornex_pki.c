// Cornex PKI identity is loaded per TLS connection; local MQTT does not require PKI.

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

// OpenSSL 3.x 把 ENGINE API 标为 deprecated，但楚能 PKI 只提供 engine 形态，
// 这里是有意使用（见 ADR-0001）。屏蔽本 translation unit 的 deprecated 告警。
#define OPENSSL_SUPPRESS_DEPRECATED

#include <openssl/bio.h>
#include <openssl/engine.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/ui.h>
#include <openssl/x509.h>
#include <openssl/x509err.h>
#include <openssl/x509v3.h> // X509_check_issued()

#if defined(OPENSSL_NO_DSO) || defined(OPENSSL_NO_ENGINE)
#error "Cornex PKI requires OpenSSL DSO and ENGINE support"
#endif

#include "core/nng_impl.h"

#include "cn_x509_api.h"
#include "cornex_pki.h"

// 编译期默认 engine 路径；运行期可用环境变量 NANOMQ_CORNEX_PKI_ENGINE 覆盖
#ifndef NANOMQ_CORNEX_PKI_ENGINE_PATH
#define NANOMQ_CORNEX_PKI_ENGINE_PATH "/mnt/lib64/libcn_x509_engine.so"
#endif

#define CORNEX_PKI_ENGINE_ID "easysec"
// ENGINE_load_private_key 的 key id，见厂商 client_socket.c 示例
#define CORNEX_PKI_KEY_ID "ec_key"
#define CORNEX_PKI_CHAIN_MAX 8192

static ENGINE *cornex_engine;
static void *cornex_sdk;
static nni_mtx cornex_lock;
static bool (*sdk_init)(void);
static int32_t (*sdk_chain)(uint8_t *, int32_t *);
static bool sdk_ready;

int
nni_cornex_pki_init(void)
{
	nni_mtx_init(&cornex_lock);
	return (0);
}

void
nni_cornex_pki_fini(void)
{
	if (cornex_engine != NULL) {
		ENGINE_finish(cornex_engine);
		ENGINE_free(cornex_engine);
		cornex_engine = NULL;
	}
	if (cornex_sdk != NULL) {
		dlclose(cornex_sdk);
		cornex_sdk = NULL;
	}
	sdk_ready = false;
	nni_mtx_fini(&cornex_lock);
}

static int
cornex_pki_load_sdk(void)
{
	const char *path = getenv("NANOMQ_CORNEX_PKI_LIBRARY");
	if (cornex_sdk == NULL) {
		if (path == NULL || path[0] == '\0') {
			path = "/mnt/lib64/libcn_x509_proxy.so";
		}
		if ((cornex_sdk = dlopen(path, RTLD_NOW | RTLD_LOCAL)) == NULL) {
			log_error("NNG-TLS-CORNEX: cannot load SDK: %s", dlerror());
			return (NNG_ECRYPTO);
		}
		sdk_init = (bool (*)(void)) dlsym(cornex_sdk, "pkiLibraryInit");
		sdk_chain = (int32_t (*)(uint8_t *, int32_t *))
		    dlsym(cornex_sdk, "getX509CertChain");
		if (sdk_init == NULL || sdk_chain == NULL) {
			log_error("NNG-TLS-CORNEX: SDK is missing required entry points");
			dlclose(cornex_sdk);
			cornex_sdk = NULL;
			return (NNG_ECRYPTO);
		}
	}
	if (!sdk_ready) {
		if (!sdk_init()) {
			log_error("NNG-TLS-CORNEX: pkiLibraryInit failed; will retry");
			return (NNG_ECRYPTO);
		}
		sdk_ready = true;
	}
	return (0);
}

static void
cornex_pki_log_errors(const char *what)
{
	unsigned long err;
	char          buf[256];

	while ((err = ERR_get_error()) != 0) {
		ERR_error_string_n(err, buf, sizeof(buf));
		log_error("NNG-TLS-CORNEX" "%s: %s", what, buf);
	}
}

// 显式加载 dynamic engine（D8）：engine 的加载不经过配置文件（openssl.cnf / OPENSSL_CONF）
static ENGINE *
cornex_pki_load_engine(void)
{
	const char *path;
	ENGINE     *e;

	// 可能已被同进程其它组件加载过
	if ((e = ENGINE_by_id(CORNEX_PKI_ENGINE_ID)) != NULL) {
		log_info("NNG-TLS-CORNEX" "engine %s already loaded",
		    CORNEX_PKI_ENGINE_ID);
		if (ENGINE_init(e) == 1) {
			return (e);
		}
		ENGINE_free(e);
		return (NULL);
	}
	ERR_clear_error(); // An unregistered engine is expected on first use.

	path = getenv("NANOMQ_CORNEX_PKI_ENGINE");
	if (path == NULL || path[0] == '\0') {
		path = NANOMQ_CORNEX_PKI_ENGINE_PATH;
	}

	ENGINE_load_dynamic();
	if ((e = ENGINE_by_id("dynamic")) == NULL) {
		log_error("NNG-TLS-CORNEX" "ENGINE_by_id(dynamic) failed");
		cornex_pki_log_errors("ENGINE_by_id(dynamic)");
		return (NULL);
	}
	if (ENGINE_ctrl_cmd_string(e, "SO_PATH", path, 0) != 1 ||
	    ENGINE_ctrl_cmd_string(e, "ID", CORNEX_PKI_ENGINE_ID, 0) != 1 ||
	    ENGINE_ctrl_cmd_string(e, "LIST_ADD", "0", 0) != 1 ||
	    ENGINE_ctrl_cmd_string(e, "LOAD", NULL, 0) != 1) {
		log_error("NNG-TLS-CORNEX" "failed to load engine from %s", path);
		cornex_pki_log_errors("dynamic engine ctrl");
		ENGINE_free(e);
		return (NULL);
	}
	if (ENGINE_init(e) != 1) {
		log_error("NNG-TLS-CORNEX" "ENGINE_init failed for %s", path);
		cornex_pki_log_errors("ENGINE_init");
		ENGINE_free(e);
		return (NULL);
	}
	// Keep both references until nni_cornex_pki_fini().
	log_info("NNG-TLS-CORNEX" "engine %s loaded from %s",
	    CORNEX_PKI_ENGINE_ID, path);
	return (e);
}

static int
cornex_pki_install_identity(SSL *ssl)
{
	X509     *cert = NULL;
	EVP_PKEY *pkey = NULL;

	// 身份证书由 engine 提供（底层走 SDK 存储）
	if (ENGINE_load_ssl_client_cert(
	        cornex_engine, NULL, NULL, &cert, NULL, NULL, NULL, NULL) != 1) {
		log_error("NNG-TLS-CORNEX" "ENGINE_load_ssl_client_cert failed");
		cornex_pki_log_errors("ENGINE_load_ssl_client_cert");
		return (NNG_ECRYPTO);
	}
	if (SSL_use_certificate(ssl, cert) != 1) {
		log_error("NNG-TLS-CORNEX" "SSL_CTX_use_certificate failed");
		cornex_pki_log_errors("SSL_CTX_use_certificate");
		X509_free(cert);
		return (NNG_ECRYPTO);
	}
	X509_free(cert);

	// 私钥永不离开 TEE：这里拿到的是 engine 支撑的 EVP_PKEY
	if ((pkey = ENGINE_load_private_key(
	         cornex_engine, CORNEX_PKI_KEY_ID, UI_OpenSSL(), NULL)) == NULL) {
		log_error("NNG-TLS-CORNEX" "ENGINE_load_private_key(%s) failed",
		    CORNEX_PKI_KEY_ID);
		cornex_pki_log_errors("ENGINE_load_private_key");
		return (NNG_ECRYPTO);
	}
	if (SSL_use_PrivateKey(ssl, pkey) != 1) {
		log_error("NNG-TLS-CORNEX" "SSL_CTX_use_PrivateKey failed");
		cornex_pki_log_errors("SSL_CTX_use_PrivateKey");
		EVP_PKEY_free(pkey);
		return (NNG_ECRYPTO);
	}
	EVP_PKEY_free(pkey);

	if (SSL_check_private_key(ssl) != 1) {
		log_error("NNG-TLS-CORNEX" "private key does not match certificate");
		cornex_pki_log_errors("SSL_CTX_check_private_key");
		return (NNG_ECRYPTO);
	}
	return (0);
}

static int
cornex_pki_install_chain(SSL *ssl)
{
	uint8_t   *buf;
	int32_t    len = CORNEX_PKI_CHAIN_MAX;
	BIO       *bio;
	X509      *cert;
	X509_STORE *store;
	int        rv = 0;
	int        count = 0;

	if ((buf = nni_zalloc(CORNEX_PKI_CHAIN_MAX)) == NULL) {
		return (NNG_ENOMEM);
	}
	if (sdk_chain(buf, &len) != 0 || len <= 0 || len > CORNEX_PKI_CHAIN_MAX) {
		log_error("NNG-TLS-CORNEX" "getX509CertChain failed (%d)", len);
		nni_free(buf, CORNEX_PKI_CHAIN_MAX);
		return (NNG_ECRYPTO);
	}
	if ((bio = BIO_new_mem_buf(buf, len)) == NULL) {
		nni_free(buf, CORNEX_PKI_CHAIN_MAX);
		return (NNG_ENOMEM);
	}
	if ((store = X509_STORE_new()) == NULL) {
		BIO_free(bio);
		nni_free(buf, CORNEX_PKI_CHAIN_MAX);
		return (NNG_ENOMEM);
	}

	ERR_clear_error();
	while ((cert = PEM_read_bio_X509(bio, NULL, 0, NULL)) != NULL) {
		count++;
		// 信任锚：用于校验对端服务端（D6）
		if (X509_STORE_add_cert(store, cert) != 1) {
			unsigned long err = ERR_peek_last_error();
			// 链里有重复项不是错误，忽略即可
			if (ERR_GET_REASON(err) != X509_R_CERT_ALREADY_IN_HASH_TABLE) {
				log_error("NNG-TLS-CORNEX" "X509_STORE_add_cert failed");
				cornex_pki_log_errors("X509_STORE_add_cert");
				X509_free(cert);
				rv = NNG_ECRYPTO;
				break;
			}
			ERR_clear_error();
		}
		// 自身链：把中间 CA 一并发出；自签发的根（issuer==subject，X509_check_issued 判定）不加（D6）
		if (X509_check_issued(cert, cert) != X509_V_OK) {
			if (SSL_add1_chain_cert(ssl, cert) != 1) {
				X509_free(cert);
				rv = NNG_ECRYPTO;
				break;
			}
		}
		X509_free(cert);
	}
	// PEM EOF has NO_START_LINE; malformed certificates must fail closed.
	unsigned long err = ERR_peek_last_error();
	if (count == 0 || (err != 0 &&
	    !(ERR_GET_LIB(err) == ERR_LIB_PEM &&
	        ERR_GET_REASON(err) == PEM_R_NO_START_LINE))) {
		rv = NNG_ECRYPTO;
	}
	ERR_clear_error();
	if (rv == 0 && SSL_set1_verify_cert_store(ssl, store) != 1) {
		rv = NNG_ECRYPTO;
	}
	X509_STORE_free(store);
	BIO_free(bio);
	nni_free(buf, CORNEX_PKI_CHAIN_MAX);
	return (rv);
}

int
nni_cornex_pki_apply(SSL *ssl)
{
	int rv;

	// SDK/ENGINE calls may not be thread safe. Each SSL owns its identity and
	// trust store, so reconnects never mutate a context used by another TLS link.
	nni_mtx_lock(&cornex_lock);
	if ((rv = cornex_pki_load_sdk()) != 0) {
		goto done;
	}
	if (cornex_engine == NULL &&
	    (cornex_engine = cornex_pki_load_engine()) == NULL) {
		rv = NNG_ECRYPTO;
		goto done;
	}
	if ((rv = cornex_pki_install_identity(ssl)) != 0 ||
	    (rv = cornex_pki_install_chain(ssl)) != 0) {
		goto done;
	}
	SSL_set_verify(ssl, SSL_VERIFY_PEER, NULL);
	if (SSL_set_min_proto_version(ssl, TLS1_3_VERSION) != 1 ||
	    SSL_set_max_proto_version(ssl, TLS1_3_VERSION) != 1 ||
	    SSL_set_ciphersuites(ssl, "TLS_AES_256_GCM_SHA384") != 1) {
		rv = NNG_ECRYPTO;
		goto done;
	}
	log_info("NNG-TLS-CORNEX: client identity installed (PKI/TEE)");
done:
	nni_mtx_unlock(&cornex_lock);
	return (rv);
}
