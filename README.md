<!-- SPDX-FileCopyrightText: 2020 Lutz Freitag
     SPDX-License-Identifier: CC-BY-4.0 -->
# CNDL

cndl strives to be an easy to embed C++ webserver solution.
One aim of this project was to have an as-close-to-flask-as-possible feel.
Other aspects (like the handling of websockets) is roughly based on tornado's.

This is how the use of cndl looks:
~~~C++
#include <iostream>
#include <cndl/Route.h>
#include <cndl/Server.h>
#include <simplyfile/socket/Host.h>

using namespace std::literals::string_view_literals;

cndl::GlobalRoute a_route {R"(/(.+)/?)", [](cndl::Request const&, std::string_view arg) -> cndl::OptResponse {
    // arg will have the value of the capture in the regex
    return "<html><head></head><body><h1>cndl rocks</h1></body></html>"sv;
}, {.methods={"GET", "POST"}}};

struct : cndl::WebsocketHandler {
    using Websocket = cndl::Websocket;
    using Request = cndl::Request;
    void onMessage([[maybe_unused]] Websocket& ws, [[maybe_unused]] AnyMessage msg) override {
        if (std::holds_alternative<TextMessage>(msg)) {
            std::cout << std::get<TextMessage>(msg) << std::endl;
        }
        ws.send(msg);
    }

    bool canOpen(Request const& request, [[maybe_unused]] int magic) {
        std::cout << "socket connection request " << std::endl;
        return true;
    }

    void onOpen([[maybe_unused]] Request const& request, [[maybe_unused]] Websocket& ws, [[maybe_unused]] int magic) {
        std::cout << "socket connected " << request.header.url << std::endl;
    }

    void onClose([[maybe_unused]] Websocket& ws) override {
        std::cout << "socket closed" << std::endl;
    }
} echo_handler{};

int main() {
    // GlobalRoutes (like a_route above) are registered on the global server, so serve that one
    auto& server = cndl::Server::getGlobalServer();
    auto& epoll  = server.getEpoll();
    for (auto host : simplyfile::getHosts("localhost", "8080")) {
        server.listen(host); // listen on localhost (ipv4 and ipv6 if available)
    }

    cndl::WSRoute wsroute{std::regex{R"(/(\d+)/)"}, echo_handler}; // route requests to /[number]/ to the echo_handler (onOpen will be called with the value of [number])
    server.getDispatcher().addRoute(wsroute); // hook the route to the server (you can have multiple routes from a single endpoint) 
    // run the server's ioloop (epoll). call this from as many threads as you like
    for (;;) {
        epoll.work();
    }
    return 0;
}
~~~

## Building and testing

Requirements: CMake 3.30 or newer, a C++23 compiler (e.g. GCC 14).
The other dependencies ([simplyfile](https://github.com/SGSSGene/simplyfile), and Catch2 for the tests) are
fetched by CMake via CPM.

~~~sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
~~~

The tests and the example (`build/example_cndl`, serving on `localhost:8080`) are built when cndl is the top level
project; set `-DCNDL_BUILD_TEST=OFF` to skip them. New files in `src/test_cndl` are picked up when CMake is
configured again.

## Routing

An HTTP request goes to the route whose regex matches the whole path and whose methods include the request's (`HEAD`
is served by `GET` routes); if several match, the most specific one wins (the one whose capture groups match the
fewest characters). The capture groups become the handler's parameters: `std::string`, `std::string_view` or any
number type (`int`, `unsigned`, `std::size_t`, `double`, ...); a capture that does not convert gives 404.
Routes match the percent-decoded path. A request whose path contains an encoded slash (`%2F`) is refused with 400, so a
capture can never contain more segments than the pattern allows; in the query string it is ordinary data.
A websocket upgrade goes to the first `WSRoute`, in the order they were added, whose regex matches and whose
`canOpen` accepts it. Websocket subprotocols (`Sec-WebSocket-Protocol`) are not supported: the upgrade response never
names one, and browsers refuse a connection for which the client asked for a subprotocol.

Websocket upgrades are **not** checked against the `Origin` header: browsers send cookies with a cross-site websocket
upgrade, so a page of any site could open a connection with the user's credentials (cross-site WebSocket hijacking).
Check it in `canOpen`, which gets the complete upgrade request (`onOpen` and the later callbacks only see the method,
path, URL and URL arguments), and refuse with `false`, e.g.
`auto origin = request.header.fields.find("origin"); return origin != request.header.fields.end() and origin->second == "https://example.org";`
(clients that are no browsers send no `Origin`).

## Request bodies

A request body needs a `Content-Length`; a request with a `Transfer-Encoding` (e.g. `chunked`, as sent by clients that
stream a body of unknown length) is answered with 501, and the connection is closed. Responses are always sent whole,
with a `Content-Length`.

## Limits and timeouts

Each `cndl::Server` has `cndl::Limits` (`src/cndl/Limits.h`): maximum header, URL, body and websocket message sizes, the number of parts of a multipart body,
the amount of queued output after which reading pauses, and the idle, request and websocket close timeouts.
Change them with `server.setLimits(...)`; they apply to connections accepted afterwards.

## Threading and lifetimes

- **IO threads**: `epoll.work()` may be called from as many threads as you like. All callbacks run on the thread that
  handles the connection's event: route handlers, and the websocket handler's `canOpen`, `onOpen`, `onMessage`,
  `onPing`, `onPong` and `onClose`. Callbacks of different connections run concurrently, so handlers must be thread
  safe, and a handler that blocks also blocks that IO thread.
- **Sending from other threads**: `Websocket::send()`, `ping()` and `close()` may be called from any thread until
  the handler's `onClose(ws)` has returned. `onClose` is called exactly once; it runs on an IO thread, or
  synchronously in the thread that calls `close()`. After `onClose` the `Websocket` may be destroyed at any time. A
  safe pattern: keep the open websockets in a container guarded by a mutex, send while holding that mutex, and remove
  the websocket under the same mutex in `onClose` (use a recursive mutex if `close()` is called while holding it).
  `Websocket::setAutoPing()` is the exception: call it only from `onOpen`, `onMessage`, `onPing` or `onPong`.
- **Server and Dispatcher**: a `Server` (and its `Dispatcher`) must outlive all of its connections, and the
  `simplyfile::Epoll` must outlive the `Server`. Stop calling `epoll.work()` and let the connections end before
  destroying them. Log what route handlers throw with `server.getDispatcher().setExceptionObserver(...)`: the client only gets a
  generic 500. It also sees what websocket handlers and after-sent callbacks throw (the websocket is closed with 1011),
  with the upgrade request without header fields and cookies. Set the error page generator with `server.getDispatcher().setErrorBodyGenerator(...)` (also while
  serving); do not assign a new `Dispatcher` to a `Server`'s.
- **Routes**: `removeRoute()` waits until running handlers of that route have returned, so a route may be destroyed
  right after it. A route may also remove itself from within its own handler (or `canOpen`/`onOpen`), but then
  `removeRoute()` does not wait, not even for other threads running the same route: do not destroy it there. Before
  destroying it later, call `removeRoute()` again from outside its handlers, which waits. A handler must not remove *another* route
  either: that waits for the other route's running handlers, so two routes that remove each other from their handlers
  can deadlock. A `WebsocketHandler` given
  to a `WSRoute` must outlive the websockets it handles, unless it is passed to `Websocket::setHandler` as a
  `std::shared_ptr`.

A slightly more elaborate example can be found [here](https://github.com/nerdmaennchen/cndl/blob/demo/src/demo.cpp).
The example also employs [qrqma](https://github.com/nerdmaennchen/qrqma) and [sargparse](https://github.com/gottliebtfreitag/sargparse).
