// Cornex SDK/ENGINE support. No device private key is exported.
#ifndef NNG_TLS_OPENSSL_CORNEX_PKI_H
#define NNG_TLS_OPENSSL_CORNEX_PKI_H
#include <openssl/ssl.h>
// Lifecycle only: does not load SDK or contact TEE during NanoMQ startup.
extern int nni_cornex_pki_init(void);
extern void nni_cornex_pki_fini(void);
// Called on each client connection; failure is handled by the dialer retry.
extern int nni_cornex_pki_apply(SSL *ssl);
#endif
