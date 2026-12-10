// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include "Dispatcher.h"
#include "Limits.h"

#include <simplyfile/Epoll.h>
#include <simplyfile/socket/Host.h>

#include <sys/socket.h>

namespace cndl {

struct Server {
    Server(simplyfile::Host const& host, simplyfile::Epoll& epoll, int backlog=SOMAXCONN);
    Server(simplyfile::Epoll& epoll);
    ~Server();
    // a moved-from Server may only be assigned to or destroyed
    Server(Server&&) noexcept;
    Server& operator=(Server&&) noexcept;

    void listen(simplyfile::Host const& host, int backlog=SOMAXCONN);

    Dispatcher& getDispatcher();

    // limits and timeouts for connections accepted from now on; throws std::invalid_argument for zero values
    void setLimits(Limits const& limits);
    Limits getLimits() const;

    simplyfile::Epoll& getEpoll();

    // returns a singleton for applications where the routing shall be done globally. It is never destroyed: at process
    // exit its connections are not closed (no onClose is called), the OS closes their sockets
    static Server& getGlobalServer();

private:
    struct Pimpl;
    std::unique_ptr<Pimpl> pimpl;
};

}
