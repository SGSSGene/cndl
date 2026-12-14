// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "ConnectionHandler.h"

#include "HttpProtocol.h"
#include "ProtocolHandler.h"

#include <simplyfile/Timer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <utility>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <sys/epoll.h>
#include <sys/socket.h>

namespace cndl {
namespace {
// with 'deferred_cb', the after-sent callback is moved there instead of being called
bool flush_job(ConnectionHandler::TransmitJob &job, ConnectionHandler::ClientSocket const& con, ConnectionHandler::AfterSentCB* deferred_cb = nullptr) {
    auto& [out_buf, bytes_sent, cb] = job;
    while (bytes_sent < out_buf.size()) {
        auto w = ::send(con, out_buf.data()+bytes_sent, out_buf.size()-bytes_sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EWOULDBLOCK || errno == EAGAIN) {
                return false;
            }
            // the connection is broken: drop the data, the error is reported by epoll (EPOLLERR/EPOLLHUP)
            bytes_sent = out_buf.size();
            return true;
        }
        if (w == 0) {
            return false;
        }
        bytes_sent += w;
    }
    if (deferred_cb) {
        *deferred_cb = std::move(cb);
    } else if (cb) {
        cb();
    }
    return true;
}

// closes http connections that make no progress: idle keep-alive connections and clients that send their
// request too slowly (slowloris). Shared with the timer's epoll callback, so it outlives the connection if needed
// Also used as the grace period after a shutdown (max ticks of 1: closed at the first tick).
struct IdleGuard {
    IdleGuard(std::chrono::nanoseconds tick, int i_max_idle_ticks, int i_max_ticks_without_reply, bool i_grace_period)
      : max_idle_ticks{i_max_idle_ticks}
      , max_ticks_without_reply{i_max_ticks_without_reply}
      , grace_period{i_grace_period}
      , timer{tick}
    {}

    int const max_idle_ticks;          // closed after this many ticks without any traffic
    int const max_ticks_without_reply; // or after this many ticks without sending anything back (slow requests)
    bool const grace_period;           // started by shutdown(), not an http timeout

    std::mutex mutex;
    int fd{-1}; // the connection's socket; -1 once the connection is closing (its fd number may be reused)
    simplyfile::Timer timer;
    simplyfile::Epoll* epoll{nullptr};
    std::atomic<bool> received{false}; // since the last tick
    std::atomic<bool> sent{false};     // since the last tick
    // received data is being processed, e.g. by a route handler: the client is not to blame if that takes long, the
    // http timeouts are suspended (a grace period is not)
    std::atomic<bool> processing{false};
    int idle_ticks{0};
    int ticks_without_reply{0};
    // also count a shrinking send buffer as sending: epoll reports writability only once much of it is free, which
    // may take a slow (but reading) peer longer than a tick. Set before the timer is added
    bool watch_send_buffer{false};
    int last_unsent{-1};

    void onTick() {
        std::unique_lock lock{mutex};
        timer.getElapsed(); // clear the timer
        if (fd < 0) {
            // the connection is gone without removing this timer (e.g. it was destroyed before it was added to the
            // IO loop): remove it now; not under the mutex, rmFD must not wait for anything holding it
            lock.unlock();
            epoll->rmFD(timer, false);
            return;
        }
        if (processing and not grace_period) {
            return;
        }
        bool r = received.exchange(false);
        bool s = sent.exchange(false);
        if (int unsent{}; watch_send_buffer and ::ioctl(fd, SIOCOUTQ, &unsent) == 0) {
            s = unsent < std::exchange(last_unsent, unsent) or s;
        }
        idle_ticks          = (r or s) ? 0 : idle_ticks + 1;
        ticks_without_reply = s ? 0 : ticks_without_reply + 1;
        if (idle_ticks >= max_idle_ticks or ticks_without_reply >= max_ticks_without_reply) {
            // do not close the connection from here, it might be in use by another thread: the shutdown makes
            // epoll report a hang up, and the connection closes itself from its own callback
            ::shutdown(fd, SHUT_RDWR);
        }
    }
};
}

struct ConnectionHandler::Pimpl {
    ClientSocket con;
    Epoll& epoll;
    Dispatcher& dispatcher;
    Limits const limits;

    ByteBuf in_buf;
    std::vector<TransmitJob> transmit_jobs;
    std::recursive_mutex transmit_job_mutex;

    std::unique_ptr<ProtocolHandler> protocol{};

    std::atomic<size_t> outBufferSize{0};
    // for tookOutput(): everything ever passed to write(), and how much of it the peer had acknowledged at the last
    // call. Guarded by transmit_job_mutex
    std::uint64_t total_written{0};
    std::uint64_t last_acknowledged{0};

    // set once no more input is read: the peer shut down its sending side (EOF), or there is no protocol to pass
    // data to anymore. Then EPOLLIN is not armed, it would report the EOF over and over while output is flushed
    std::atomic<bool> input_done{false};

    // only used by handleEvent (which never runs concurrently, see operator())
    bool input_stalled{false}; // in_buf holds input the protocol did not process because of back-pressure
    bool peer_eof{false};      // the peer shut down its sending side
    // lingering close: everything was sent and the sending side is shut down; input is read and discarded until the
    // peer closes too (or the grace period ends). Closing right away with unread input (e.g. the rest of an upload
    // refused with 413) would make the kernel reset the connection, and the peer could lose the response
    std::atomic<bool> lingering{false};

    int armFlags(bool want_out) const {
        // no EPOLLRDHUP: a peer that only shut down its sending side still gets its responses, see the EOF handling
        int flags = EPOLLHUP|EPOLLONESHOT;
        if (lingering) {
            return flags|EPOLLIN; // nothing is sent anymore, only input is drained
        }
        // back-pressure: stop reading (and thus producing responses) while too much output is queued, e.g. for a
        // client that pipelines requests but never reads; reading resumes once the output has drained below it
        if (not input_done and outBufferSize < limits.max_queued_output) {
            flags |= EPOLLIN;
        }
        if (want_out) {
            flags |= EPOLLOUT;
        }
        return flags;
    }

    // only while the connection speaks http (websockets are long lived, and may use auto ping instead)
    std::atomic<std::shared_ptr<IdleGuard>> idle_guard;

    Pimpl(ClientSocket i_con, Epoll& i_epoll, Dispatcher& i_dispatcher, Limits const& i_limits, ConnectionHandler* i_handler)
      : con{std::move(i_con)}
      , epoll{i_epoll}
      , dispatcher{i_dispatcher}
      , limits{i_limits}
      , protocol{std::make_unique<HttpProtocol>(i_handler)}
    {
        // http: closed after idle_timeout without any traffic, or after request_timeout without sending anything back;
        // checked every idle_timeout/2 (with the defaults: after 60-90s, or after 5-5.5min)
        auto tick = std::max(limits.idle_timeout / 2, std::chrono::milliseconds{1});
        auto ticks = [&](std::chrono::milliseconds timeout) {
            auto const count = (timeout + tick - std::chrono::milliseconds{1}) / tick; // may not fit into an int
            return static_cast<int>(std::clamp<decltype(count)>(count, 1, std::numeric_limits<int>::max()));
        };
        // watching the send buffer: else a slowly but steadily read response would count as no traffic
        startIdleGuard(tick, ticks(limits.idle_timeout), ticks(limits.request_timeout), false, true);
    }

    void startIdleGuard(std::chrono::nanoseconds tick, int max_idle_ticks, int max_ticks_without_reply, bool grace_period,
                        bool watch_send_buffer = false) {
        auto guard = std::make_shared<IdleGuard>(tick, max_idle_ticks, max_ticks_without_reply, grace_period);
        guard->watch_send_buffer = watch_send_buffer;
        guard->fd = con;
        guard->epoll = &epoll;
        epoll.addFD(guard->timer, [guard](int) { guard->onTick(); }, EPOLLIN|EPOLLET, "cndl::idle");
        idle_guard = std::move(guard);
    }

    ~Pimpl() {
        // first: ~Websocket waits for send()/close() calls still running on other threads, which use the other members
        // (write(): transmit queue, outBufferSize, idle_guard, ...); they must not be destroyed yet
        protocol.reset();
        // normally already done by close(); never shut down a socket number that might get reused
        if (auto guard = idle_guard.exchange(nullptr)) {
            std::lock_guard lock{guard->mutex};
            guard->fd = -1;
        }
    }

    void stopIdleGuard() {
        retireIdleGuard(idle_guard.exchange(nullptr));
    }

    // on upgrade: the http timeouts end, but a grace period started by shutdown() (e.g. close() in onOpen) stays
    void stopHttpIdleGuard() {
        auto guard = idle_guard.load();
        if (guard and not guard->grace_period and idle_guard.compare_exchange_strong(guard, nullptr)) {
            retireIdleGuard(std::move(guard));
        }
    }

    void retireIdleGuard(std::shared_ptr<IdleGuard> guard) {
        if (guard) {
            {
                std::lock_guard lock{guard->mutex};
                guard->fd = -1;
            }
            epoll.rmFD(guard->timer, false); // a running tick keeps guard alive
        }
    }

    void markActivity(std::atomic<bool> IdleGuard::* what) {
        if (auto guard = idle_guard.load()) {
            (*guard).*what = true;
        }
    }

    void write(ByteBuf out_buf, AfterSentCB on_after_sent) {
        markActivity(&IdleGuard::sent);
        auto const size = out_buf.size();
        auto job = TransmitJob(std::move(out_buf), 0U, std::move(on_after_sent));
        auto after_sent = AfterSentCB{};
        {
            std::lock_guard lock{transmit_job_mutex};
            if (not con.valid()) {
                // already closed (e.g. the peer hung up while another thread was sending): drop the data
                return;
            }
            total_written += size;
            if (not transmit_jobs.empty() || not flush_job(job, con, &after_sent)) {
                // update buffer size
                auto const& [out_buf, bytes_sent, cb] = job;
                outBufferSize += out_buf.size() - bytes_sent;

                // queue job
                transmit_jobs.emplace_back(std::move(job));
                // send when the socket is ready
                epoll.modFD(con, armFlags(true));
                return;
            }
        }
        // sent right away: call the callback without the lock and as the very last thing, it may close the
        // connection and thereby destroy this object (e.g. Websocket::close called from the auto ping timer)
        if (after_sent) {
            after_sent();
        }
    }

    // The callbacks of one connection must never run concurrently. But the connection is re-armed while its callback
    // runs: by write() (EPOLLOUT for queued output, also from other threads) and at the end of handleEvent. Then epoll
    // may deliver the next event to another IO thread before the running callback has returned. That thread only
    // records the event, and the running callback handles it before it returns.
    std::mutex event_mutex;
    bool handling_events{false}; // guarded by event_mutex
    int pending_events{0};       // guarded by event_mutex

    void operator()(int flags) {
        {
            std::lock_guard lock{event_mutex};
            if (handling_events) {
                pending_events |= flags;
                return;
            }
            handling_events = true;
        }
        auto finish = [&] {
            handling_events = false;
            pending_events  = 0;
        };
        try {
            while (true) {
                if (con.valid()) {
                    handleEvent(flags);
                }
                std::lock_guard lock{event_mutex};
                if (pending_events == 0 or not con.valid()) {
                    finish();
                    return;
                }
                flags = std::exchange(pending_events, 0);
            }
        } catch (...) {
            // e.g. an after-sent callback threw, or out of memory: the state of the connection is unknown, close it.
            // Not rethrown: it would end the caller's epoll.work(), and the connection (ONESHOT, not rearmed) would
            // leak
            try {
                if (con.valid()) {
                    if (protocol) {
                        protocol->onException(std::current_exception());
                        protocol->onPeerClose(); // like a hang up: a websocket's onClose is called
                    }
                    close(false);
                }
            } catch (...) {
            }
            std::lock_guard lock{event_mutex};
            finish();
        }
    }

    // websockets are long lived and have no timeout (unless they use auto ping): let TCP detect a peer that is gone
    // (dead after about 1.5 * idle_timeout without any answer). A peer that is alive but does not read is only
    // detected by auto ping
    void enableKeepalive() {
        int const idle     = std::max(1, static_cast<int>(limits.idle_timeout / std::chrono::seconds{1}));
        int const interval = std::max(1, idle / 6);
        int const count    = 3;
        int const on       = 1;
        // best effort: without keepalive the connection still works
        ::setsockopt(con, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
        ::setsockopt(con, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        ::setsockopt(con, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
        ::setsockopt(con, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
    }

    // passes in_buf to the protocol
    void processInput(bool eof) {
        peer_eof = peer_eof or eof;
        auto const guard = idle_guard.load();
        if (guard) {
            guard->processing = true;
        }
        auto [consumed, prot_change] = [&]() -> ProtocolHandler::ConsumeResult {
            try {
                return protocol->onDataReceived(ProtocolHandler::ByteView{in_buf.data(), in_buf.size()});
            } catch (...) {
                // last resort (the protocols handle their own errors): an exception must not escape into the IO
                // loop, where the connection would never be rearmed; drop the connection after flushing
                return {in_buf.size(), ProtocolHandler::ProtocolChange{nullptr}};
            }
        }();
        if (guard) {
            guard->processing = false;
        }
        in_buf.erase(begin(in_buf), begin(in_buf)+consumed);
        // do not keep the memory of the largest request for the rest of the connection
        if (in_buf.capacity() > 64 * 1024 and in_buf.size() < in_buf.capacity() / 4) {
            in_buf.shrink_to_fit();
        }

        if (prot_change) {
            protocol = std::move(*prot_change);
            if (protocol) {
                stopHttpIdleGuard(); // upgraded (websocket): no http timeouts anymore
                enableKeepalive();
                if (not in_buf.empty()) {
                    // data received together with the upgrade request belongs to the new protocol: pass it on now,
                    // more input may never come (this call also handles the EOF and back-pressure)
                    processInput(false);
                    return;
                }
            }
        }
        // the protocol stops processing while too much output is queued; handleEvent passes the rest again once the
        // output drained
        input_stalled = protocol and not in_buf.empty() and outBufferSize >= limits.max_queued_output;
        if (peer_eof and protocol and not input_stalled) {
            // the peer shut down its sending side (e.g. shutdown(SHUT_WR) after its request): everything it sent
            // was handled above, the connection closes once the responses are flushed
            protocol->onPeerClose();
            protocol = nullptr;
        }
        if (peer_eof or not protocol) {
            input_done = true;
        }
    }

    void handleEvent(int flags) {
        if (flags & (EPOLLERR|EPOLLHUP)) {
            // broken or fully closed: nothing can be sent anymore
            if (protocol) {
                protocol->onPeerClose();
            }
            close(false);
            return;
        }
        bool want_out = false;
        bool eof = false;

        if (lingering) {
            if (flags & EPOLLIN) {
                std::array<std::byte, 4096> discard;
                for (std::size_t read_total = 0; read_total < limits.max_read_per_event;) {
                    auto r = ::recv(con, discard.data(), discard.size(), 0);
                    if (r < 0 and errno == EINTR) {
                        continue;
                    }
                    if (r == 0) {
                        close(false); // the peer closed too
                        return;
                    }
                    if (r < 0) {
                        break; // would block; errors are reported by epoll
                    }
                    read_total += r;
                }
            }
            epoll.modFD(con, armFlags(false));
            return;
        }

        if ((flags & EPOLLIN) and protocol and outBufferSize < limits.max_queued_output) {
            // limit how much is read per event; the remainder is picked up when epoll fires again
            for (std::size_t read_total = 0; read_total < limits.max_read_per_event;) {
                constexpr int read_size = 4096;
                auto head = in_buf.size();
                in_buf.resize(head+read_size);
                int r = ::recv(con, in_buf.data()+head, read_size, 0);
                if (r < 0 and errno == EINTR) {
                    in_buf.resize(head);
                    continue;
                }
                if (r <= 0) {
                    // would block, error or EOF; errors and hang ups are reported by epoll
                    in_buf.resize(head);
                    eof = r == 0;
                    break;
                }
                in_buf.resize(head+r);
                read_total += r;
                markActivity(&IdleGuard::received);
                if (r < read_size) {
                    break;
                }
            }
            processInput(eof);
        }

        if (flags & EPOLLOUT) {
            // after-sent callbacks are called without the transmit lock (they may take other locks, e.g. the auto ping
            // state, which are held by threads waiting for the transmit lock)
            std::vector<AfterSentCB> after_sent;
            std::unique_lock lock{transmit_job_mutex};
            bool sent_something = false;
            while (not transmit_jobs.empty()) {
                auto job = transmit_jobs.begin();

                // update buffer size and flush
                auto to_send = std::get<0>(*job).size() - std::get<1>(*job);
                AfterSentCB cb;
                bool job_sent = flush_job(*job, con, &cb);
                if (cb) {
                    after_sent.emplace_back(std::move(cb));
                }
                auto remaining = std::get<0>(*job).size() - std::get<1>(*job);

                outBufferSize -= to_send - remaining;
                if (to_send != remaining) {
                    markActivity(&IdleGuard::sent);
                }

                sent_something |= job_sent;
                if (not job_sent) {
                    break;
                }
                transmit_jobs.erase(job);
            }
            lock.unlock();
            for (auto& cb : after_sent) {
                cb();
            }
        }

        if (input_stalled and protocol and outBufferSize < limits.max_queued_output) {
            // the output drained: process the input that was held back, without waiting for new input
            processInput(false);
        }

        {
            // rearmed under the lock, like write() does: else a write() from another thread could queue output and
            // arm EPOLLOUT after the check below, and the rearming here would overwrite it (the output would stall)
            std::lock_guard lock{transmit_job_mutex};
            if (not transmit_jobs.empty()) {
                want_out = true;
            } else if (not protocol and con.valid()) {
                // everything has been flushed and there is no protocol to pass data to (anymore): we are done
                // (the protocol could also have changed during the handling of a callback)
                if (peer_eof) {
                    close(false); // all input was read, nothing can be reset
                } else {
                    lingering = true;
                    shutdown(limits.close_timeout); // the grace period bounds the lingering
                }
            }

            if (con.valid()) {
                // up to here con might have been closed (and thus deregistered from epoll)
                // we only need to rearm the epoll handle if the connection is still open
                epoll.modFD(con, armFlags(want_out));
            }
        }
    }

    void close(bool blocking) {
        // removing the connection from epoll may destroy this object (when not called from within the
        // connection's own epoll callback, e.g. from a timer): keep the socket in a local until it is closed
        auto socket = [&] {
            std::lock_guard lock{transmit_job_mutex}; // write() and shutdown() use con under this lock
            return std::move(con);
        }();
        // after con is gone: shutdown() can not start a new guard anymore (it does so under the transmit lock)
        stopIdleGuard();
        epoll.rmFD(socket, blocking);
        socket.close();
    }

    void shutdown(std::chrono::milliseconds grace) {
        std::lock_guard lock{transmit_job_mutex};
        if (not con.valid()) {
            return;
        }
        // only the sending side: the peer can still answer (e.g. with its close frame), which is read as usual. The
        // connection closes when the peer closes too, or when the guard shuts the socket down at its first tick
        ::shutdown(con, SHUT_WR);
        replaceIdleGuard(grace, false);
    }

    bool tookOutput() {
        std::lock_guard lock{transmit_job_mutex};
        int unacknowledged{}; // in the kernel: not sent yet, or sent but not acknowledged
        if (not con.valid() or ::ioctl(con, SIOCOUTQ, &unacknowledged) != 0) {
            return false;
        }
        std::uint64_t const acknowledged = total_written - outBufferSize - unacknowledged;
        return acknowledged > std::exchange(last_acknowledged, acknowledged);
    }

    void post(AfterSentCB cb) {
        std::lock_guard lock{transmit_job_mutex};
        if (not con.valid()) {
            return;
        }
        // a job without data, queued behind the others: the callback is due when it is flushed, from the IO event
        transmit_jobs.emplace_back(ByteBuf{}, 0U, std::move(cb));
        epoll.modFD(con, armFlags(true));
    }

    void closeIfStalled(std::chrono::milliseconds timeout) {
        std::lock_guard lock{transmit_job_mutex};
        if (con.valid()) {
            replaceIdleGuard(timeout, true);
        }
    }

    // shuts the socket down at the first tick without anything sent; the caller holds transmit_job_mutex
    void replaceIdleGuard(std::chrono::milliseconds tick, bool watch_send_buffer) {
        stopIdleGuard();
        try {
            startIdleGuard(tick, 1, 1, true, watch_send_buffer);
        } catch (...) {
            // no timer (e.g. out of fds): do not wait for the peer. But not while output still has to be sent (for
            // closeIfStalled, which watches the send buffer): it would be lost; shutdown() follows once it was sent
            if (not watch_send_buffer) {
                ::shutdown(con, SHUT_RDWR);
            }
        }
    }

    size_t getOutBufferSize() const {
        return outBufferSize;
    }

    Dispatcher& getDispatcher() {
        return dispatcher;
    }

    Epoll& getIOLoop() {
        return epoll;
    }
};

void ConnectionHandler::write(ByteBuf out_buf, AfterSentCB on_after_sent) {
    pimpl->write(std::move(out_buf), std::move(on_after_sent));
}

void ConnectionHandler::close(bool blocking) {
    pimpl->close(blocking);
}

void ConnectionHandler::shutdown(std::chrono::milliseconds grace) {
    pimpl->shutdown(grace);
}

bool ConnectionHandler::tookOutput() {
    return pimpl->tookOutput();
}

void ConnectionHandler::post(AfterSentCB cb) {
    pimpl->post(std::move(cb));
}

void ConnectionHandler::closeIfStalled(std::chrono::milliseconds timeout) {
    pimpl->closeIfStalled(timeout);
}

size_t ConnectionHandler::getOutBufferSize() const {
    return pimpl->getOutBufferSize();
}


Dispatcher& ConnectionHandler::getDispatcher() {
    return pimpl->getDispatcher();
}

ConnectionHandler::Epoll& ConnectionHandler::getIOLoop() {
    return pimpl->getIOLoop();
}

void ConnectionHandler::operator()(int flags) {
    (*pimpl)(flags);
}

ConnectionHandler::ConnectionHandler(ClientSocket cs, Epoll& load_balancer, Dispatcher& dispatcher, Limits const& limits)
  : pimpl{std::make_unique<Pimpl>(std::move(cs), load_balancer, dispatcher, limits, this)}
{}

Limits const& ConnectionHandler::getLimits() const {
    return pimpl->limits;
}

ConnectionHandler::ConnectionHandler(ConnectionHandler&& rhs) noexcept
  : pimpl{std::move(rhs.pimpl)}
{
    // rhs may itself be moved-from (empty pimpl)
    if (pimpl and pimpl->protocol) {
        pimpl->protocol->setConnectionHandler(this);
    }
}

ConnectionHandler& ConnectionHandler::operator=(ConnectionHandler&& rhs) noexcept {
    std::swap(this->pimpl, rhs.pimpl);
    // either side may be empty; both protocols must point to their new owner
    if (pimpl and pimpl->protocol) {
        pimpl->protocol->setConnectionHandler(this);
    }
    if (rhs.pimpl and rhs.pimpl->protocol) {
        rhs.pimpl->protocol->setConnectionHandler(&rhs);
    }
    return *this;
}
ConnectionHandler::~ConnectionHandler()
{}

}
