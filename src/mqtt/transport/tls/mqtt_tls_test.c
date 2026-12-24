//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nng/mqtt/mqtt_client.h>
#include <nng/nng.h>
#include <nng/supplemental/tls/tls.h>

#include "core/nng_impl.h"
#include "core/sockimpl.h"

#include <nuts.h>

#include "mqtt/transport/mqtt_close_test.h"
#include "mqtt/transport/mqtt_io_test.h"

extern bool  nni_mqtts_tcptran_test_has_pipe(void *, bool);
extern void *nni_mqtts_tcptran_test_pipe(void *, nng_stream *, uint8_t);

static void
tls_configs(nng_tls_config **server, nng_tls_config **client)
{
	NUTS_ASSERT(nng_tls_config_alloc(server, NNG_TLS_MODE_SERVER) == 0);
	NUTS_ASSERT(nng_tls_config_own_cert(
	                *server, nuts_server_crt, nuts_server_key, NULL) == 0);
	NUTS_ASSERT(nng_tls_config_alloc(client, NNG_TLS_MODE_CLIENT) == 0);
	NUTS_ASSERT(
	    nng_tls_config_ca_chain(*client, nuts_server_crt, NULL) == 0);
	NUTS_ASSERT(nng_tls_config_server_name(*client, "localhost") == 0);
}

static void
test_close_during_io(void)
{
	mqtt_test_close_io("tls+mqtt-tcp://127.0.0.1:1883",
	    nni_mqtts_tcptran_test_pipe);
}

// Each round requires a fresh TLS handshake. Exercise each delay five times.
static void
test_close_while_receiving(void)
{
	mqtt_close_config cfg = { .has_pipe = nni_mqtts_tcptran_test_has_pipe };
	tls_configs(&cfg.server, &cfg.client);
	close_while_receiving(&cfg, 20);
	nng_tls_config_free(cfg.client);
	nng_tls_config_free(cfg.server);
}

static void
tls_close_while_negotiating(bool cancel)
{
	mqtt_close_config cfg = { .has_pipe = nni_mqtts_tcptran_test_has_pipe };
	tls_configs(&cfg.server, &cfg.client);
	close_while_negotiating(&cfg, cancel);
	nng_tls_config_free(cfg.client);
	nng_tls_config_free(cfg.server);
}

static void
test_close_while_negotiating(void)
{
	tls_close_while_negotiating(false);
}

static void
test_close_unmatched_pipe(void)
{
	tls_close_while_negotiating(true);
}

NUTS_TESTS = {
	{ "close during I/O completion", test_close_during_io },
	{ "close while receiving", test_close_while_receiving },
	{ "close while negotiating", test_close_while_negotiating },
	{ "close unmatched pipe", test_close_unmatched_pipe },
	{ NULL, NULL },
};
