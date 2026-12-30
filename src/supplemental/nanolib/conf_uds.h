// Copyright 2026 NanoMQ Team, Inc.
// SPDX-License-Identifier: MIT

#ifndef NANOLIB_CONF_UDS_H
#define NANOLIB_CONF_UDS_H

#include "nng/supplemental/nanolib/conf.h"

// MQTT and NNG use transport URLs. HTTP keeps the path separate from its URI.
typedef enum {
	NNI_UDS_MQTT,
	NNI_UDS_HTTP,
	NNI_UDS_EXCHANGE,
} nni_uds_endpoint;

char *nni_conf_uds_url(const char *, nni_uds_endpoint);
void  nni_conf_uds_clear(conf *);

#endif
