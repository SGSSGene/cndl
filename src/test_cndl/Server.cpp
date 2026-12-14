// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

// Integration tests: a real Server on a loopback port, its IO loop on a background thread, and a plain socket client.
// They cover what can only be seen on the wire: connection handling (keep-alive, pipelining, limits, half-close,
// upgrade) and the websocket framing.

#include <catch2/catch_all.hpp>
#include <cndl/Route.h>
#include <cndl/Server.h>
#include <cndl/WSRoute.h>
#include <simplyfile/socket/Host.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::string_literals;

namespace {

int free_port() {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    ::close(fd);
    return ntohs(addr.sin_port);
}

struct EchoHandler : cndl::WebsocketHandler {
    std::atomic<int> closes{0};
    void onOpen(cndl::Request const&, cndl::Websocket&) {}
    void onMessage(cndl::Websocket& ws, AnyMessage message) override { ws.send(message); }
    void onClose(cndl::Websocket&) override { ++closes; }
};

struct AutoPingHandler : EchoHandler {
    void onOpen(cndl::Request const&, cndl::Websocket& ws) { ws.setAutoPing(std::chrono::seconds{10}, std::chrono::seconds{10}); }
};

struct TestServer {
    EchoHandler echo; // outlives the epoll, which destroys the remaining connections
    AutoPingHandler auto_ping;
    simplyfile::Epoll epoll;
    cndl::Server server{epoll};
    // GET /<word> answers "<word>", POST /<word> answers "<word>:<body>"
    cndl::Route<cndl::OptResponse(cndl::Request const&, std::string)> route{std::regex{"/(\\w*)"}, [](cndl::Request const& request, std::string word) -> cndl::OptResponse {
        if (request.header.method == "POST") {
            word += ":" + std::string{reinterpret_cast<char const*>(request.message_body.data()), request.message_body.size()};
        }
        return cndl::Response{std::string_view{word}};
    }, {.methods={"GET", "POST"}}};
    // GET /big answers 16 KiB, and counts how often it was called
    std::atomic<int> big_requests{0};
    cndl::Route<cndl::OptResponse(cndl::Request const&)> big_route{std::regex{"/big"}, [this](cndl::Request const&) -> cndl::OptResponse {
        ++big_requests;
        return cndl::Response{std::string(16 * 1024, 'b')};
    }};
    cndl::WSRoute<EchoHandler> ws_route{std::regex{"/ws"}, echo};
    cndl::WSRoute<AutoPingHandler> auto_ping_route{std::regex{"/autoping"}, auto_ping};
    int port{free_port()};
    std::atomic<bool> stop{false};
    std::vector<std::thread> loops;

    explicit TestServer(cndl::Limits const& limits = {}, int io_threads = 1) {
        server.setLimits(limits);
        for (auto const& host : simplyfile::getHosts("127.0.0.1", std::to_string(port))) {
            server.listen(host);
        }
        server.getDispatcher().addRoute(big_route);
        server.getDispatcher().addRoute(route);
        server.getDispatcher().addRoute(ws_route);
        server.getDispatcher().addRoute(auto_ping_route);
        for (int i{0}; i < io_threads; ++i) {
            loops.emplace_back([this] {
                while (not stop) {
                    epoll.work(4, 20);
                }
            });
        }
    }
    ~TestServer() {
        stop = true;
        for (auto& loop : loops) {
            loop.join();
        }
        server.getDispatcher().removeRoute(big_route);
        server.getDispatcher().removeRoute(route);
        server.getDispatcher().removeRoute(ws_route);
        server.getDispatcher().removeRoute(auto_ping_route);
    }
};

struct HttpResponse {
    int status{};
    std::map<std::string, std::string> headers; // lower case names
    std::string body;
};

struct Client {
    int fd{-1};
    std::string buffer; // received, not yet consumed

    explicit Client(int port, int receive_buffer = 0) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (receive_buffer > 0) { // a small receive buffer makes the server queue its output sooner
            ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
        }
        timeval tv{5, 0}; // never hang a test
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = htons(port);
        // throws instead of REQUIRE: Client is also used from other threads, Catch2 assertions are not thread safe
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            throw std::runtime_error{"connect failed"};
        }
    }
    ~Client() { ::close(fd); }

    void send(std::string_view data) {
        while (not data.empty()) {
            auto w = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
            if (w <= 0) {
                throw std::runtime_error{"send failed"};
            }
            data.remove_prefix(w);
        }
    }

    // reads more data into the buffer: >0 data, 0 EOF, <0 error or timeout
    ssize_t fill() {
        char buf[65536];
        auto r = ::recv(fd, buf, sizeof(buf), 0);
        if (r > 0) {
            buffer.append(buf, r);
        }
        return r;
    }

    std::optional<std::string> read_n(std::size_t n) {
        while (buffer.size() < n) {
            if (fill() <= 0) {
                return std::nullopt;
            }
        }
        auto out = buffer.substr(0, n);
        buffer.erase(0, n);
        return out;
    }

    // true if the server closed the connection (and sent nothing more)
    bool at_eof() {
        return buffer.empty() and fill() == 0;
    }

    std::optional<HttpResponse> read_response(bool head_request = false) {
        std::size_t end;
        while ((end = buffer.find("\r\n\r\n")) == std::string::npos) {
            if (fill() <= 0) {
                return std::nullopt;
            }
        }
        auto head = buffer.substr(0, end + 2);
        buffer.erase(0, end + 4);

        HttpResponse response;
        auto line_end = head.find("\r\n");
        response.status = std::stoi(head.substr(9, 3)); // "HTTP/1.1 200 ..."
        for (auto pos = line_end + 2; pos < head.size();) {
            auto eol   = head.find("\r\n", pos);
            auto line  = head.substr(pos, eol - pos);
            auto colon = line.find(':');
            auto name  = line.substr(0, colon);
            for (auto& c : name) {
                c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
            }
            response.headers[name] = line.substr(line.find_first_not_of(' ', colon + 1));
            pos = eol + 2;
        }
        bool has_body = not head_request and response.status >= 200 and response.status != 204 and response.status != 304;
        if (has_body and response.headers.contains("content-length")) {
            auto body = read_n(std::stoul(response.headers["content-length"]));
            if (not body) {
                return std::nullopt;
            }
            response.body = *body;
        }
        return response;
    }
};

std::string get(std::string_view path, std::string_view extra_headers = "") {
    return "GET "s + std::string{path} + " HTTP/1.1\r\nHost: test\r\n" + std::string{extra_headers} + "\r\n";
}

// --- websocket helpers

constexpr auto ws_key    = "dGhlIHNhbXBsZSBub25jZQ=="; // the example from RFC 6455, 1.3
constexpr auto ws_accept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

std::string upgrade_request(std::string_view key = ws_key, std::string_view path = "/ws") {
    return "GET "s + std::string{path} + " HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
           "Sec-WebSocket-Key: "s + std::string{key} + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
}

// a client frame (masked unless mask=false)
std::string frame(std::uint8_t opcode, std::string_view payload, bool fin = true, bool mask = true, std::uint8_t rsv = 0) {
    std::string f;
    f += static_cast<char>((fin ? 0x80 : 0) | rsv | opcode);
    auto mask_bit = static_cast<std::uint8_t>(mask ? 0x80 : 0);
    if (payload.size() <= 125) {
        f += static_cast<char>(mask_bit | payload.size());
    } else if (payload.size() <= 0xffff) {
        f += static_cast<char>(mask_bit | 126);
        f += static_cast<char>(payload.size() >> 8);
        f += static_cast<char>(payload.size());
    } else {
        f += static_cast<char>(mask_bit | 127);
        for (int i{7}; i >= 0; --i) {
            f += static_cast<char>(static_cast<std::uint64_t>(payload.size()) >> (i * 8));
        }
    }
    char const key[4] = {0x12, 0x34, 0x56, 0x78};
    if (mask) {
        f.append(key, 4);
    }
    for (std::size_t i{0}; i < payload.size(); ++i) {
        f += mask ? static_cast<char>(payload[i] ^ key[i % 4]) : payload[i];
    }
    return f;
}

std::string close_payload(std::uint16_t code, std::string_view reason = "") {
    return std::string{static_cast<char>(code >> 8), static_cast<char>(code & 0xff)} + std::string{reason};
}

struct Frame {
    bool fin{};
    std::uint8_t opcode{};
    std::string payload;

    std::uint16_t close_code() const {
        return payload.size() < 2 ? 0 : static_cast<std::uint16_t>(static_cast<unsigned char>(payload[0]) << 8 | static_cast<unsigned char>(payload[1]));
    }
};

// a server frame (never masked)
std::optional<Frame> read_frame(Client& c) {
    auto head = c.read_n(2);
    if (not head) {
        return std::nullopt;
    }
    Frame f;
    f.fin    = (*head)[0] & 0x80;
    f.opcode = (*head)[0] & 0x0f;
    std::uint64_t len = (*head)[1] & 0x7f;
    if (len >= 126) {
        auto ext = c.read_n(len == 126 ? 2 : 8);
        if (not ext) {
            return std::nullopt;
        }
        len = 0;
        for (auto b : *ext) {
            len = len << 8 | static_cast<unsigned char>(b);
        }
    }
    auto payload = c.read_n(len);
    if (not payload) {
        return std::nullopt;
    }
    f.payload = *payload;
    return f;
}

void open_websocket(Client& c) {
    c.send(upgrade_request());
    auto response = c.read_response();
    REQUIRE(response);
    REQUIRE(response->status == 101);
}

constexpr std::uint8_t op_cont = 0x0, op_text = 0x1, op_bin = 0x2, op_close = 0x8, op_ping = 0x9, op_pong = 0xa;

}

TEST_CASE("http connection handling", "[Server]") {
    TestServer server;
    Client c{server.port};

    SECTION("keep-alive") {
        for (auto word : {"a", "b"}) {
            c.send(get("/"s + word));
            auto r = c.read_response();
            REQUIRE(r);
            CHECK(r->status == 200);
            CHECK(r->body == word);
        }
    }
    SECTION("pipelined requests are answered in order") {
        c.send(get("/one") + get("/two") + "POST /three HTTP/1.1\r\nHost: test\r\nContent-Length: 4\r\n\r\nbody");
        for (auto expected : {"one", "two", "three:body"}) {
            auto r = c.read_response();
            REQUIRE(r);
            CHECK(r->body == expected);
        }
    }
    SECTION("empty lines before a request are ignored") {
        c.send("\r\n" + get("/a"));
        auto a = c.read_response();
        REQUIRE(a);
        CHECK(a->body == "a");
        // an extra CRLF after a body, and one split from the next request
        c.send("POST /x HTTP/1.1\r\nHost: test\r\nContent-Length: 1\r\n\r\nb\r\n\r");
        auto b = c.read_response();
        REQUIRE(b);
        CHECK(b->body == "x:b");
        c.send("\n" + get("/c"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 200);
        CHECK(r->body == "c");
    }
    SECTION("Connection: close") {
        c.send(get("/a", "Connection: close\r\n"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->headers["connection"] == "close");
        CHECK(c.at_eof());
    }
    SECTION("HTTP/1.0 closes after the response") {
        c.send("GET /a HTTP/1.0\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 200);
        CHECK(c.at_eof());
    }
    SECTION("a half-closed client gets its responses") {
        c.send(get("/a") + get("/b"));
        ::shutdown(c.fd, SHUT_WR);
        for (auto expected : {"a", "b"}) {
            auto r = c.read_response();
            REQUIRE(r);
            CHECK(r->body == expected);
        }
        CHECK(c.at_eof());
    }
    SECTION("HEAD keeps the framing") {
        c.send("HEAD /abc HTTP/1.1\r\nHost: test\r\n\r\n" + get("/next"));
        auto head = c.read_response(true);
        REQUIRE(head);
        CHECK(head->status == 200);
        CHECK(head->headers["content-length"] == "3");
        auto next = c.read_response();
        REQUIRE(next);
        CHECK(next->body == "next");
    }
    SECTION("Expect: 100-continue") {
        c.send("POST /x HTTP/1.1\r\nHost: test\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n");
        auto interim = c.read_response();
        REQUIRE(interim);
        CHECK(interim->status == 100);
        c.send("hi");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->body == "x:hi");
    }
    SECTION("Expect: 100-continue for a request no route takes") {
        // refused before the body is sent: no 100, the final response, and the connection ends
        c.send("POST /not/routed HTTP/1.1\r\nHost: test\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 404);
        CHECK(r->headers["connection"] == "close");
        c.send("hi"); // a client that sends the body anyway (e.g. after waiting) is not reset
        CHECK(c.at_eof());
    }
    SECTION("Expect: 100-continue for a method the route does not take") {
        c.send("PUT /x HTTP/1.1\r\nHost: test\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 405);
        CHECK(r->headers["allow"] == "GET, POST, HEAD");
        CHECK(c.at_eof());
    }
    SECTION("an oversized header is refused") {
        c.send("GET / HTTP/1.1\r\nHost: test\r\nX-Big: " + std::string(70 * 1024, 'x'));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 431);
        CHECK(r->headers["connection"] == "close");
        CHECK(c.at_eof());
    }
    SECTION("an overlong URL is refused before it is matched against the routes") {
        // long enough to overflow the stack in std::regex (libstdc++ up to GCC 15), yet within max_header_size
        c.send("GET /" + std::string(60 * 1024, 'a') + " HTTP/1.1\r\nHost: test\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 414);
        CHECK(r->headers["connection"] == "close");
        CHECK(c.at_eof());
    }
    SECTION("an oversized body is refused") {
        c.send("POST /x HTTP/1.1\r\nHost: test\r\nContent-Length: 20000000\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 413);
        CHECK(r->headers["connection"] == "close");
        CHECK(c.at_eof());
    }
    SECTION("an error that keeps the connection does not announce a close") {
        c.send(get("/not/found"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 404);
        CHECK_FALSE(r->headers.contains("connection"));
        c.send(get("/still_open"));
        r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 200);
    }
    SECTION("a malformed request is answered and closed") {
        c.send("GET / HTTP/1.1\r\nbroken header line\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 400);
        CHECK(r->headers["connection"] == "close");
        CHECK(c.at_eof());
    }
}

TEST_CASE("websocket upgrade", "[Server]") {
    TestServer server;
    Client c{server.port};

    SECTION("accepted") {
        c.send(upgrade_request());
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 101);
        CHECK(r->headers["sec-websocket-accept"] == ws_accept);
    }
    SECTION("an invalid key is refused") {
        c.send(upgrade_request("abc"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 400);
    }
    SECTION("an unsupported version is answered with the supported one") {
        auto request = upgrade_request();
        auto pos = request.find("Version: 13");
        REQUIRE(pos != std::string::npos);
        c.send(request.replace(pos, 11, "Version: 8"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 426);
        CHECK(r->headers["sec-websocket-version"] == "13");
        CHECK(r->headers["upgrade"] == "websocket");
        CHECK(r->headers["connection"] == "Upgrade");
        c.send(upgrade_request()); // the connection is kept: retry with version 13
        auto retry = c.read_response();
        REQUIRE(retry);
        CHECK(retry->status == 101);
    }
    SECTION("an unknown path is refused") {
        c.send("GET /nope/ HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: "s + ws_key + "\r\nSec-WebSocket-Version: 13\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 404);
    }
    SECTION("an upgrade to another protocol is ignored") {
        // like curl --http2: the request is answered as usual, over http/1.1
        c.send(get("/h2", "Connection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\nHTTP2-Settings: AAMAAABkAAQCAAAAAAIAAAAA\r\n"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 200);
        CHECK(r->body == "h2");
        // and the connection is still usable
        c.send(get("/again"));
        r = c.read_response();
        REQUIRE(r);
        CHECK(r->body == "again");
    }
    SECTION("the Connection and Upgrade fields may be spread over several lines") {
        auto request = upgrade_request();
        auto const upgrade = "Upgrade: websocket\r\nConnection: Upgrade\r\n"s;
        auto const pos = request.find(upgrade);
        REQUIRE(pos != std::string::npos);
        // in both orders, the lines are not kept in order
        auto const lines = GENERATE(
            "Upgrade: h2c\r\nUpgrade: websocket\r\nConnection: keep-alive\r\nConnection: Upgrade\r\n",
            "Upgrade: websocket\r\nUpgrade: h2c\r\nConnection: Upgrade\r\nConnection: keep-alive\r\n");
        c.send(request.replace(pos, upgrade.size(), lines));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 101);
    }
    SECTION("websocket among several offered upgrades") {
        c.send("GET /ws HTTP/1.1\r\nHost: test\r\nUpgrade: h2c, WebSocket\r\nConnection: keep-alive, Upgrade\r\n"
               "Sec-WebSocket-Key: "s + ws_key + "\r\nSec-WebSocket-Version: 13\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 101);
    }
    SECTION("a refused upgrade closes the connection if the client asked for it") {
        auto request = [](std::string_view method, std::string_view path, std::string_view key) {
            return std::string{method} + " " + std::string{path} + " HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\n"
                   "Connection: close, Upgrade\r\nSec-WebSocket-Key: " + std::string{key}
                   + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
        };
        auto [status, req] = GENERATE_REF(table<int, std::string>({
            {400, request("GET", "/ws", "abc")},     // invalid key
            {404, request("GET", "/nope/", ws_key)}, // no websocket route
            {405, request("POST", "/ws", ws_key)},   // not GET
        }));
        CAPTURE(status);
        c.send(req);
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == status);
        CHECK(r->headers["connection"] == "close");
        CHECK(c.at_eof());
    }
}

TEST_CASE("websocket framing", "[Server][Websocket]") {
    TestServer server;
    Client c{server.port};
    open_websocket(c);

    SECTION("text and binary messages of all length encodings") {
        for (std::size_t size : {5uz, 300uz, 70000uz}) { // 7 bit, 16 bit and 64 bit payload length
            auto text = std::string(size, 'a');
            c.send(frame(op_text, text));
            auto echo = read_frame(c);
            REQUIRE(echo);
            CHECK(echo->opcode == op_text);
            CHECK(echo->payload == text);
        }
        auto bin = "\x00\x01\xff"s;
        c.send(frame(op_bin, bin));
        auto echo = read_frame(c);
        REQUIRE(echo);
        CHECK(echo->opcode == op_bin);
        CHECK(echo->payload == bin);
    }
    SECTION("frames split across reads") {
        auto f = frame(op_text, "split");
        c.send(f.substr(0, 3));
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        c.send(f.substr(3));
        auto echo = read_frame(c);
        REQUIRE(echo);
        CHECK(echo->payload == "split");
    }
    SECTION("fragmented message with a ping in between") {
        c.send(frame(op_text, "Hel", false) + frame(op_ping, "p") + frame(op_cont, "lo"));
        auto pong = read_frame(c);
        REQUIRE(pong);
        CHECK(pong->opcode == op_pong);
        CHECK(pong->payload == "p");
        auto echo = read_frame(c);
        REQUIRE(echo);
        CHECK(echo->opcode == op_text);
        CHECK(echo->payload == "Hello");
    }
    SECTION("the close handshake echoes the code") {
        c.send(frame(op_close, close_payload(1001, "bye")));
        auto close = read_frame(c);
        REQUIRE(close);
        CHECK(close->opcode == op_close);
        CHECK(close->close_code() == 1001);
        CHECK(c.at_eof());
        CHECK(server.echo.closes == 1);
    }

    auto expect_close = [&](std::uint16_t code) {
        auto close = read_frame(c);
        REQUIRE(close);
        CHECK(close->opcode == op_close);
        CHECK(close->close_code() == code);
    };
    SECTION("protocol errors") {
        SECTION("unmasked frame") {
            c.send(frame(op_text, "x", true, false));
            expect_close(1002);
        }
        SECTION("reserved bits") {
            c.send(frame(op_text, "x", true, true, 0x40));
            expect_close(1002);
        }
        SECTION("unknown opcode") {
            c.send(frame(0x3, "x"));
            expect_close(1002);
        }
        SECTION("fragmented control frame") {
            c.send(frame(op_ping, "x", false));
            expect_close(1002);
        }
        SECTION("continuation without a start") {
            c.send(frame(op_cont, "x"));
            expect_close(1002);
        }
        SECTION("invalid close code") {
            c.send(frame(op_close, close_payload(1005)));
            expect_close(1002);
        }
    }
    SECTION("invalid utf-8") {
        c.send(frame(op_text, "\xff\xfe"));
        expect_close(1007);
    }
    SECTION("message too big") {
        // only the header: the size is checked before the payload is waited for
        auto f = frame(op_bin, "");
        f[1] = static_cast<char>(0x80 | 127);
        std::string len;
        for (int i{7}; i >= 0; --i) {
            len += static_cast<char>((std::uint64_t{16} * 1024 * 1024 + 1) >> (i * 8));
        }
        c.send(f.substr(0, 2) + len + f.substr(2));
        expect_close(1009);
    }
}

TEST_CASE("configurable limits and timeouts", "[Server]") {
    using namespace std::chrono_literals;
    cndl::Limits limits;
    limits.max_header_size  = 1024;
    limits.max_url_size     = 10;
    limits.max_body_size    = 10;
    limits.max_message_size = 50;
    limits.idle_timeout     = 400ms; // checked every 200ms
    limits.request_timeout  = 600ms;
    TestServer server{limits};
    Client c{server.port};

    SECTION("header size") {
        c.send(get("/a", "X-Big: " + std::string(2000, 'x') + "\r\n"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 431);
    }
    SECTION("url size") {
        c.send(get("/123456789"));
        auto ok = c.read_response();
        REQUIRE(ok);
        CHECK(ok->status == 200);
        c.send(get("/1234567890"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 414);
    }
    SECTION("body size") {
        c.send("POST /x HTTP/1.1\r\nHost: test\r\nContent-Length: 10\r\n\r\n0123456789");
        auto ok = c.read_response();
        REQUIRE(ok);
        CHECK(ok->status == 200);
        c.send("POST /x HTTP/1.1\r\nHost: test\r\nContent-Length: 11\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 413);
    }
    SECTION("websocket message size") {
        open_websocket(c);
        c.send(frame(op_bin, std::string(50, 'a')));
        auto echo = read_frame(c);
        REQUIRE(echo);
        CHECK(echo->payload.size() == 50);
        c.send(frame(op_bin, std::string(51, 'a')));
        auto close = read_frame(c);
        REQUIRE(close);
        CHECK(close->opcode == op_close);
        CHECK(close->close_code() == 1009);
    }
    SECTION("control frames between fragments do not count towards the message size") {
        open_websocket(c);
        c.send(frame(op_bin, std::string(50, 'a'), false));
        c.send(frame(op_ping, "ping"));
        auto pong = read_frame(c);
        REQUIRE(pong);
        CHECK(pong->opcode == op_pong);
        c.send(frame(op_cont, ""));
        auto echo = read_frame(c);
        REQUIRE(echo);
        CHECK(echo->payload.size() == 50);
    }
    SECTION("idle timeout") {
        auto start = std::chrono::steady_clock::now();
        CHECK(c.at_eof());
        auto elapsed = std::chrono::steady_clock::now() - start;
        CHECK(elapsed >= 300ms);
        CHECK(elapsed < 2s);
    }
    SECTION("request timeout: a request that is sent too slowly") {
        auto start = std::chrono::steady_clock::now();
        bool closed = false;
        // one byte every 100ms keeps the connection from being idle, but the request never completes
        for (int i{0}; i < 30 and not closed; ++i) {
            if (::send(c.fd, "x", 1, MSG_NOSIGNAL) <= 0) {
                closed = true;
                break;
            }
            std::this_thread::sleep_for(100ms);
            char b;
            auto r = ::recv(c.fd, &b, 1, MSG_DONTWAIT);
            closed = r == 0 or (r < 0 and errno != EAGAIN and errno != EWOULDBLOCK);
        }
        auto elapsed = std::chrono::steady_clock::now() - start;
        CHECK(closed);
        CHECK(elapsed >= 500ms);
        CHECK(elapsed < 2s);
    }
}

TEST_CASE("invalid limits are refused", "[Server]") {
    simplyfile::Epoll epoll;
    cndl::Server server{epoll};
    cndl::Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    CHECK_THROWS_AS(server.setLimits(limits), std::invalid_argument);
    CHECK(server.getLimits().idle_timeout == cndl::Limits{}.idle_timeout);
}

TEST_CASE("destroying the server with open websockets", "[Server][Websocket]") {
    // the epoll destroys the remaining connections; a websocket with auto ping must not use the dying epoll
    auto server = std::make_unique<TestServer>();
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/autoping"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    c.send(frame(op_text, "x")); // make sure the upgrade (and onOpen) is complete
    REQUIRE(read_frame(c));
    auto& closes = server->auto_ping.closes;
    CHECK(closes == 0);
    server.reset();
    SUCCEED("no crash");
}

TEST_CASE("auto ping can be stopped and the websocket closed", "[Server][Websocket]") {
    auto open_fds = [] {
        return std::distance(std::filesystem::directory_iterator{"/proc/self/fd"}, std::filesystem::directory_iterator{});
    };
    TestServer server;
    auto fds_before = open_fds();
    for (int i{0}; i < 20; ++i) {
        Client c{server.port};
        c.send(upgrade_request(ws_key, "/autoping"));
        auto r = c.read_response();
        REQUIRE(r);
        REQUIRE(r->status == 101);
        c.send(frame(op_close, close_payload(1000)));
        auto close = read_frame(c);
        REQUIRE(close);
        CHECK(close->opcode == op_close);
        CHECK(c.at_eof());
    }
    // the stopped ping timers remove themselves from the IO loop (and are closed) shortly after
    for (int i{0}; i < 50 and open_fds() > fds_before; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    CHECK(open_fds() <= fds_before);
}

TEST_CASE("several IO threads", "[Server][Websocket]") {
    // the callbacks of one connection must not run concurrently, even when output is queued (which arms EPOLLOUT
    // while the connection's callback is still running) and several threads wait for events
    TestServer server{{}, 4};
    std::vector<std::thread> clients;
    std::atomic<int> echoed{0};
    constexpr int num_clients  = 6;
    constexpr int num_messages = 2000;
    for (int ci{0}; ci < num_clients; ++ci) {
        clients.emplace_back([&, ci] {
          try {
            Client c{server.port, 16 * 1024};
            c.send(upgrade_request());
            auto r = c.read_response();
            if (not r or r->status != 101) {
                return;
            }
            auto message = [&](int i) { return std::string(2 * 1024, static_cast<char>('a' + (ci + i) % 26)); };
            std::thread writer{[&] {
                try {
                    for (int i{0}; i < num_messages; ++i) {
                        c.send(frame(op_bin, message(i)));
                    }
                } catch (...) {
                }
            }};
            // start reading late, so the server's output is queued (EPOLLOUT) while it still handles input
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            for (int i{0}; i < num_messages; ++i) {
                auto echo = read_frame(c);
                if (not echo or echo->payload != message(i)) {
                    break;
                }
                ++echoed;
            }
            writer.join();
          } catch (...) {
            // counted as missing echoes below
          }
        });
    }
    for (auto& t : clients) {
        t.join();
    }
    CHECK(echoed == num_clients * num_messages);
}

TEST_CASE("back-pressure covers pipelined requests that are already received", "[Server]") {
    TestServer server{{.max_queued_output = 64 * 1024}};
    Client c{server.port, 4 * 1024};
    // all requests fit into a single read, the client does not read the responses
    constexpr int num_requests = 1000;
    std::string requests;
    for (int i{0}; i < num_requests; ++i) {
        requests += get("/big");
    }
    c.send(requests);
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    // only as many responses are produced as fit into the queue (and the socket buffers), not all 1000 (16 MiB)
    CHECK(server.big_requests < 200);

    // the held back requests are answered as the client reads, even after it shut down its sending side
    ::shutdown(c.fd, SHUT_WR);
    int responses{0};
    while (auto r = c.read_response()) {
        CHECK(r->status == 200);
        CHECK(r->body.size() == 16 * 1024);
        ++responses;
    }
    CHECK(responses == num_requests);
    CHECK(server.big_requests == num_requests);
    CHECK(c.at_eof());
}

TEST_CASE("no messages are delivered after onClose", "[Server][Websocket]") {
    struct CloseOnMessage : cndl::WebsocketHandler {
        std::atomic<int> messages{0}, pings{0}, closes{0}, after_close{0};
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            after_close += closes;
            ++messages;
            ws.close(cndl::Websocket::CloseCode::normal, "done");
        }
        void onPing(cndl::Websocket& ws, BinMessage message) override {
            after_close += closes;
            ++pings;
            WebsocketHandler::onPing(ws, message);
        }
        void onClose(cndl::Websocket&) override { ++closes; }
    };
    CloseOnMessage handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<CloseOnMessage> route{std::regex{"/closing"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/closing"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);

    // all in one read: the first message closes the websocket, the rest must be dropped
    c.send(frame(op_text, "first") + frame(op_text, "second") + frame(op_ping, "ping") + frame(op_bin, "third"));
    auto close = read_frame(c);
    REQUIRE(close);
    CHECK(close->opcode == op_close);
    c.send(frame(op_close, close_payload(1000)));
    CHECK(c.at_eof());
    // the server still parses the rest of the read after it sent its close frame: stop it before checking
    server->server.getDispatcher().removeRoute(route);
    server.reset();
    CHECK(handler.messages == 1);
    CHECK(handler.pings == 0);
    CHECK(handler.closes == 1);
    CHECK(handler.after_close == 0);
}

TEST_CASE("auto ping detects dead peers", "[Server][Websocket]") {
    struct PingHandler : EchoHandler {
        std::chrono::milliseconds interval, timeout;
        PingHandler(std::chrono::milliseconds i, std::chrono::milliseconds t) : interval{i}, timeout{t} {}
        void onOpen(cndl::Request const&, cndl::Websocket& ws) { ws.setAutoPing(interval, timeout); }
    };
    using namespace std::chrono_literals;

    SECTION("a peer that does not answer, the ping interval is shorter than the timeout") {
        PingHandler handler{50ms, 300ms}; // every ping used to restart the timeout
        auto server = std::make_unique<TestServer>();
        cndl::WSRoute<PingHandler> route{std::regex{"/ping"}, handler};
        server->server.getDispatcher().addRoute(route);
        Client c{server->port};
        c.send(upgrade_request(ws_key, "/ping"));
        auto r = c.read_response();
        REQUIRE(r);
        REQUIRE(r->status == 101);
        auto start = std::chrono::steady_clock::now();
        int pings{0};
        std::optional<Frame> f;
        while (pings < 100 and (f = read_frame(c)) and f->opcode == op_ping) {
            ++pings; // never answered
        }
        REQUIRE(f);
        CHECK(f->opcode == op_close);
        CHECK(f->payload.substr(2) == "ping timeout");
        CHECK(pings == 1); // no further pings while waiting for the pong
        CHECK(std::chrono::steady_clock::now() - start < 2s);
        server->server.getDispatcher().removeRoute(route);
    }

    SECTION("a peer that answers is kept") {
        PingHandler handler{50ms, 300ms};
        auto server = std::make_unique<TestServer>();
        cndl::WSRoute<PingHandler> route{std::regex{"/ping"}, handler};
        server->server.getDispatcher().addRoute(route);
        Client c{server->port};
        c.send(upgrade_request(ws_key, "/ping"));
        auto r = c.read_response();
        REQUIRE(r);
        REQUIRE(r->status == 101);
        for (int i{0}; i < 15; ++i) { // 15 pings take longer than the timeout
            auto ping = read_frame(c);
            REQUIRE(ping);
            REQUIRE(ping->opcode == op_ping);
            c.send(frame(op_pong, ping->payload));
        }
        CHECK(handler.closes == 0);
        server->server.getDispatcher().removeRoute(route);
    }

    SECTION("a peer that does not read") {
        PingHandler handler{50ms, 200ms};
        auto server = std::make_unique<TestServer>(cndl::Limits{.max_queued_output = 64 * 1024, .close_timeout = 200ms});
        cndl::WSRoute<PingHandler> route{std::regex{"/ping"}, handler};
        server->server.getDispatcher().addRoute(route);
        Client c{server->port, 4 * 1024};
        c.send(upgrade_request(ws_key, "/ping"));
        auto r = c.read_response();
        REQUIRE(r);
        REQUIRE(r->status == 101);
        // fill the server's output queue with echoes that are never read; the pings stay queued behind them
        std::thread writer{[&] {
            try {
                for (int i{0}; i < 64; ++i) {
                    c.send(frame(op_bin, std::string(16 * 1024, 'x')));
                }
            } catch (...) {
            }
        }};
        std::this_thread::sleep_for(1500ms);
        CHECK(handler.closes == 1);
        // the server has given up the connection: reading ends with EOF or a reset, not with the client's timeout
        auto start = std::chrono::steady_clock::now();
        ssize_t res;
        while ((res = c.fill()) > 0) {
            c.buffer.clear();
        }
        int const err = errno;
        CHECK((res == 0 or err == ECONNRESET));
        CHECK(std::chrono::steady_clock::now() - start < 3s);
        ::shutdown(c.fd, SHUT_RDWR);
        writer.join();
        server->server.getDispatcher().removeRoute(route);
    }
}

TEST_CASE("lingering close", "[Server]") {
    using namespace std::chrono_literals;
    SECTION("the rest of a refused upload does not reset the connection") {
        TestServer server{{.max_body_size = 1024}};
        Client c{server.port};
        // the body is refused (413) while the client is still sending it
        std::atomic<bool> send_failed{false};
        std::thread writer{[&] {
            try {
                c.send("POST /x HTTP/1.1\r\nHost: test\r\nContent-Length: 4000000\r\n\r\n" + std::string(4000000, 'x'));
            } catch (...) {
                send_failed = true;
            }
        }};
        auto r = c.read_response();
        writer.join();
        REQUIRE(r);
        CHECK(r->status == 413);
        CHECK(r->headers["connection"] == "close");
        CHECK(c.at_eof());
        CHECK_FALSE(send_failed); // the server drained the upload instead of resetting the connection
    }
    SECTION("a client that does not close is dropped after the close timeout") {
        TestServer server{{.close_timeout = 200ms}};
        Client c{server.port};
        c.send(get("/x", "Connection: close\r\n"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(c.at_eof());
        // the client keeps its side open; once the server has closed, sending more data fails
        bool failed = false;
        for (int i{0}; i < 20 and not failed; ++i) {
            std::this_thread::sleep_for(100ms);
            failed = ::send(c.fd, "x", 1, MSG_NOSIGNAL) < 0;
        }
        CHECK(failed);
    }
}

TEST_CASE("the error body generator can be replaced while serving", "[Server]") {
    TestServer server{{}, 2};
    std::atomic<bool> stop{false};
    std::atomic<int> failures{0};
    std::thread load{[&] { // requests that end in 404 while the generator is replaced
        try {
            Client c{server.port};
            while (not stop) {
                c.send(get("/not/found"));
                auto r = c.read_response();
                if (not r or r->status != 404) {
                    ++failures;
                }
            }
        } catch (...) {
            ++failures;
        }
    }};
    for (int i{0}; i < 100; ++i) {
        server.server.getDispatcher().setErrorBodyGenerator([i](int code, std::string_view) {
            return "error " + std::to_string(code) + " from generator " + std::to_string(i);
        });
    }
    stop = true;
    load.join();
    CHECK(failures == 0);

    Client c{server.port};
    c.send(get("/not/found"));
    auto r = c.read_response();
    REQUIRE(r);
    CHECK(r->body == "error 404 from generator 99");
    c.send(get("/still_routed")); // the routes are kept
    r = c.read_response();
    REQUIRE(r);
    CHECK(r->body == "still_routed");
}

TEST_CASE("only valid frames can be sent", "[Server][Websocket]") {
    struct Sender : cndl::WebsocketHandler {
        std::atomic<int> refused{0};
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            using Op = cndl::Websocket::OpCode;
            auto bytes = [](std::string_view s) { return BinMessage{reinterpret_cast<std::byte const*>(s.data()), s.size()}; };
            auto refuses = [&](auto f) {
                try {
                    f();
                } catch (std::invalid_argument const&) {
                    ++refused;
                }
            };
            refuses([&] { ws.send(bytes("\x03\xe8"), Op::close); });
            refuses([&] { ws.send(bytes("x"), static_cast<Op>(0x3)); });
            refuses([&] { ws.send(bytes("x"), Op::ping, false); });
            refuses([&] { ws.send(bytes(std::string(126, 'x')), Op::pong); });
            // a fragmented message is fine
            ws.send(bytes("frag"), Op::text, false);
            ws.send(bytes("ment"), Op::continuation, true);
        }
    };
    Sender handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Sender> route{std::regex{"/sender"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/sender"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    c.send(frame(op_text, "go"));
    auto first = read_frame(c);
    REQUIRE(first);
    CHECK(first->opcode == op_text); // no close frame (or anything else) went out before
    CHECK_FALSE(first->fin);
    CHECK(first->payload == "frag");
    auto second = read_frame(c);
    REQUIRE(second);
    CHECK(second->opcode == op_cont);
    CHECK(second->fin);
    CHECK(handler.refused == 4);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("a frame sent together with the upgrade request", "[Server][Websocket]") {
    TestServer server;
    Client c{server.port};
    // one write: the upgrade request and a first frame (a client should wait for the 101, but it must not get lost)
    c.send(upgrade_request() + frame(op_text, "early"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    auto echo = read_frame(c); // no further data is sent
    REQUIRE(echo);
    CHECK(echo->payload == "early");
}

TEST_CASE("nothing is sent after the close frame", "[Server][Websocket]") {
    // onMessage sends a burst on the IO thread while another thread closes the websocket
    struct Burst : cndl::WebsocketHandler {
        std::recursive_mutex mutex; // recursive: close() calls onClose
        cndl::Websocket* open{nullptr};
        std::atomic<bool> sending{false};
        void onOpen(cndl::Request const&, cndl::Websocket& ws) {
            std::lock_guard lock{mutex};
            open = &ws;
        }
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            std::string const big(1024 * 1024, 'x');
            for (int i{0}; i < 16; ++i) {
                if (i == 8) {
                    // output is queued by now (more than the kernel's send buffer, the client has a small receive buffer)
                    sending = true;
                }
                ws.send(TextMessage{big});
            }
        }
        void onClose(cndl::Websocket&) override {
            std::lock_guard lock{mutex};
            open = nullptr;
        }
        void close() {
            std::lock_guard lock{mutex};
            if (open) {
                open->close();
            }
        }
    };
    Burst handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Burst> route{std::regex{"/burst"}, handler};
    server->server.getDispatcher().addRoute(route);
    for (int round{0}; round < 10; ++round) {
        CAPTURE(round);
        handler.sending = false;
        Client c{server->port, 4096}; // a small receive buffer: the output is queued, the race happens in the queue
        c.send(upgrade_request(ws_key, "/burst"));
        auto r = c.read_response();
        REQUIRE(r);
        REQUIRE(r->status == 101);
        c.send(frame(op_text, "go"));
        while (not handler.sending) {
            std::this_thread::yield();
        }
        handler.close();
        bool close_seen = false;
        while (auto f = read_frame(c)) {
            if (f->opcode == op_close) {
                close_seen = true;
                break;
            }
        }
        CHECK(close_seen);
        CHECK(c.at_eof()); // not even a part of a frame follows the close frame
    }
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("the after-sent callback of send may send again", "[Server][Websocket]") {
    struct Chained : cndl::WebsocketHandler {
        std::atomic<int> called{0};
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            // the callback is not called while send() holds its lock (it may send, close or take other locks)
            ws.send(TextMessage{"first"}, [this, &ws] {
                ++called;
                ws.send(TextMessage{"second"});
            });
        }
    };
    Chained handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Chained> route{std::regex{"/chained"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/chained"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    c.send(frame(op_text, "go"));
    auto first = read_frame(c);
    REQUIRE(first);
    CHECK(first->payload == "first");
    auto second = read_frame(c);
    REQUIRE(second);
    CHECK(second->payload == "second");
    CHECK(handler.called == 1);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("an exception from an after-sent callback closes only that connection", "[Server][Websocket]") {
    struct Throwing : cndl::WebsocketHandler {
        std::atomic<int> closes{0};
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            // too big to be sent right away: the callback is called by the IO loop, once the rest was flushed
            ws.send(BinMessage{big.data(), big.size()}, [] { throw std::runtime_error{"after-sent failed"}; });
        }
        void onClose(cndl::Websocket&) override { ++closes; }
        std::vector<std::byte> big = std::vector<std::byte>(8 * 1024 * 1024, std::byte{'x'});
    };
    Throwing handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Throwing> route{std::regex{"/throwing"}, handler};
    server->server.getDispatcher().addRoute(route);
    {
        Client c{server->port};
        c.send(upgrade_request(ws_key, "/throwing"));
        auto r = c.read_response();
        REQUIRE(r);
        REQUIRE(r->status == 101);
        c.send(frame(op_text, "go"));
        auto f = read_frame(c);
        REQUIRE(f);
        CHECK(f->payload.size() == handler.big.size());
        CHECK(c.at_eof()); // the connection was closed
        CHECK(handler.closes == 1);
    }
    // the IO loop is still running and serves other connections
    Client other{server->port};
    other.send(get("/still"));
    auto r = other.read_response();
    REQUIRE(r);
    CHECK(r->body == "still");
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("multipart bodies are recognized independent of case", "[Server]") {
    auto server = std::make_unique<TestServer>();
    cndl::Route<cndl::OptResponse(cndl::Request const&)> route{std::regex{"/form/"}, [](cndl::Request const& request) -> cndl::OptResponse {
        auto it = request.header.body_args.find("f");
        if (it == request.header.body_args.end()) {
            return cndl::Response{std::string_view{"no f"}};
        }
        return cndl::Response{std::string_view{reinterpret_cast<char const*>(it->second.content.data()), it->second.content.size()}};
    }, {.methods={"POST"}}};
    server->server.getDispatcher().addRoute(route);
    auto const body = "--XyZ\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\nvalue\r\n--XyZ--\r\n"s;
    Client c{server->port};
    c.send("POST /form/ HTTP/1.1\r\nHost: test\r\nContent-Type: Multipart/Form-Data; Boundary=XyZ\r\n"
           "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    auto r = c.read_response();
    REQUIRE(r);
    CHECK(r->status == 200);
    CHECK(r->body == "value");
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("a multipart body with too many parts is refused", "[Server]") {
    cndl::Limits limits;
    limits.max_multipart_parts = 5;
    auto server = std::make_unique<TestServer>(limits);
    cndl::Route<cndl::OptResponse(cndl::Request const&)> route{std::regex{"/form/"}, [](cndl::Request const& request) -> cndl::OptResponse {
        return cndl::Response{std::to_string(request.header.body_args.size())};
    }, {.methods={"POST"}}};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    auto post = [&](int parts) {
        std::string body;
        for (int i{0}; i < parts; ++i) {
            body += "--b\r\nContent-Disposition: form-data; name=\"p" + std::to_string(i) + "\"\r\n\r\nv\r\n";
        }
        body += "--b--\r\n";
        c.send("POST /form/ HTTP/1.1\r\nHost: test\r\nContent-Type: multipart/form-data; boundary=b\r\n"
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
        return c.read_response();
    };
    auto ok = post(5);
    REQUIRE(ok);
    CHECK(ok->status == 200);
    CHECK(ok->body == "5");
    auto refused = post(6); // the connection is still usable: the body was read completely
    REQUIRE(refused);
    CHECK(refused->status == 413);
    auto again = post(1);
    REQUIRE(again);
    CHECK(again->status == 200);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("closing a websocket whose output is still queued", "[Server][Websocket]") {
    using namespace std::chrono_literals;
    static constexpr std::size_t big = 8 * 1024 * 1024;
    struct SendAndClose : cndl::WebsocketHandler {
        bool auto_ping{false};
        void onOpen(cndl::Request const&, cndl::Websocket& ws) {
            if (auto_ping) { // its first ping is due after the close, the pings are not answered anyway
                ws.setAutoPing(100ms, 200ms);
            }
        }
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            auto const message = std::string(big, 'x');
            ws.send(TextMessage{message});
            ws.close();
        }
    };
    SendAndClose handler; // outlives the server
    handler.auto_ping = GENERATE(false, true); // its timeout must not cut off the output after the close
    CAPTURE(handler.auto_ping);
    cndl::Limits limits;
    limits.close_timeout = 100ms;
    auto server = std::make_unique<TestServer>(limits);
    cndl::WSRoute<SendAndClose> route{std::regex{"/send-close"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port, 4096};
    c.send(upgrade_request(ws_key, "/send-close"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    c.send(frame(op_text, "go"));

    SECTION("a peer that does not read is dropped") {
        std::this_thread::sleep_for(1s);
        std::size_t received = c.buffer.size();
        for (ssize_t n; c.buffer.clear(), (n = c.fill()) > 0;) {
            received += n;
        }
        CHECK(received < big); // the queued rest was discarded
    }
    SECTION("a slow reader gets everything, also if it takes longer than the close timeout") {
        auto const start = std::chrono::steady_clock::now();
        while (c.buffer.size() < big) {
            auto n = c.fill();
            if (n <= 0) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds{n / 4}); // about 4 MB/s
        }
        CHECK(std::chrono::steady_clock::now() - start > 3 * limits.close_timeout);
        auto message = read_frame(c);
        REQUIRE(message);
        CHECK(message->payload.size() == big);
        auto close = read_frame(c);
        REQUIRE(close);
        CHECK(close->opcode == op_close);
    }
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("a long chain of sends from after-sent callbacks", "[Server][Websocket]") {
    static constexpr int count = 200'000;
    struct Streaming : cndl::WebsocketHandler {
        int sent{0};
        int depth{0};
        std::atomic<int> max_depth{0};
        void next(cndl::Websocket& ws) {
            if (sent++ < count) {
                ws.send(TextMessage{"x"}, [this, &ws] {
                    max_depth = std::max(max_depth.load(), ++depth);
                    next(ws);
                    --depth;
                });
            }
        }
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage) override { next(ws); }
    };
    Streaming handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Streaming> route{std::regex{"/streaming"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/streaming"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    c.send(frame(op_text, "go"));
    int received{0};
    while (received < count) {
        auto f = read_frame(c);
        if (not f or f->payload != "x") {
            break;
        }
        ++received;
    }
    CHECK(received == count);
    CHECK(handler.max_depth == 1); // the callbacks do not nest
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("listen while the IO threads are running", "[Server]") {
    TestServer server{{}, 4};
    int listened{0};
    int answered{0};
    for (int i{0}; i < 200; ++i) {
        int const port = free_port();
        for (auto const& host : simplyfile::getHosts("127.0.0.1", std::to_string(port))) {
            server.server.listen(host);
        }
        ++listened;
        Client c{port};
        c.send(get("/a"));
        if (not c.read_response()) {
            break; // do not wait for the timeout of all the others
        }
        ++answered;
    }
    CHECK(answered == listened);
}

TEST_CASE("a handler may close the connection", "[Server]") {
    auto server = std::make_unique<TestServer>();
    std::atomic<int> calls{0};
    cndl::Route<cndl::OptResponse(cndl::Request const&)> route{std::regex{"/bye/"}, [&](cndl::Request const&) -> cndl::OptResponse {
        ++calls;
        cndl::Response response{std::string_view{"bye"}};
        response.fields.emplace("connection", "Close"); // field names and the token are case-insensitive
        return response;
    }};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(get("/bye/") + get("/bye/"));
    auto r = c.read_response();
    REQUIRE(r);
    CHECK(r->body == "bye");
    CHECK(r->headers["connection"] == "close");
    CHECK(c.at_eof()); // the pipelined request is not answered
    CHECK(calls == 1);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("very large timeouts mean no timeout", "[Server]") {
    using namespace std::chrono_literals;
    constexpr auto none = std::chrono::milliseconds::max();
    cndl::Limits limits;
    SECTION("all of them") {
        limits.idle_timeout = limits.request_timeout = limits.close_timeout = none;
    }
    SECTION("the request timeout, with a short idle timeout") { // many ticks
        limits.idle_timeout    = 100ms;
        limits.request_timeout = none;
    }
    TestServer server{limits};
    CHECK(server.server.getLimits().request_timeout < none);
    Client c{server.port};
    // sent slowly (but never idle), longer than several ticks
    auto const request = get("/a");
    for (std::size_t i{0}; i < 6; ++i) {
        c.send(request.substr(i, 1));
        std::this_thread::sleep_for(50ms);
    }
    c.send(request.substr(6));
    auto r = c.read_response();
    REQUIRE(r);
    CHECK(r->body == "a");
}

namespace {
// uses up all file descriptors of the process, until destroyed
struct NoFreeFds {
    rlimit previous{};
    std::vector<int> fds;
    NoFreeFds() {
        ::getrlimit(RLIMIT_NOFILE, &previous);
        auto low     = previous;
        low.rlim_cur = std::min<rlim_t>(previous.rlim_cur, 256);
        ::setrlimit(RLIMIT_NOFILE, &low);
        for (int fd; (fd = ::dup(0)) >= 0;) {
            fds.push_back(fd);
        }
    }
    ~NoFreeFds() {
        for (int fd : fds) {
            ::close(fd);
        }
        ::setrlimit(RLIMIT_NOFILE, &previous);
    }
};
}

TEST_CASE("a websocket can be closed properly without free file descriptors", "[Server][Websocket]") {
    struct CloseOnRequest : cndl::WebsocketHandler {
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage message) override {
            if (std::get<TextMessage>(message) == "close") {
                ws.close();
            } else {
                ws.send(message);
            }
        }
    };
    CloseOnRequest handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<CloseOnRequest> route{std::regex{"/close-me"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/close-me"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    c.send(frame(op_text, "hi")); // after the echo the upgrade is complete, the http timer is gone
    REQUIRE(read_frame(c));
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    std::optional<Frame> close;
    {
        NoFreeFds no_fds;
        c.send(frame(op_text, "close"));
        close = read_frame(c);
    }
    REQUIRE(close);
    CHECK(close->opcode == op_close);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("errors before the request is complete respect HEAD and Connection: close", "[Server]") {
    TestServer server;
    Client c{server.port};

    SECTION("an overlong URL of a HEAD request") {
        c.send("HEAD /" + std::string(10 * 1024, 'a') + " HTTP/1.1\r\nHost: test\r\n\r\n");
        auto r = c.read_response(true);
        REQUIRE(r);
        CHECK(r->status == 414);
        CHECK(c.at_eof()); // no body
    }
    SECTION("an oversized body of a HEAD request") {
        c.send("HEAD /x HTTP/1.1\r\nHost: test\r\nContent-Length: 20000000\r\n\r\n");
        auto r = c.read_response(true);
        REQUIRE(r);
        CHECK(r->status == 413);
        CHECK(c.at_eof());
    }
    SECTION("a bad multipart body of a client that asks to close") {
        // the body arrives after the header
        c.send("POST /x HTTP/1.1\r\nHost: test\r\nConnection: close\r\nContent-Type: multipart/form-data; boundary=b\r\n"
               "Content-Length: 3\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        c.send("bad");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 400);
        CHECK(r->headers["connection"] == "close");
        CHECK(c.at_eof());
    }
}

TEST_CASE("after-sent callbacks are not called once the websocket is closed", "[Server][Websocket]") {
    static constexpr std::size_t size = 8 * 1024 * 1024; // more than the socket buffers hold: stays queued
    struct SendBig : cndl::WebsocketHandler {
        std::atomic<int> calls{0};
        std::atomic<bool> closed{false};
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage message) override {
            std::string const big(size, 'x');
            bool const close = std::get<TextMessage>(message) == "send and close";
            ws.send(TextMessage{big}, [this, &ws] {
                ++calls;
                ws.send(TextMessage{"next"}); // the websocket is gone by now if the client closed it
            });
            if (close) {
                ws.close();
            }
        }
        void onClose(cndl::Websocket&) override {
            closed = true;
        }
    };
    SendBig handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<SendBig> route{std::regex{"/big"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port, 4096};
    c.send(upgrade_request(ws_key, "/big"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);

    bool const client_closes = GENERATE(true, false);
    CAPTURE(client_closes);
    c.send(frame(op_text, client_closes ? "send" : "send and close"));
    if (client_closes) {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        c.send(frame(op_close, "\x03\xe8"));
    }
    auto message = read_frame(c); // the queued message is still sent as a whole
    REQUIRE(message);
    CHECK(message->payload.size() == size);
    auto close = read_frame(c);
    REQUIRE(close);
    CHECK(close->opcode == op_close);
    CHECK(handler.closed);
    CHECK(handler.calls == 0);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("very large auto ping values mean never", "[Server][Websocket]") {
    using namespace std::chrono_literals;
    struct Pinging : cndl::WebsocketHandler {
        std::chrono::milliseconds interval{};
        void onOpen(cndl::Request const&, cndl::Websocket& ws) {
            ws.setAutoPing(interval, std::chrono::milliseconds::max());
        }
        void onMessage(cndl::Websocket& ws, AnyMessage message) override {
            ws.send(message);
        }
    };
    Pinging handler; // outlives the server
    // a huge timeout with a ping that is due soon, and a huge interval
    handler.interval = GENERATE(std::chrono::milliseconds{20}, std::chrono::milliseconds::max());
    CAPTURE(handler.interval.count());
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Pinging> route{std::regex{"/pinging"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/pinging"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);

    std::this_thread::sleep_for(100ms); // the ping is not answered
    c.send(frame(op_text, "still open"));
    auto reply = read_frame(c);
    if (reply and reply->payload == "ping?") {
        reply = read_frame(c);
    }
    REQUIRE(reply);
    CHECK(reply->opcode == op_text);
    CHECK(reply->payload == "still open");
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("websocket messages are not handled while too much output is queued", "[Server][Websocket]") {
    static constexpr std::size_t reply_size = 256 * 1024;
    static constexpr int messages = 100;
    struct Replying : cndl::WebsocketHandler {
        std::atomic<int> handled{0};
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            ++handled;
            std::string const reply(reply_size, 'x');
            ws.send(TextMessage{reply});
        }
    };
    Replying handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Replying> route{std::regex{"/replying"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port, 4096};
    c.send(upgrade_request(ws_key, "/replying"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);

    std::string all;
    for (int i{0}; i < messages; ++i) {
        all += frame(op_text, "x");
    }
    c.send(all); // small enough to arrive at once
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    CHECK(handler.handled < messages / 2); // limited by the queue and the socket buffers

    // the rest is handled as the client reads, without it sending anything more
    int replies{0};
    for (; replies < messages; ++replies) {
        auto reply = read_frame(c);
        if (not reply or reply->payload.size() != reply_size) {
            break;
        }
    }
    CHECK(replies == messages);
    CHECK(handler.handled == messages);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("a slowly but steadily reading client gets the whole response", "[Server]") {
    using namespace std::chrono_literals;
    static constexpr std::size_t size = 16 * 1024 * 1024;
    cndl::Limits limits;
    limits.idle_timeout = 400ms;
    auto server = std::make_unique<TestServer>(limits);
    cndl::Route<cndl::OptResponse(cndl::Request const&)> route{std::regex{"/huge/"}, [](cndl::Request const&) -> cndl::OptResponse {
        return cndl::Response{std::string(size, 'h')};
    }};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port, 4096};
    c.send(get("/huge/"));
    // about 500 kB/s: much longer than idle_timeout passes before the server's socket is reported writable again
    for (auto const start = std::chrono::steady_clock::now(); std::chrono::steady_clock::now() - start < 2500ms;) {
        char buf[10 * 1024];
        auto const r = ::recv(c.fd, buf, sizeof(buf), 0);
        REQUIRE(r > 0);
        c.buffer.append(buf, r);
        std::this_thread::sleep_for(20ms);
    }
    auto response = c.read_response();
    REQUIRE(response);
    CHECK(response->body.size() == size);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("a handler may take longer than the timeouts", "[Server]") {
    using namespace std::chrono_literals;
    cndl::Limits limits;
    limits.idle_timeout    = 200ms;
    limits.request_timeout = 200ms;
    auto server = std::make_unique<TestServer>(limits, 4); // the timer fires while the handler runs
    cndl::Route<cndl::OptResponse(cndl::Request const&)> route{std::regex{"/late/"}, [](cndl::Request const&) -> cndl::OptResponse {
        std::this_thread::sleep_for(800ms);
        return cndl::Response{std::string_view{"late"}};
    }};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(get("/late/"));
    auto response = c.read_response();
    REQUIRE(response);
    CHECK(response->body == "late");
    CHECK(c.at_eof()); // the timeouts apply again afterwards
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("content types and upgrade offers that are left alone", "[Server]") {
    TestServer server;
    Client c{server.port};

    SECTION("an empty Content-Type") {
        c.send(get("/a", "Content-Type:\r\n"));
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 200);
    }
    SECTION("a multipart body that is no form data goes to the handler as is") {
        std::string const body = "--b\r\nContent-Type: text/plain\r\n\r\nhi\r\n--b--\r\n";
        c.send("POST /x HTTP/1.1\r\nHost: test\r\nContent-Type: multipart/mixed; boundary=b\r\nContent-Length: "
               + std::to_string(body.size()) + "\r\n\r\n" + body);
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 200);
        CHECK(r->body == "x:" + body);
    }
    SECTION("an unroutable request offering another upgrade is refused before its body") {
        c.send("POST /not/routed HTTP/1.1\r\nHost: test\r\nConnection: Upgrade\r\nUpgrade: h2c\r\n"
               "Expect: 100-continue\r\nContent-Length: 2\r\n\r\n");
        auto r = c.read_response();
        REQUIRE(r);
        CHECK(r->status == 404);
    }
}

TEST_CASE("an endless stream from after-sent callbacks does not block the connection's input", "[Server][Websocket]") {
    using namespace std::chrono_literals;
    struct Endless : cndl::WebsocketHandler {
        std::string const chunk = std::string(100, 'x'); // small: sent right away, as long as the peer keeps up
        std::atomic<bool> stop{false};
        std::atomic<bool> closed{false};
        void pump(cndl::Websocket& ws) {
            if (not stop) {
                ws.send(TextMessage{chunk}, [this, &ws] { pump(ws); });
            }
        }
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage) override { pump(ws); }
        void onClose(cndl::Websocket&) override { closed = true; }
    };
    Endless handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Endless> route{std::regex{"/endless"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/endless"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);

    c.send(frame(op_text, "go"));
    std::atomic<bool> stop_reading{false};
    std::thread reader{[&] { // keeps up with the stream
        char buf[65536];
        while (not stop_reading and ::recv(c.fd, buf, sizeof(buf), 0) > 0) {
        }
    }};
    std::this_thread::sleep_for(100ms);
    c.send(frame(op_close, "\x03\xe8")); // the server has to read this while it is streaming
    for (auto const start = std::chrono::steady_clock::now(); not handler.closed and std::chrono::steady_clock::now() - start < 3s;) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(handler.closed);
    handler.stop = true; // else the stream goes on, if it was not stopped
    stop_reading = true;
    reader.join();
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("auto ping does not drop a peer that is receiving a large message", "[Server][Websocket]") {
    using namespace std::chrono_literals;
    static constexpr std::size_t size = 8 * 1024 * 1024;
    struct BigAndPinging : cndl::WebsocketHandler {
        void onOpen(cndl::Request const&, cndl::Websocket& ws) { ws.setAutoPing(50ms, 300ms); }
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            std::string const big(size, 'x');
            ws.send(TextMessage{big});
        }
    };
    BigAndPinging handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<BigAndPinging> route{std::regex{"/big-ping"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port, 4096};
    c.send(upgrade_request(ws_key, "/big-ping"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    c.send(frame(op_text, "go"));

    // receives steadily (about 4 MB/s, the transfer takes longer than the ping timeout) and answers no ping
    std::size_t total = c.buffer.size();
    char buf[16 * 1024];
    while (total < size + 10) { // the frame header is 10 bytes
        auto const n = ::recv(c.fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        total += n;
        std::this_thread::sleep_for(std::chrono::microseconds{n / 4});
    }
    CHECK(total >= size + 10);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("small websocket messages in a row are not delayed", "[Server][Websocket]") {
    using namespace std::chrono_literals;
    struct Twice : cndl::WebsocketHandler {
        void onOpen(cndl::Request const&, cndl::Websocket&) {}
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            ws.send(TextMessage{"a"});
            ws.send(TextMessage{"b"}); // would wait for the peer's ACK of "a" with Nagle's algorithm
        }
    };
    Twice handler; // outlives the server
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Twice> route{std::regex{"/twice"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/twice"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);

    constexpr int rounds = 10;
    auto const start = std::chrono::steady_clock::now();
    for (int i{0}; i < rounds; ++i) {
        c.send(frame(op_text, "x"));
        auto first = read_frame(c);
        auto second = read_frame(c);
        REQUIRE(first);
        REQUIRE(second);
    }
    // about 40 ms per round (400 ms) with the delay, well below a millisecond without
    CHECK(std::chrono::steady_clock::now() - start < 300ms);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("the exception observer also sees what websocket handlers throw", "[Server][Websocket]") {
    struct Faulty : cndl::WebsocketHandler {
        std::string what; // which callback throws
        bool canOpen(cndl::Request const&) {
            if (what == "canOpen") {
                throw std::runtime_error{"canOpen failed"};
            }
            return true;
        }
        void onOpen(cndl::Request const&, cndl::Websocket&) {
            if (what == "onOpen") {
                throw std::runtime_error{"onOpen failed"};
            }
        }
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            if (what == "onMessage") {
                throw std::runtime_error{"onMessage failed"};
            }
            if (what == "after-sent") {
                // too big to be sent right away: the callback is called by the IO loop
                ws.send(BinMessage{big.data(), big.size()}, [] { throw std::runtime_error{"after-sent failed"}; });
            }
        }
        void onClose(cndl::Websocket&) override {
            if (what == "onClose") {
                throw std::runtime_error{"onClose failed"};
            }
        }
        std::vector<std::byte> big = std::vector<std::byte>(8 * 1024 * 1024, std::byte{'x'});
    };
    Faulty handler; // outlives the server
    handler.what = GENERATE("canOpen", "onOpen", "onMessage", "onClose", "after-sent");
    CAPTURE(handler.what);
    auto server = std::make_unique<TestServer>();
    cndl::WSRoute<Faulty> route{std::regex{"/faulty"}, handler};
    server->server.getDispatcher().addRoute(route);

    std::mutex mutex;
    std::vector<std::string> seen;
    server->server.getDispatcher().setExceptionObserver([&](cndl::Request const& request, std::exception_ptr e) {
        try {
            std::rethrow_exception(e);
        } catch (std::exception const& ex) {
            std::lock_guard lock{mutex};
            seen.push_back(request.header.resource + "?" + std::string{request.header.url_args.contains("x") ? "x" : ""} + ": " + ex.what());
        }
    });
    {
        Client c{server->port};
        c.send(upgrade_request(ws_key, "/faulty?x=1"));
        auto r = c.read_response();
        REQUIRE(r);
        if (handler.what == "canOpen") {
            CHECK(r->status == 500);
        } else {
            REQUIRE(r->status == 101);
            c.send(frame(op_text, "go"));
            if (handler.what == "onClose") {
                c.send(frame(op_close, "\x03\xe8"));
            }
            for (int i{0}; i < 3 and read_frame(c); ++i) {
            }
        }
    }
    // the observer may be called a moment after the client saw the result
    for (int i{0}; i < 100; ++i) {
        {
            std::lock_guard lock{mutex};
            if (not seen.empty()) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    std::lock_guard lock{mutex};
    REQUIRE(seen.size() >= 1);
    CHECK(seen.front() == "/faulty?x: " + handler.what + " failed");
    server->server.getDispatcher().setExceptionObserver({});
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("setAutoPing under an application lock does not deadlock with the ping timeout", "[Server][Websocket]") {
    using namespace std::chrono_literals;
    struct Locking : cndl::WebsocketHandler {
        std::mutex mutex;
        std::atomic<int> closes{0}, rearmed{0};
        void onOpen(cndl::Request const&, cndl::Websocket& ws) { ws.setAutoPing(10ms, 50ms); }
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            std::lock_guard lock{mutex};
            std::this_thread::sleep_for(200ms); // the ping timeout runs out, its callback waits in onClose for the lock
            ws.setAutoPing(1h, 50ms);
            ++rearmed;
        }
        void onClose(cndl::Websocket&) override { std::lock_guard lock{mutex}; ++closes; }
    };
    Locking handler; // outlives the server
    auto server = std::make_unique<TestServer>(cndl::Limits{}, 2); // the timer and the handler run at the same time
    cndl::WSRoute<Locking> route{std::regex{"/locking"}, handler};
    server->server.getDispatcher().addRoute(route);
    Client c{server->port};
    c.send(upgrade_request(ws_key, "/locking"));
    auto r = c.read_response();
    REQUIRE(r);
    REQUIRE(r->status == 101);
    std::this_thread::sleep_for(20ms);
    c.send(frame(op_text, "go"));
    for (int i{0}; i < 200 and handler.closes == 0; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(handler.rearmed == 1);
    CHECK(handler.closes == 1);
    Client other{server->port}; // the IO threads are not stuck
    other.send(get("/still"));
    auto o = other.read_response();
    REQUIRE(o);
    server->server.getDispatcher().removeRoute(route);
}

TEST_CASE("destroying a websocket while a replaced auto ping callback still runs", "[Server][Websocket]") {
    using namespace std::chrono_literals;
    // the timeout callback of the first auto ping blocks in onClose; the application replaces the auto ping meanwhile
    // (without waiting for it) and the peer goes away, so the Websocket is destroyed while the callback runs on
    struct Racing : cndl::WebsocketHandler {
        std::mutex mutex;
        std::atomic<int> closes{0};
        void onOpen(cndl::Request const&, cndl::Websocket& ws) { ws.setAutoPing(10ms, 50ms); }
        void onMessage(cndl::Websocket& ws, AnyMessage) override {
            std::lock_guard lock{mutex};
            std::this_thread::sleep_for(200ms);
            ws.setAutoPing(1h, 1h);
        }
        void onClose(cndl::Websocket&) override { std::lock_guard lock{mutex}; ++closes; }
    };
    Racing handler; // outlives the server
    auto server = std::make_unique<TestServer>(cndl::Limits{}, 3);
    cndl::WSRoute<Racing> route{std::regex{"/racing"}, handler};
    server->server.getDispatcher().addRoute(route);
    {
        Client c{server->port};
        c.send(upgrade_request(ws_key, "/racing"));
        auto r = c.read_response();
        REQUIRE(r);
        REQUIRE(r->status == 101);
        std::this_thread::sleep_for(20ms);
        c.send(frame(op_text, "go"));
        for (int i{0}; i < 200 and handler.closes == 0; ++i) {
            std::this_thread::sleep_for(10ms);
        }
    }
    CHECK(handler.closes == 1);
    server->server.getDispatcher().removeRoute(route);
}
