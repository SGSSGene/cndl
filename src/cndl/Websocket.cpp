// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "Websocket.h"

#include "ConnectionHandler.h"
#include "Dispatcher.h"
#include "overloaded.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <stdexcept>

namespace cndl {

namespace {

// text messages must be valid UTF-8 (RFC 6455, 8.1): no overlong encodings, surrogates or code points > U+10FFFF
bool is_valid_utf8(std::basic_string_view<std::byte> s) {
    std::size_t i{0};
    while (i < s.size()) {
        auto c = std::to_integer<std::uint32_t>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t len{};
        std::uint32_t cp{};
        if      ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else { return false; }
        if (i + len > s.size()) {
            return false;
        }
        for (std::size_t k{1}; k < len; ++k) {
            auto cc = std::to_integer<std::uint32_t>(s[i+k]);
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((len == 2 and cp < 0x80) or (len == 3 and cp < 0x800) or (len == 4 and cp < 0x10000)
            or cp > 0x10FFFF or (cp >= 0xD800 and cp <= 0xDFFF)) {
            return false;
        }
        i += len;
    }
    return true;
}

// out[i] = in[i] ^ key[i % 4] (RFC 6455, 5.3), 8 bytes at a time. The key repeated twice is the same bytes, whatever the
// byte order, and 8 is a multiple of 4: the key does not have to be rotated
void unmask(std::byte* out, std::byte const* in, std::size_t size, std::byte const* key) {
    std::uint64_t key8{};
    std::memcpy(&key8, key, 4);
    std::memcpy(reinterpret_cast<char*>(&key8) + 4, key, 4);
    std::size_t i{0};
    for (; i + 8 <= size; i += 8) {
        std::uint64_t word;
        std::memcpy(&word, in + i, 8);
        word ^= key8;
        std::memcpy(out + i, &word, 8);
    }
    for (; i < size; ++i) {
        out[i] = in[i] ^ key[i % 4];
    }
}

// a websocket whose after-sent callback is running on this thread
struct RunningCallback {
    Websocket const* ws;
    RunningCallback* outer;
    std::deque<Websocket::AfterSentCB> nested{}; // to be called after the running one returned
};
thread_local RunningCallback* running_callback{nullptr};

// send() calls the callback right away if the frame was sent at once. A callback that sends the next frame would thus
// call the next callback from within itself, and so on until the stack overflows: while a callback of a websocket runs,
// further ones of that websocket are only queued, and called one after another once it returned.
// If that goes on (callbacks that send the next frame to a peer that keeps up never end), the IO thread would never
// get back to the connection's input: after some, the rest is called from the connection's next IO event.
// None is called once the websocket is closed (it may be destroyed then: ws only identifies it, and is not used; ch
// outlives it)
constexpr int max_callbacks_in_a_row = 64;
void call_after_sent(Websocket const* ws, ConnectionHandler* ch, std::shared_ptr<std::atomic<bool>> const& closed,
                     Websocket::AfterSentCB cb) {
    if (*closed) {
        return;
    }
    for (auto* running = running_callback; running; running = running->outer) {
        if (running->ws == ws) {
            running->nested.push_back(std::move(cb));
            return;
        }
    }
    struct Frame : RunningCallback {
        ~Frame() { running_callback = outer; }
    } frame{{ws, running_callback}};
    running_callback = &frame;
    cb();
    int calls{1};
    while (not frame.nested.empty()) {
        auto next = std::move(frame.nested.front());
        frame.nested.pop_front();
        if (*closed) {
            continue;
        }
        if (++calls <= max_callbacks_in_a_row) {
            next();
        } else {
            ch->post([ws, ch, closed, next = std::move(next)]() mutable {
                call_after_sent(ws, ch, closed, std::move(next));
            });
        }
    }
}
}

constexpr std::byte operator""_b(unsigned long long v){
    return std::byte(v);
}


Websocket::ConsumeResult Websocket::onDataReceived(ByteView bv) {
    std::size_t consumed = 0;
    try {
        return parseFrames(bv, consumed);
    } catch (...) {
        // an exception from a handler callback must not escape into the IO loop (the connection would never be
        // rearmed): the frame that caused it is consumed, end the connection with "internal error"
        reportException(std::current_exception());
        close(CloseCode::unexpected_error, "internal error");
        return Websocket::ConsumeResult{consumed, ProtocolChange{nullptr}};
    }
}

Websocket::ConsumeResult Websocket::parseFrames(ByteView bv, std::size_t& consumed) {
    while (true) {
        // back-pressure, like http: handle no more of the frames already received while too much output is queued; the
        // connection passes the rest again once it drained. Not once closed: nothing is queued anymore then
        if (not *closed and connection_handler->getOutBufferSize() >= connection_handler->getLimits().max_queued_output) {
            break;
        }
        if (bv.size() < 2) { // the first two bytes are enough to validate the frame header, the rest is checked below
            break;
        }

        // read the header
        bool mask = 0_b != (bv[1] & 0x80_b);
        if (not mask) {
            close(CloseCode::protocol_error, "received unmasked message");
            return Websocket::ConsumeResult{consumed, ProtocolChange{nullptr}};
        }

        bool fin = 0_b != (bv[0] & 0x80_b);
        auto opcode = static_cast<OpCode>(bv[0] & 0x0f_b);
        std::uint64_t payload_len = std::to_integer<int>(bv[1] & 0x7f_b);

        // validate the frame header (RFC 6455, 5.2 - 5.5)
        auto protocol_error = [&](char const* reason) {
            close(CloseCode::protocol_error, reason);
            return Websocket::ConsumeResult{consumed, ProtocolChange{nullptr}};
        };
        if ((bv[0] & 0x70_b) != 0_b) {
            return protocol_error("reserved bits set"); // no extensions are negotiated
        }
        bool const is_control = opcode == OpCode::close or opcode == OpCode::ping or opcode == OpCode::pong;
        bool const is_data    = opcode == OpCode::text or opcode == OpCode::binary;
        if (not is_control and not is_data and opcode != OpCode::continuation) {
            return protocol_error("unknown opcode");
        }
        if (is_control and (not fin or payload_len > 125)) {
            return protocol_error("invalid control frame");
        }
        if (opcode == OpCode::continuation and not in_fragmented_message) {
            return protocol_error("unexpected continuation frame");
        }
        if (is_data and in_fragmented_message) {
            return protocol_error("unterminated fragmented message");
        }

        // the frame header is 2 bytes + extended payload length (0, 2 or 8 bytes) + 4 bytes mask
        std::size_t header_len = 2 + (payload_len == 126 ? 2 : payload_len == 127 ? 8 : 0) + 4;
        if (bv.size() < header_len) {
            break; // header incomplete
        }

        bv = bv.substr(2);
        std::size_t cur_consumed = 2;
        if (payload_len == 126) {
            payload_len = (std::to_integer<std::uint64_t>(bv[0])<<8) | (std::to_integer<std::uint64_t>(bv[1])<<0);
            bv = bv.substr(2);
            cur_consumed += 2;
        } else if (payload_len == 127) {
            payload_len = 0;
            for (int i{0}; i < 8; ++i) {
                payload_len = payload_len << 8 | std::to_integer<std::uint64_t>(bv[i]);
            }
            bv = bv.substr(8);
            cur_consumed += 8;
        }

        std::uint64_t const max_message_size = connection_handler->getLimits().max_message_size;
        // control frames (also between fragments) are not part of a message, their size is limited above
        if (not is_control and (payload_len > max_message_size or frag_buffer.size() + payload_len > max_message_size)) {
            close(CloseCode::message_too_big, "message too big");
            return Websocket::ConsumeResult{consumed, ProtocolChange{nullptr}};
        }

        auto mask_key = bv.substr(0, 4);
        bv = bv.substr(4);
        cur_consumed += 4;

        if (bv.size() < payload_len) {
            break;
        }

        auto payload = bv.substr(0, payload_len);
        bv = bv.substr(payload_len);
        consumed += cur_consumed + payload_len;

        if (*closed and opcode != OpCode::close) {
            // closed (onClose was already called, e.g. by close() in onMessage): only the peer's close frame still
            // matters, everything else is dropped
            continue;
        }

        // unmask the payload
        ByteBuf unmasked{payload.size()};
        unmask(unmasked.data(), payload.data(), payload.size(), mask_key.data());

        auto invalid_text = [&](ByteBuf const& text) {
            if (is_valid_utf8({text.data(), text.size()})) {
                return false;
            }
            close(CloseCode::invalid_data, "invalid utf-8 in text message");
            return true;
        };

        if (not fin) {
            // control frames are never fragmented (checked above): this is a text, binary or continuation frame
            if (is_data) {
                // start of a fragmented message
                cur_opcode = opcode;
                in_fragmented_message = true;
            }
            std::copy(begin(unmasked), end(unmasked), std::back_inserter(frag_buffer));
        } else {
            if (opcode == OpCode::continuation) { // done reading fragmented message
                std::copy(begin(unmasked), end(unmasked), std::back_inserter(frag_buffer));
                in_fragmented_message = false;
                if (cur_opcode == OpCode::text) {
                    if (invalid_text(frag_buffer)) {
                        return Websocket::ConsumeResult{consumed, ProtocolChange{nullptr}};
                    }
                    handler->onMessage(*this, TextMessage{reinterpret_cast<char const*>(frag_buffer.data()), frag_buffer.size()});
                } else  {
                    handler->onMessage(*this, BinMessage{frag_buffer.data(), frag_buffer.size()});
                }
                frag_buffer = {}; // free the memory, too
            } else if (opcode ==  OpCode::text) {
                    if (invalid_text(unmasked)) {
                        return Websocket::ConsumeResult{consumed, ProtocolChange{nullptr}};
                    }
                    handler->onMessage(*this, TextMessage{reinterpret_cast<char const*>(unmasked.data()), unmasked.size()});
            } else if (opcode ==  OpCode::binary) {
                    handler->onMessage(*this, BinMessage{unmasked.data(), unmasked.size()});
            } else if (opcode ==  OpCode::close) {
                // validate the close payload (RFC 6455, 5.5.1 and 7.4) and echo the peer's status code
                if (unmasked.empty()) {
                    sendClose({});
                } else if (unmasked.size() == 1) {
                    close(CloseCode::protocol_error, "invalid close payload");
                } else {
                    auto code = static_cast<std::uint16_t>(std::to_integer<int>(unmasked[0]) << 8 | std::to_integer<int>(unmasked[1]));
                    // codes that may be sent: 1000-1003 and 1007-1014 (1004-1006 and 1015 are reserved), 3000-4999
                    bool valid_code = (code >= 1000 and code <= 1003) or (code >= 1007 and code <= 1014)
                                      or (code >= 3000 and code <= 4999);
                    if (not valid_code) {
                        close(CloseCode::protocol_error, "invalid close code");
                    } else if (not is_valid_utf8({unmasked.data() + 2, unmasked.size() - 2})) {
                        close(CloseCode::invalid_data, "invalid utf-8 in close reason");
                    } else {
                        sendClose({unmasked.data(), 2});
                    }
                }
                return Websocket::ConsumeResult{consumed, ProtocolChange{nullptr}};
            } else if (opcode ==  OpCode::ping) {
                handler->onPing(*this, BinMessage{unmasked.data(), unmasked.size()});
            } else if (opcode ==  OpCode::pong) {
                if (auto_ping) {
                    std::lock_guard lock{auto_ping->mutex};
                    auto_ping->timeout_timer.cancel();
                    auto_ping->awaiting_pong = false;
                }
                handler->onPong(*this, BinMessage{unmasked.data(), unmasked.size()});
            }
        }
    }
    return Websocket::ConsumeResult{consumed, ProtocolChange{}};
}

Websocket::~Websocket() {
    // onClose is called exactly once, also if the connection is torn down without a close handshake
    if (not closed->exchange(true)) {
        notifyClose();
    }
    {
        // send()/ping()/close() may still run on other threads (they were allowed until onClose returned)
        std::unique_lock lock{api_mutex};
        api_cv.wait(lock, [&] { return api_calls == 0; });
    }
    stopAutoPing();
    // a callback of an auto ping that was replaced meanwhile may still use this Websocket
    std::unique_lock lock{running_callbacks->mutex};
    running_callbacks->cv.wait(lock, [&] { return running_callbacks->count == 0; });
}

Websocket::CallbackScope::CallbackScope(std::shared_ptr<RunningCallbacks> r) : running{std::move(r)} {
    std::lock_guard lock{running->mutex};
    ++running->count;
}

Websocket::CallbackScope::~CallbackScope() {
    std::lock_guard lock{running->mutex};
    if (--running->count == 0) {
        running->cv.notify_all();
    }
}

Websocket::ApiCall::ApiCall(Websocket& i_ws) : ws{i_ws} {
    std::lock_guard lock{ws.api_mutex};
    ++ws.api_calls;
}

Websocket::ApiCall::~ApiCall() {
    std::lock_guard lock{ws.api_mutex};
    if (--ws.api_calls == 0) {
        ws.api_cv.notify_all();
    }
}

void Websocket::onPeerClose() {
    if (not closed->exchange(true)) {
        notifyClose();
    }
    stopAutoPing();
}

void Websocket::notifyClose() noexcept {
    if (not handler) {
        // destroyed before a handler was set, e.g. the upgrade was refused (no route matched, canOpen returned false)
        return;
    }
    try {
        handler->onClose(*this);
    } catch (...) {
        // the connection is closing anyway, only the observer can still be told
        reportException(std::current_exception());
    }
}

void Websocket::reportException(std::exception_ptr exception) noexcept {
    connection_handler->getDispatcher().reportException(upgrade_request, std::move(exception));
}

void Websocket::onException(std::exception_ptr exception) {
    reportException(std::move(exception));
}

void Websocket::setUpgradeRequest(Request const& request) {
    auto const& from = request.header;
    auto& to = upgrade_request.header;
    to.method    = from.method;
    to.resource  = from.resource;
    to.url       = from.url;
    to.version   = from.version;
    to.url_args  = from.url_args;
}

void Websocket::stopAutoPing(bool wait) {
    if (not auto_ping) {
        return;
    }
    auto state = std::move(auto_ping);
    // waits for a running timer callback (which holds the mutex while using owner) to finish
    state->stopped = true; // before the lock is tried: a callback holding it sees this when it is done
    std::unique_lock lock{state->mutex, std::defer_lock};
    if (wait) {
        lock.lock();
    } else if (not lock.try_lock()) {
        return; // the running callback finishes the stop (see the header)
    }
    finishStop(*state);
}

void Websocket::finishStop(PingTimers& state_ref) {
    auto* state = &state_ref;
    state->stopped = false;
    state->owner = nullptr;
    // the timers are not removed from the IO loop here: this also runs while the loop is destroyed (it destroys the
    // remaining connections), and must not use it then. Instead both timers fire right away and remove themselves
    // from within their callbacks; if the loop is destroyed first, it simply drops them
    state->ping_timer.reset(std::chrono::nanoseconds{0}, true);
    state->timeout_timer.reset(std::chrono::nanoseconds{0}, true);
}

void Websocket::send(BinMessage message, OpCode opcode, bool fin, AfterSentCB on_after_sent) {
    switch (opcode) {
    case OpCode::continuation: case OpCode::text: case OpCode::binary:
        break;
    case OpCode::ping: case OpCode::pong:
        if (not fin or message.size() > 125) {
            throw std::invalid_argument("control frames can not be fragmented and carry at most 125 bytes");
        }
        break;
    default: // the close frame changes the state of the websocket (and calls onClose)
        throw std::invalid_argument("invalid opcode, use close() to send a close frame");
    }
    ApiCall call{*this};
    // the callback is called when the frame was sent, but never while send_mutex is held (it may send, close or take
    // locks that other senders hold): if the frame is sent right away, it is called after the mutex was released
    struct Deferred {
        AfterSentCB cb;
        std::atomic<int> state{0}; // 0: being queued, 1: queued, 2: sent while being queued
    };
    auto deferred = on_after_sent ? std::make_shared<Deferred>(std::move(on_after_sent)) : nullptr;
    AfterSentCB on_sent;
    if (deferred) {
        on_sent = [deferred, this, ch = connection_handler, is_closed = closed] {
            if (int expected{0}; not deferred->state.compare_exchange_strong(expected, 2)) {
                call_after_sent(this, ch, is_closed, std::move(deferred->cb));
            }
        };
    }
    {
        // checked and queued under the lock that close() sets closed with: no frame is queued after the close frame
        std::lock_guard lock{send_mutex};
        if (*closed) {
            return; // the connection is (being) closed, nothing may be sent after the close frame
        }
        writeFrame(message, opcode, fin, std::move(on_sent));
    }
    if (int expected{0}; deferred and not deferred->state.compare_exchange_strong(expected, 1)) {
        call_after_sent(this, connection_handler, closed, std::move(deferred->cb));
    }
}

void Websocket::writeFrame(BinMessage message, OpCode opcode, bool fin, AfterSentCB on_after_sent) {
    ByteBuf serialized{};
    serialized.reserve(message.size() + 2 + 8); // reserve enough space for the header and the optional extra payload_len fields

    serialized.emplace_back(std::byte(static_cast<unsigned char>(opcode) | (fin?0x80:0x00)));

    std::uint64_t pl = message.size();
    if (pl <= 125) {
        serialized.emplace_back(std::byte(pl));
    } else {
        if (message.size() <= 0xffff) {
            serialized.emplace_back(std::byte(126));
            serialized.emplace_back(std::byte(pl >> 8));
            serialized.emplace_back(std::byte(pl >> 0));
        } else {
            serialized.emplace_back(std::byte(127));
            for (auto i{7}; i >= 0; --i) {
                serialized.emplace_back(std::byte(pl >> (i*8)));
            }
        }
    }
    std::copy(begin(message), end(message), std::back_inserter(serialized));
    connection_handler->write(std::move(serialized), std::move(on_after_sent));
}

void Websocket::send(AnyMessage message, AfterSentCB on_after_sent) {
    std::visit(detail::overloaded {
        [&, this](TextMessage msg) {
            send({reinterpret_cast<std::byte const*>(msg.data()), msg.size()}, OpCode::text, true, std::move(on_after_sent));
        },
        [&, this](BinMessage msg) {
            send(msg, OpCode::binary, true, std::move(on_after_sent));
        }
    }, message);
}

void Websocket::ping(AnyMessage message, AfterSentCB on_after_sent) {
    std::visit([this, &on_after_sent](auto msg) {
        if (msg.size() > 125) {
            throw std::invalid_argument("ping payload too long");
        }
        auto binmsg = BinMessage{reinterpret_cast<std::byte const*>(msg.data()), msg.size()};
        send(binmsg, OpCode::ping, true, std::move(on_after_sent));
    }, message);
}

void Websocket::close(CloseCode code, AnyMessage reason) {
    closeIfOpen(code, reason);
}

bool Websocket::closeIfOpen(CloseCode code, AnyMessage reason) {
    BinMessage bm = std::visit(detail::overloaded{
        [](BinMessage msg) {
            if (msg.size() > 123) {
                throw std::invalid_argument("close reason too long"); // 125 bytes control frame payload minus 2 bytes close code
            }
            return msg;
        },
        [](TextMessage msg) {
            if (msg.size() > 123) {
                throw std::invalid_argument("close reason too long"); // 125 bytes control frame payload minus 2 bytes close code
            }
            return BinMessage{reinterpret_cast<std::byte const*>(msg.data()), msg.size()};
    }}, reason);

    std::vector<std::byte> payload;
    payload.reserve(bm.size() + 2);
    payload.emplace_back(std::byte((static_cast<uint16_t>(code) >> 8) & 0xff));
    payload.emplace_back(std::byte((static_cast<uint16_t>(code) >> 0) & 0xff));
    std::copy(begin(bm), end(bm), std::back_inserter(payload));
    return sendClose({payload.data(), payload.size()});
}

bool Websocket::sendClose(BinMessage payload) {
    ApiCall call{*this}; // the Websocket is not destroyed before the close frame is queued (see ~Websocket)
    {
        // under the lock of send(): a frame that passed send's check is queued before closed is set, and no later
        // send() queues a frame, so nothing follows the close frame
        std::lock_guard lock{send_mutex};
        if (closed->exchange(true)) {
            return false; // already closed, onClose was already called
        }
    }
    // the auto ping is stopped by ~Websocket: it may not be waited for here, a timer callback may be calling close()
    // (its pings are not sent anymore, send() refuses after close)

    notifyClose();
    // shutdown instead of close: this may run on any thread, the connection closes itself on its IO thread. Only the
    // sending side is shut down, so the peer can still answer with its close frame (RFC 6455, 7.1.1); if it does not
    // close the connection, it is closed after a grace period
    // that only happens once the close frame was sent, which it never is to a peer that does not read: until then the
    // connection is dropped when nothing gets through anymore (set up first, the frame may be sent right away)
    connection_handler->closeIfStalled(connection_handler->getLimits().close_timeout);
    writeFrame(payload, OpCode::close, true, [ch=connection_handler]{
        ch->shutdown(ch->getLimits().close_timeout);
    });
    return true;
}

void Websocket::setAutoPing(std::chrono::milliseconds ping_interval, std::chrono::milliseconds timeout) {
    auto& loop = connection_handler->getIOLoop();
    stopAutoPing(false); // called by the application, possibly holding locks that onClose takes

    // like Server::setLimits: "never" (e.g. milliseconds::max()) would overflow in the finer units of the timers
    constexpr std::chrono::milliseconds longest = std::chrono::years{10};
    ping_interval = std::min(ping_interval, longest);
    timeout       = std::min(timeout, longest);

    // the callbacks only capture the shared state, never `this` directly
    auto state = std::make_shared<PingTimers>();
    state->owner = this;
    state->loop  = &loop;

    loop.addFD(state->timeout_timer, [state, timeout, running = running_callbacks](int){
        CallbackScope scope{running}; // first: counted before the mutex is taken, see stopAutoPing
        std::lock_guard lock{state->mutex};
        StopFinisher finisher{*state};
        if (not state->owner or state->stopped) {
            state->loop->rmFD(state->timeout_timer, false); // auto ping was stopped, see stopAutoPing
            return;
        }
        auto& owner = *state->owner;
        // the pong is behind the output queued before the ping: a peer that keeps taking it, but is slow, is not gone
        if (not *owner.closed and owner.connection_handler->tookOutput()) {
            state->timeout_timer.reset(timeout, true);
            return;
        }
        if (not owner.closeIfOpen(CloseCode::normal, "ping timeout")) {
            // closed already (the pong is not read anymore then): the queued output must still be sent, a peer that
            // stalls is dropped by the deadlines of the close
            return;
        }
        // the close frame may never be sent: a peer that does not read keeps the output queued (and the close
        // timeout only starts once the close frame was sent). Shut down now, the connection ends after close_timeout
        owner.connection_handler->shutdown(owner.connection_handler->getLimits().close_timeout);
    }, EPOLLIN|EPOLLET, "cndl::ping_timeout");

    loop.addFD(state->ping_timer, [state, timeout, running = running_callbacks](int){
        CallbackScope scope{running};
        std::lock_guard lock{state->mutex};
        StopFinisher finisher{*state};
        state->ping_timer.getElapsed(); // clear the ping timer
        if (not state->owner or state->stopped) {
            state->loop->rmFD(state->ping_timer, false); // auto ping was stopped, see stopAutoPing
            return;
        }
        if (state->awaiting_pong) {
            return; // the timeout of the previous ping still runs, it must not be restarted
        }
        // the timeout starts when the ping is queued, not when it was sent: a peer that does not read never gets it
        state->awaiting_pong = true;
        state->timeout_timer.reset(timeout, true);
        state->owner->connection_handler->tookOutput(); // the start of the measurement
        state->owner->ping("ping?");
    }, EPOLLIN|EPOLLET, "cndl::ping");

    // armed last, without the mutex: the new state is not reachable by anyone else before (and the callbacks, which
    // lock it, may call user code, see stopAutoPing)
    state->ping_timer.reset(ping_interval);
    auto_ping = std::move(state);
}


void WebsocketHandler::onPong(Websocket&, BinMessage) {
    // do nothing
}

void WebsocketHandler::onPing(Websocket& ws, BinMessage message) {
    ws.send(message, Websocket::OpCode::pong);
}

}
