// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: MIT
#pragma once

#include <chrono>
#include <cstddef>

namespace cndl {

// limits and timeouts of the connections of a Server (see Server::setLimits). The sizes of the body, the number of
// multipart parts and the websocket message size may be 0: then no request body (resp. no multipart part, no non-empty
// websocket message) is accepted. The other values must be positive
struct Limits {
    std::size_t max_header_size    = 64 * 1024;        // request line + header fields of a request (else 431)
    // the request target (else 414). Routes match it with std::regex, which (libstdc++ up to GCC 15) recurses per
    // character and overflows the stack for long input: keep this small
    std::size_t max_url_size       = 8 * 1024;
    std::size_t max_body_size      = 16 * 1024 * 1024; // Content-Length of a request (else 413); chunked bodies are not supported
    // parts of a multipart/form-data body (else 413): each is parsed into maps and strings, which need a multiple of the
    // part's size (about 700 bytes for the smallest), so max_body_size alone does not bound the memory
    std::size_t max_multipart_parts = 1024;
    std::size_t max_message_size   = 16 * 1024 * 1024; // a (reassembled) websocket message (else closed with 1009)
    std::size_t max_read_per_event = 64 * 1024;        // read from one connection at a time, for fairness
    std::size_t max_queued_output  = 1024 * 1024;      // reading pauses while this much output is queued

    // timeouts are capped at 10 years by setLimits (milliseconds::max() may be used for "none").
    // http connections are closed after idle_timeout without any traffic, or after request_timeout without
    // sending anything back (e.g. a slowly sent request); checked every idle_timeout/2, so they may take up to that
    // much longer. The time a handler takes is not counted. Websockets use idle_timeout for TCP keepalive instead (a peer that is gone is detected after about
    // 1.5 * idle_timeout); use Websocket::setAutoPing to also detect peers that are alive but do not answer
    std::chrono::milliseconds idle_timeout{60'000};
    std::chrono::milliseconds request_timeout{300'000};
    // after a websocket close frame was sent: how long to wait for the peer to close the connection. Before it was
    // sent (output still queued): the connection is dropped if the peer takes nothing for this long
    std::chrono::milliseconds close_timeout{5'000};
};

}
