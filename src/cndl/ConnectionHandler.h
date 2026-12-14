// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include "Limits.h"
#include "unique_function.h"

#include <simplyfile/Epoll.h>
#include <simplyfile/socket/Socket.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

namespace cndl {

struct ProtocolHandler;
struct Dispatcher;

struct ConnectionHandler {
    using ClientSocket = simplyfile::ClientSocket;
    using Epoll = simplyfile::Epoll;
    using ByteBuf = std::vector<std::byte>;
    using ByteView = std::basic_string_view<std::byte>;
    using AfterSentCB = unique_func<void()>;
    using TransmitJob = std::tuple<ByteBuf, std::size_t, AfterSentCB>;

    ConnectionHandler(ClientSocket cs, Epoll& load_balancer, Dispatcher& dispatcher, Limits const& limits = {});
    ~ConnectionHandler();

    ConnectionHandler(ConnectionHandler&&) noexcept;
    ConnectionHandler& operator=(ConnectionHandler&&) noexcept;

    // IO is handled here
    void operator()(int flags);

    // try to send out_buf immediately and  enqueue the unsent remainder the write_queue of this connection handler
    // when the transmission is done on_after_sent will be called
    void write(ByteBuf out_buf, AfterSentCB on_after_sent={});

    void close(bool blocking); // closes the underlying socket and removes it from the IO loop

    // shuts the sending side of the socket down; the connection then closes itself from its own IO callback, once the
    // peer closes as well or after grace. Unlike close() it is safe from any thread, and never destroys the connection
    // synchronously
    void shutdown(std::chrono::milliseconds grace);

    // whether the peer acknowledged more of the output since the last call (the first call tells nothing): it is
    // alive and reading, if slowly. Safe from any thread
    bool tookOutput();

    // calls cb from the connection's next IO event (on its IO thread) instead of right away, after the output queued
    // before. Not called if the connection is closed by then. Safe from any thread
    void post(AfterSentCB cb);

    // drops the connection if the peer takes none of the queued output for about timeout (until shutdown() is called,
    // which replaces this deadline). Safe from any thread
    void closeIfStalled(std::chrono::milliseconds timeout);

    size_t getOutBufferSize() const;

    Dispatcher& getDispatcher();

    Epoll& getIOLoop();

    Limits const& getLimits() const;
private:
    struct Pimpl;
    std::unique_ptr<Pimpl> pimpl;
};


}
