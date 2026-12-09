// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "Server.h"

#include "ConnectionHandler.h"

#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace cndl {

struct Server::Pimpl {
    Dispatcher dispatcher;

    std::list<simplyfile::ServerSocket> server_sockets;

    simplyfile::Epoll& m_epoll;

    mutable std::mutex limits_mutex; // the accept callback reads them on an IO thread
    Limits limits;

    // reserved file descriptor: when the process runs out of fds, it is released to accept and drop the pending
    // connection; otherwise that connection stays in the backlog and accepting is retried forever
    int spare_fd{::open("/dev/null", O_RDONLY | O_CLOEXEC)};

    Pimpl(simplyfile::Epoll& epoll) : m_epoll{epoll} {
    }

    ~Pimpl() {
        for (auto& ss : server_sockets) {
            m_epoll.rmFD(ss, true);
        }
        if (spare_fd >= 0) {
            ::close(spare_fd);
        }
    }

    void drop_pending_connection(simplyfile::ServerSocket const& ss) {
        if (spare_fd >= 0) {
            ::close(spare_fd);
        }
        if (int fd = ::accept(ss, nullptr, nullptr); fd >= 0) {
            ::close(fd);
        }
        spare_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    }

    void listen(simplyfile::Host const& host, int backlog) {
        auto& ss = server_sockets.emplace_back(host);
        ss.setFlags(O_NONBLOCK);
        m_epoll.addFD(ss, [this, &ss](int flags) {
            if (not (flags & EPOLLIN)) {
                // an error/hang up on the listening socket without pending connections: it is unusable
                m_epoll.rmFD(ss, false);
                return;
            }
            while (true) {
                auto client = [&]() -> std::optional<simplyfile::ClientSocket> {
                    try {
                        return ss.accept();
                    } catch (std::runtime_error const&) {
                        return std::nullopt; // e.g. EMFILE/ENFILE: out of file descriptors
                    }
                }();
                if (not client) {
                    drop_pending_connection(ss);
                    break; // rearm below, so remaining connections are retried
                }
                if (not client->valid()) {
                    break;
                }
                try {
                    client->setFlags(O_NONBLOCK);

                    int fd = *client;
                    auto connection_limits = [&] {
                        std::lock_guard lock{limits_mutex};
                        return limits;
                    }();
                    m_epoll.addFD(fd, ConnectionHandler{std::move(*client), m_epoll, dispatcher, connection_limits}, EPOLLIN|EPOLLHUP|EPOLLONESHOT, "cndl::io");
                } catch (std::exception const&) {
                    // e.g. no fd left for the connection's timer: drop this connection (its socket is closed when
                    // the client/handler goes out of scope), but never leave the listening socket disarmed
                    continue;
                }
            }
            m_epoll.modFD(ss, EPOLLIN|EPOLLONESHOT);
        }, EPOLLIN|EPOLLONESHOT, "cndl::accept");
        ss.listen(backlog);
    }
};


Server::Server(simplyfile::Epoll& epoll) : pimpl{std::make_unique<Pimpl>(epoll)} {
}

Server::Server(simplyfile::Host const& host, simplyfile::Epoll& epoll, int backlog) : pimpl{std::make_unique<Pimpl>(epoll)} {
    pimpl->listen(host, backlog);
}

Server::~Server() = default;

Server::Server(Server&& rhs) noexcept  : pimpl{std::move(rhs.pimpl)} {}
Server& Server::operator=(Server&& rhs) noexcept {
    std::swap(this->pimpl, rhs.pimpl);
    return *this;
}

Dispatcher& Server::getDispatcher() {
    return pimpl->dispatcher;
}

void Server::setLimits(Limits const& limits) {
    using namespace std::chrono_literals;
    if (limits.max_header_size == 0 or limits.max_read_per_event == 0 or limits.max_queued_output == 0
        or limits.idle_timeout <= 0ms or limits.request_timeout <= 0ms or limits.close_timeout <= 0ms) {
        throw std::invalid_argument("limits and timeouts must be positive");
    }
    std::lock_guard lock{pimpl->limits_mutex};
    pimpl->limits = limits;
}

Limits Server::getLimits() const {
    std::lock_guard lock{pimpl->limits_mutex};
    return pimpl->limits;
}

void Server::listen(simplyfile::Host const& host, int backlog) {
    pimpl->listen(host, backlog);
}

simplyfile::Epoll& Server::getEpoll() {
    return pimpl->m_epoll;
}


Server& Server::getGlobalServer() {
    static simplyfile::Epoll epoll;
    static Server global_instance{epoll};
    return global_instance;
}



}
