// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace cndl {

struct ConnectionHandler;

struct ProtocolHandler {
    using ByteBuf = std::vector<std::byte>;
    using ByteView = std::basic_string_view<std::byte>;
    using ProtocolChange = std::optional<std::unique_ptr<ProtocolHandler>>;
    using ConsumeResult = std::pair<std::size_t, ProtocolChange>;

    ProtocolHandler(ConnectionHandler* handler) : connection_handler{handler} {}
    virtual ~ProtocolHandler() = default;

    // called when data was received
    // return the amount of bytes consumed
    virtual ConsumeResult onDataReceived(ByteView received) = 0;
    // called when the remote hung up
    virtual void onPeerClose() {}
    // called when the connection caught an exception from a callback (e.g. an after-sent callback) and is about to be
    // closed (followed by onPeerClose)
    virtual void onException([[maybe_unused]] std::exception_ptr exception) {}

    void setConnectionHandler(ConnectionHandler* new_handler) {
        connection_handler = new_handler;
    }
    // bytes queued for sending (not yet accepted by the socket); e.g. to throttle a websocket that is sent to faster
    // than the peer reads
    size_t getOutBufferSize() const;
protected:
    ConnectionHandler* connection_handler;
};

}
