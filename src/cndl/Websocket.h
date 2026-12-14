// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include "ProtocolHandler.h"
#include "ConnectionHandler.h"
#include "Request.h"

#include <simplyfile/Timer.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <string_view>
#include <variant>

namespace cndl {

struct WebsocketHandler;

// Subprotocols (Sec-WebSocket-Protocol) are not supported: the upgrade response never names one, and browsers refuse a
// connection for which the client asked for one (e.g. new WebSocket(url, "mqtt")).
struct Websocket : ProtocolHandler {
    using ByteView = ProtocolHandler::ByteView;
    using ByteBuf  = ProtocolHandler::ByteBuf;
    using ProtocolChange = ProtocolHandler::ProtocolChange;
    using ConsumeResult  = ProtocolHandler::ConsumeResult;
    using AfterSentCB    = ConnectionHandler::AfterSentCB;

    using TextMessage = std::string_view;
    using BinMessage  = std::basic_string_view<std::byte>;
    using AnyMessage  = std::variant<TextMessage, BinMessage>;

    enum class OpCode : std::uint8_t {
        continuation = 0x00,
        text         = 0x01,
        binary       = 0x02,
        close        = 0x08,
        ping         = 0x09,
        pong         = 0x0a,
    };
    enum class CloseCode : std::uint16_t {
        normal           = 1000,
        going_away       = 1001,
        protocol_error   = 1002,
        unacceptable     = 1003,
        invalid_data     = 1007,
        policy_violation = 1008,
        message_too_big  = 1009,
        unexpected_error = 1011
    };


    using ProtocolHandler::ProtocolHandler;

    virtual ~Websocket();

    // called from the IO loop
    ConsumeResult onDataReceived(ByteView received) override;
    void onPeerClose() override;
    void onException(std::exception_ptr exception) override;
    // keeps the method, resource, url and url arguments of the upgrade request, to tell the exception observer (see
    // Dispatcher::setExceptionObserver) what an exception belongs to
    void setUpgradeRequest(Request const& request);

    // called from the application
    //
    // Threading: send(), ping() and close() may be called from any thread until the handler's onClose(ws) has
    // returned; afterwards the Websocket may be destroyed at any time. onClose is called exactly once, before
    // destruction, and close() calls it synchronously. A safe pattern for using a Websocket from other threads: keep
    // the open Websockets in a container guarded by a mutex, send/close while holding that mutex, and remove the
    // Websocket under the same mutex in onClose (use a recursive mutex if close() is called while holding it).
    void send(AnyMessage message, AfterSentCB on_after_sent={});
    void ping(AnyMessage message, AfterSentCB on_after_sent={}); // max payload length is 125

    void close(CloseCode code=CloseCode::normal, AnyMessage reason=""); // max reason length is 123

    void setHandler(WebsocketHandler* new_handler) {
        handler = new_handler;
        handler_owner.reset();
    }
    // the Websocket keeps the handler alive until it is destroyed (handler callbacks may come in until then, e.g.
    // for data received after close()); call it from onOpen, before the Websocket is used from other threads
    void setHandler(std::shared_ptr<WebsocketHandler> new_handler) {
        handler = new_handler.get();
        handler_owner = std::move(new_handler);
    }
    WebsocketHandler* getHandler() {
        return handler;
    }

    // after close() or a peer hang up, sending is a no-op (on_after_sent is not called). Callbacks of frames sent before
    // but still queued then are not called either (they are only destroyed): none is started once onClose was called
    // on_after_sent may send the next frame (e.g. to stream with flow control). It may be called before send() returns,
    // but not from within another after-sent callback of this Websocket: then it is called after that one returned.
    // Callbacks that keep sending (a stream to a peer that keeps up) are called from the IO loop again and again, so
    // the data received meanwhile (also the close frame) is handled in between
    // opcode: text, binary or continuation (fragments of a message, fin=false but for the last one), ping or pong
    // (fin=true, at most 125 bytes); anything else throws std::invalid_argument (use close() for a close frame).
    // Fragments of one message must not be interleaved with other messages: when several threads send, the sender of
    // a fragmented message has to keep the others from sending until its last fragment (control frames may go between)
    void send(BinMessage message, OpCode opcode, bool fin=true, AfterSentCB on_after_sent={});

    /*
     * setup auto ping (a ping will be auto scheduled on the io handler of this socket's connection_handler)
     * ping_interval: how often to send a ping
     * timeout: how long to wait for the pong (from when the ping is queued) before considering this connection broken;
     *          then it is closed with "ping timeout" and ends after the close_timeout of the server's Limits, also if
     *          the peer does not read anymore. No new ping is sent while a pong is outstanding. As long as the peer
     *          keeps acknowledging output (e.g. it is receiving a large message, which the pong has to wait for), the
     *          timeout is extended
     * Both are capped at 10 years (milliseconds::max() may be used for "never")
     * Threading: only call it from the handler's onOpen, onMessage, onPing or onPong (they run on the connection's IO
     * thread, one at a time), never from other threads or from onClose (which may run on the thread calling close())
     */
    void setAutoPing(std::chrono::milliseconds ping_interval, std::chrono::milliseconds timeout);
private:
    void writeFrame(BinMessage message, OpCode opcode, bool fin, AfterSentCB on_after_sent);
    // the close frame, if not closed yet; returns whether this call closed
    bool sendClose(BinMessage payload);
    bool closeIfOpen(CloseCode code, AnyMessage reason); // close(), returns whether this call closed
    ConsumeResult parseFrames(ByteView received, std::size_t& consumed);
    void notifyClose() noexcept; // calls handler->onClose, exceptions go to the observer
    void reportException(std::exception_ptr exception) noexcept;
    Request upgrade_request;

    // set once the socket is closed (by us or the peer), onClose was called. Shared with the after-sent callbacks of
    // queued frames, which may be due when the Websocket is gone already
    std::shared_ptr<std::atomic<bool>> const closed = std::make_shared<std::atomic<bool>>(false);
    // send() checks closed and queues its frame under it, close() sets closed under it: so no frame is queued after the
    // close frame. Never held while user code runs
    std::mutex send_mutex;

    // counts send()/close() calls in progress (possibly on other threads); the destructor waits for them.
    // No lock is held while user code (onClose, after-sent callbacks) runs
    std::mutex api_mutex;
    std::condition_variable api_cv;
    int api_calls{0};
    struct ApiCall {
        explicit ApiCall(Websocket& ws);
        ~ApiCall();
        Websocket& ws;
    };
    WebsocketHandler* handler{nullptr};
    std::shared_ptr<WebsocketHandler> handler_owner; // optional, see setHandler
    std::vector<std::byte> frag_buffer;
    OpCode cur_opcode{};
    bool in_fragmented_message{false}; // a text/binary frame without FIN was received, continuations follow

    struct PingTimers {
        simplyfile::Timer ping_timer{};
        simplyfile::Timer timeout_timer{};

        // the timer callbacks share ownership of this state, they must not touch the Websocket after it is gone:
        // owner is reset (under mutex) when auto ping is stopped or the Websocket is destroyed
        Websocket* owner{nullptr};
        simplyfile::Epoll* loop{nullptr};
        bool awaiting_pong{false}; // a ping was sent and its timeout runs; no further ping until the pong arrives
        std::atomic<bool> stopped{false}; // stop requested while a callback ran: the callback finishes the stop
        std::recursive_mutex mutex{}; // recursive: a timer callback holding it may call close(), which stops auto ping

        PingTimers() {}
    };
    std::shared_ptr<PingTimers> auto_ping;
    // timer callbacks that run, also of auto pings that were replaced without waiting (see stopAutoPing): ~Websocket
    // waits for them, they use the Websocket
    struct RunningCallbacks {
        std::mutex mutex;
        std::condition_variable cv;
        int count{0};
    };
    std::shared_ptr<RunningCallbacks> running_callbacks{std::make_shared<RunningCallbacks>()};
    // counts a timer callback, from its start (before it takes PingTimers::mutex) to its end
    struct CallbackScope {
        explicit CallbackScope(std::shared_ptr<RunningCallbacks> r);
        ~CallbackScope();
        std::shared_ptr<RunningCallbacks> running;
    };
    // wait: wait for a running timer callback. Not from application threads: the callback may be in onClose, waiting for
    // a lock the caller holds. Then the callback finishes the stop itself (the Websocket is alive: the caller uses it)
    void stopAutoPing(bool wait = true);
    static void finishStop(PingTimers& state);
    // in a timer callback, declared after its lock guard: finishes a stop that was requested while it ran
    struct StopFinisher {
        PingTimers& state;
        ~StopFinisher() {
            if (state.stopped) {
                finishStop(state);
            }
        }
    };
};

struct WebsocketHandler {
    using TextMessage = Websocket::TextMessage;
    using BinMessage  = Websocket::BinMessage;
    using AnyMessage  = Websocket::AnyMessage;
    virtual ~WebsocketHandler() = default;

    // to be implemented by the endpoint
    virtual void onMessage([[maybe_unused]] Websocket& ws, [[maybe_unused]] AnyMessage message) {};
    virtual void onClose([[maybe_unused]] Websocket& ws) {}

    // you have to implement an canOpen and onOpen methods that accepts the parameters passed from the URL:
    // (each a single public non-template member function; WSRoute refuses to compile otherwise)

    // bool canOpen(Request const&, urlargs...)
    // canOpen returns true if a socket directed to urlargs socket shall be accepted

    // called when the websocket connection is established 
    // void onOpen(Request const&, Websocket&, urlargs...)
    
    
    virtual void onPing(Websocket& ws, BinMessage message);
    virtual void onPong(Websocket& ws, BinMessage message);
};

}
