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
#include "core/sockimpl.h"
#include "nng/mqtt/mqtt_client.h"
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "supplemental/mqtt/mqtt_msg.h"

// Dialer shutdown can close the transport first. A direct pipe close
// marks the core pipe closed before cancelling the protocol AIO.
static bool
mqtt_tcp_stream_closed(nni_pipe *pipe, nni_atomic_bool *closed)
{
	return (nni_atomic_get_bool(closed) || nni_pipe_is_closed(pipe));
}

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

// Consume one read. Only NNG_EAGAIN requires another submission, with
// the IOV already set. The caller holds the pipe lock through submission.
static int
mqtt_tcp_stream_advance(nni_aio *aio, uint8_t *header, size_t *hlen,
    nni_msg **msg, size_t max, bool closed)
{
	nni_iov  iov;
	uint32_t len;
	size_t   n = nni_aio_count(aio);

	if (*msg == NULL) {
		*hlen += n;
	}
	if (mqtt_tcp_stream_partial(aio, n)) {
		return (closed ? NNG_ECLOSED : NNG_EAGAIN);
	}
	if (*msg != NULL) {
		return (0); // Body complete.
	}

	// Only a zero Remaining Length completes the packet at the header.
	if (closed && header[1] != 0) {
		return (NNG_ECLOSED);
	}
	if (header[*hlen - 1] & MQTT_LENGTH_CONTINUATION_BIT) {
		if (*hlen >= NNI_NANO_MAX_HEADER_SIZE ||
		    *hlen > MQTT_MAX_LENGTH_BYTES) {
			return (PACKET_TOO_LARGE);
		}
		iov.iov_buf = header + *hlen;
		iov.iov_len = 1;
		nni_aio_set_iov(aio, 1, &iov);
		return (NNG_EAGAIN);
	}
	if (mqtt_get_remaining_length(header, *hlen - 1, &len, NULL) != 0) {
		return (PROTOCOL_ERROR);
	}
	if (max == 0) {
		max = NANO_MAX_PACKET_SIZE;
	}
	if (len > max) {
		log_error("Packet too large in receive: %zu > %zu",
		    (size_t) len, max);
		return (PACKET_TOO_LARGE);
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
mqtt_tcp_stream_drain(nni_list *queue, int rv)
{
	nni_aio *aio;

	while ((aio = nni_list_first(queue)) != NULL) {
		nni_aio_list_remove(aio);
		nni_aio_finish_error(aio, rv);
		rv = SERVER_SHUTTING_DOWN;
	}
}

// The stream callback owns the head. During close, aborting it again
// could overwrite a successful result before the callback runs.
static void
mqtt_tcp_stream_cancel(nni_list *queue, nni_aio *aio, nni_aio *io, int rv,
    bool closed)
{
	if (!nni_aio_list_active(aio)) {
		return;
	}
	if (nni_list_first(queue) != aio) {
		nni_aio_list_remove(aio);
		nni_aio_finish_error(aio, rv);
	} else if (!closed) {
		nni_aio_abort(io, rv);
	}
}

#endif
