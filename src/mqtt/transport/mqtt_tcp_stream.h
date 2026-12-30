//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#ifndef MQTT_TCP_STREAM_H
#define MQTT_TCP_STREAM_H

#include "core/nng_impl.h"

// The next packet replaces the IOV. Only a short transfer needs to advance it.
static bool
mqtt_tcp_stream_partial(nni_aio *aio, size_t n)
{
	if (n == nni_aio_iov_count(aio)) {
		return (false);
	}
	nni_aio_iov_advance(aio, n);
	return (true);
}

#endif
