//
// Copyright 2020 Staysail Systems, Inc. <info@staysail.tech>
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#include <ctype.h>
#include <stdbool.h>
#include <string.h>

#include "core/nng_impl.h"

#include "http_api.h"

static struct {
	const char *upper;
	const char *lower;
} http_schemes[] = {
	{
	    .upper = "http",
	    .lower = "tcp",
	},
	{
	    .upper = "ws",
	    .lower = "tcp",
	},
	{
	    .upper = "nmq-ws",
	    .lower = "tcp",
	},
	{
	    .upper = "nmq+ws",
	    .lower = "tcp",
	},
	{
	    .upper = "https",
	    .lower = "tls+tcp",
	},
	{
	    .upper = "wss",
	    .lower = "tls+tcp",
	},
	{
	    .upper = "nmq-wss",
	    .lower = "tls+tcp",
	},
	{
	    .upper = "nmq+wss",
	    .lower = "tls+tcp",
	},
	{
	    .upper = "http4",
	    .lower = "tcp4",
	},
	{
	    .upper = "ws4",
	    .lower = "tcp4",
	},
	{
	    .upper = "nmq-ws4",
	    .lower = "tcp4",
	},
	{
	    .upper = "nmq+ws4",
	    .lower = "tcp4",
	},
	{
	    .upper = "http6",
	    .lower = "tcp6",
	},
	{
	    .upper = "ws6",
	    .lower = "tcp6",
	},
	{
	    .upper = "nmq-ws6",
	    .lower = "tcp6",
	},
	{
	    .upper = "nmq+ws6",
	    .lower = "tcp6",
	},
	{
	    .upper = "https4",
	    .lower = "tls+tcp4",
	},
	{
	    .upper = "wss4",
	    .lower = "tls+tcp4",
	},
	{
	    .upper = "https6",
	    .lower = "tls+tcp6",
	},
	{
	    .upper = "wss6",
	    .lower = "tls+tcp6",
	},
#if defined(NNG_TRANSPORT_IPC) && defined(NNG_PLATFORM_POSIX)
	{
	    .upper = "http+uds",
	    .lower = "ipc",
	},
#endif
	{
	    .upper = NULL,
	    .lower = NULL,
	},
};

int
nni_http_stream_url(nni_url *stream, const nni_url *url)
{
	for (int i = 0; http_schemes[i].upper != NULL; i++) {
		const char *scheme = http_schemes[i].lower;
		if (strcmp(http_schemes[i].upper, url->u_scheme) != 0) {
			continue;
		}
		if ((strcmp(scheme, "ipc") == 0) &&
		    !nni_url_uds_path_valid(url->u_path)) {
			return (NNG_EADDRINVAL);
		}
		*stream          = *url;
		stream->u_scheme = (char *) scheme;
		return (0);
	}
	return (NNG_EADDRINVAL);
}
