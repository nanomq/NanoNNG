//
// Copyright 2026 NanoMQ Team, Inc.
//
// This software is supplied under the terms of the MIT License, a
// copy of which should be located in the distribution where this
// file was obtained (LICENSE.txt).  A copy of the license may also be
// found online at https://opensource.org/licenses/MIT.
//

#ifndef MQTT_STREAM_H
#define MQTT_STREAM_H

#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "nng/mqtt/mqtt_client.h"

// The stream callback owns the head of each queue until it completes.
// Fail the remaining requests when the pipe cannot start another I/O.
static void
mqtt_stream_drain(nni_list *queue)
{
	nni_aio *aio;

	while ((aio = nni_list_first(queue)) != NULL) {
		nni_aio_list_remove(aio);
		nni_aio_finish_error(aio, SERVER_SHUTTING_DOWN);
	}
}

// Either the dialer or the core pipe can initiate shutdown. In both
// cases pipe_close closes the stream AIO. An extra abort here could
// overwrite a completed result while its callback is still pending.
static void
mqtt_stream_abort(nni_pipe *pipe, nni_atomic_bool *closed, nni_aio *aio, int rv)
{
	if (!nni_atomic_get_bool(closed) && !nni_pipe_is_closed(pipe)) {
		nni_aio_abort(aio, rv);
	}
}

#endif
