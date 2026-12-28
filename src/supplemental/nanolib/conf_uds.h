// Copyright 2026 NanoMQ Team, Inc.
// SPDX-License-Identifier: MIT

#ifndef NANOLIB_CONF_UDS_H
#define NANOLIB_CONF_UDS_H

#include "nng/supplemental/nanolib/conf.h"

// MQTT uses a transport URL. HTTP keeps the socket path separate from its URI.
char *nni_conf_uds_url(const char *, bool);
void  nni_conf_uds_clear(conf *);

#endif
