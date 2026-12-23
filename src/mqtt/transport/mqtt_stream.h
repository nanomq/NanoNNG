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
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "nng/supplemental/nanolib/log.h"

// Consume one read. Only NNG_EAGAIN requires another submission, with
// the IOV already set. The caller holds the pipe lock through submission.
static int
mqtt_stream_advance(nni_aio *aio, uint8_t *header, size_t *hlen,
    nni_msg **msg, size_t max, nni_atomic_bool *closed)
{
	nni_iov  iov;
	uint32_t len;
	size_t   n = nni_aio_count(aio);

	if (*msg == NULL) {
		*hlen += n;
	}
	nni_aio_iov_advance(aio, n);
	if (nni_aio_iov_count(aio) != 0) {
		return (nni_atomic_get_bool(closed) ? NNG_ECLOSED : NNG_EAGAIN);
	}
	if (*msg != NULL) {
		return (0); // Body complete.
	}

	// Read the entire Remaining Length field before decoding it once.
	if (header[*hlen - 1] & 0x80) {
		if (*hlen == NNI_NANO_MAX_HEADER_SIZE) {
			return (PACKET_TOO_LARGE);
		}
		iov.iov_buf = header + *hlen;
		iov.iov_len = 1;
		nni_aio_set_iov(aio, 1, &iov);
		return (nni_atomic_get_bool(closed) ? NNG_ECLOSED : NNG_EAGAIN);
	}
	if (mqtt_get_remaining_length(header, *hlen - 1, &len, NULL) != 0) {
		return (PROTOCOL_ERROR);
	}
	if (max == 0) {
		max = NANO_MAX_PACKET_SIZE;
	}
	if (len > max) {
		log_error("Packet too large in receive: %zu > %zu", (size_t) len, max);
		return (PACKET_TOO_LARGE);
	}
	if (len != 0 && nni_atomic_get_bool(closed)) {
		return (NNG_ECLOSED);
	}
	if (nni_msg_alloc(msg, len) != 0) {
		return (UNSPECIFIED_ERROR);
	}
	nni_msg_header_append(*msg, header, *hlen);
	if (len == 0) {
		return (0);
	}
	iov.iov_buf = nni_msg_body(*msg);
	iov.iov_len = len;
	nni_aio_set_iov(aio, 1, &iov);
	return (NNG_EAGAIN);
}

// The callback owns the active request. Only the head gets its error.
// No later request can run on a stream that stopped mid-packet.
static void
mqtt_stream_drain(nni_list *queue, int rv)
{
	nni_aio *aio;

	while ((aio = nni_list_first(queue)) != NULL) {
		nni_aio_list_remove(aio);
		nni_aio_finish_error(aio, rv);
		rv = SERVER_SHUTTING_DOWN;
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
