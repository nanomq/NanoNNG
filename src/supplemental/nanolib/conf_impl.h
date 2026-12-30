// Internal helpers shared by the legacy and HOCON configuration parsers.
#ifndef NNI_NANOLIB_CONF_IMPL_H
#define NNI_NANOLIB_CONF_IMPL_H

#include "nng/supplemental/nanolib/conf.h"

int  nni_conf_parse_legacy(conf *);
void nni_conf_http_credentials_free(conf_http_server *);

#endif
