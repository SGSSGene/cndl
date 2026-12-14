// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "Server.h"

#include "ConnectionHandler.h"

#include <simplyfile/Timer.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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
    std::mutex spare_mutex; // several listening sockets may run out of fds at the same time
    int spare_fd{::open("/dev/null", O_RDONLY | O_CLOEXEC)};

    // when no fd can be freed to drop a pending connection (or the kernel is out of memory), the listening socket is
    // not rearmed (it would report the pending connection right away, again and again), but by this timer a little
    // later. Created up front: there may be no fd left when it is needed
    simplyfile::Timer accept_retry_timer;
    std::mutex paused_mutex;
    std::vector<simplyfile::ServerSocket*> paused; // guarded by paused_mutex

    Pimpl(simplyfile::Epoll& epoll) : m_epoll{epoll} {
        m_epoll.addFD(accept_retry_timer, [this](int) {
            accept_retry_timer.getElapsed();
            std::vector<simplyfile::ServerSocket*> to_resume;
            {
                std::lock_guard lock{paused_mutex};
                to_resume.swap(paused);
            }
            for (auto* ss : to_resume) {
                m_epoll.modFD(*ss, EPOLLIN|EPOLLONESHOT);
            }
        }, EPOLLIN|EPOLLET, "cndl::accept_retry");
    }

    ~Pimpl() {
        m_epoll.rmFD(accept_retry_timer, true); // first: it rearms the listening sockets
        for (auto& ss : server_sockets) {
            m_epoll.rmFD(ss, true);
        }
        if (spare_fd >= 0) {
            ::close(spare_fd);
        }
    }

    // out of fds: frees the spare fd to accept and drop one pending connection. Returns false if there is no spare
    // fd (it could not be reopened yet), then nothing was dropped
    bool drop_pending_connection(simplyfile::ServerSocket const& ss) {
        std::lock_guard lock{spare_mutex};
        if (spare_fd < 0) {
            spare_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC); // fds may have been freed meanwhile
        }
        if (spare_fd < 0) {
            return false;
        }
        ::close(spare_fd);
        if (int fd = ::accept4(ss, nullptr, nullptr, SOCK_CLOEXEC); fd >= 0) {
            ::close(fd);
        }
        spare_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        return true;
    }

    void pause_accepting(simplyfile::ServerSocket& ss) {
        {
            std::lock_guard lock{paused_mutex};
            paused.push_back(&ss);
        }
        accept_retry_timer.reset(std::chrono::milliseconds{100}, true);
    }

    void listen(simplyfile::Host const& host, int backlog) {
        auto& ss = server_sockets.emplace_back(host);
        ss.setFlags(O_NONBLOCK);
        // before it is added to the IO loop: a socket that does not listen yet reports a hang up, and an IO thread
        // that is already running would take it for broken and remove it
        ss.listen(backlog);
        m_epoll.addFD(ss, [this, &ss, host](int flags) {
            if (not (flags & EPOLLIN)) {
                // an error/hang up on the listening socket without pending connections: it is unusable
                m_epoll.rmFD(ss, false);
                return;
            }
            while (true) {
                auto peer = host;
                peer.sockaddrLen = sizeof(peer.sockaddr);
                int client_fd = ::accept4(ss, reinterpret_cast<sockaddr*>(&peer.sockaddr), &peer.sockaddrLen, SOCK_CLOEXEC);
                if (client_fd < 0) {
                    int const err = errno;
                    if (err == EAGAIN or err == EWOULDBLOCK) {
                        break; // all pending connections are accepted
                    }
                    if (err == EMFILE or err == ENFILE) {
                        // out of file descriptors: the pending connection is dropped, else it would be reported
                        // again right away
                        if (drop_pending_connection(ss)) {
                            break; // rearm below, so remaining connections are retried
                        }
                        pause_accepting(ss);
                        return;
                    }
                    if (err == ENOBUFS or err == ENOMEM) {
                        pause_accepting(ss); // out of memory: retry later
                        return;
                    }
                    if (err == EBADF or err == EINVAL or err == ENOTSOCK or err == EFAULT) {
                        m_epoll.rmFD(ss, false); // the listening socket is unusable
                        return;
                    }
                    // EINTR, ECONNABORTED, EPERM (firewall), EPROTO and the network errors accept passes on: they
                    // only concern this connection (which is gone), go on with the next one
                    continue;
                }
                std::optional<simplyfile::ClientSocket> client{std::in_place, client_fd, peer};
                try {
                    client->setFlags(O_NONBLOCK);
                    // each response and websocket frame is written at once, nothing is gained by waiting for more:
                    // Nagle's algorithm would hold a small one back until the peer's (delayed) ACK for the previous.
                    // Best effort, e.g. unix sockets have no such option
                    int const on = 1;
                    ::setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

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
    if (limits.max_header_size == 0 or limits.max_url_size == 0 or limits.max_read_per_event == 0 or limits.max_queued_output == 0
        or limits.idle_timeout <= 0ms or limits.request_timeout <= 0ms or limits.close_timeout <= 0ms) {
        throw std::invalid_argument("limits and timeouts must be positive");
    }
    // "no timeout" (e.g. milliseconds::max()) would overflow when converted to the finer units of the timers
    constexpr std::chrono::milliseconds longest = std::chrono::years{10};
    auto clamped = limits;
    clamped.idle_timeout    = std::min(clamped.idle_timeout, longest);
    clamped.request_timeout = std::min(clamped.request_timeout, longest);
    clamped.close_timeout   = std::min(clamped.close_timeout, longest);
    std::lock_guard lock{pimpl->limits_mutex};
    pimpl->limits = clamped;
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
    // never destroyed (intentionally leaked): at process exit, destroying the epoll would tear down the connections
    // that are still open, calling onClose on websocket handlers that may already be destroyed, while IO threads may
    // still be working on it. The OS closes the sockets instead
    static auto* epoll           = new simplyfile::Epoll;
    static auto* global_instance = new Server{*epoll};
    return *global_instance;
}



}
