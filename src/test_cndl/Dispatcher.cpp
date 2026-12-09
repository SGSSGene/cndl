// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/Dispatcher.h>
#include <cndl/Route.h>
#include <cndl/WSRoute.h>

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
std::string body(cndl::Response const& r) {
    return {reinterpret_cast<char const*>(r.message_body->data()), r.message_body->size()};
}
}

TEST_CASE("500 responses use the configured error body generator", "[Dispatcher]") {
    cndl::Dispatcher dispatcher{[](int code, std::string_view) { return "custom " + std::to_string(code); }};
    cndl::Route throwing{std::regex{"/throw"}, [](cndl::Request const&) -> cndl::OptResponse {
        throw std::runtime_error{"secret detail"};
    }};
    dispatcher.addRoute(throwing);

    cndl::Request request;
    request.header.method   = "GET";
    request.header.resource = "/throw";
    auto response = dispatcher.route(request);
    CHECK(response.status_code == 500);
    REQUIRE(response.message_body);
    CHECK(body(response) == "custom 500");
}

namespace {
cndl::Request ws_request(std::string resource) {
    cndl::Request request;
    request.header.method   = "GET";
    request.header.resource = std::move(resource);
    return request;
}
}

TEST_CASE("canOpen may add and remove websocket routes", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    struct Other : cndl::WebsocketHandler {} other_handler;
    cndl::WSRoute other{std::regex{"/other"}, other_handler};

    struct Handler : cndl::WebsocketHandler {
        cndl::Dispatcher* dispatcher;
        cndl::WSRouteBase* other;
        bool canOpen(cndl::Request const&) {
            dispatcher->addRoute(*other); // deadlocked while routeWS held its lock
            dispatcher->removeRoute(*other);
            return true;
        }
    } handler;
    handler.dispatcher = &dispatcher;
    handler.other      = &other;
    cndl::WSRoute route{std::regex{"/ws"}, handler};
    dispatcher.addRoute(route);

    bool accepted = false;
    dispatcher.routeWS(ws_request("/ws"), [&](cndl::WSRouteBase& r) { accepted = &r == &route; });
    CHECK(accepted);
    CHECK_THROWS_AS(dispatcher.routeWS(ws_request("/none"), [](cndl::WSRouteBase&) {}), cndl::Error);
}

TEST_CASE("removing a websocket route waits for its running upgrade", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    struct Handler : cndl::WebsocketHandler {} handler;
    cndl::WSRoute route{std::regex{"/ws"}, handler};
    dispatcher.addRoute(route);

    std::promise<void> entered;
    std::atomic<bool> upgrade_done{false};
    auto upgrade = std::async(std::launch::async, [&] {
        dispatcher.routeWS(ws_request("/ws"), [&](cndl::WSRouteBase&) {
            entered.set_value();
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            upgrade_done = true;
        });
    });
    entered.get_future().wait();
    dispatcher.removeRoute(route); // must not return while the route is still in use
    CHECK(upgrade_done);
    upgrade.get();

    CHECK_THROWS_AS(dispatcher.routeWS(ws_request("/ws"), [](cndl::WSRouteBase&) {}), cndl::Error);
}

TEST_CASE("a websocket route may remove itself while it is in use", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    struct Handler : cndl::WebsocketHandler {} handler;
    cndl::WSRoute route{std::regex{"/ws"}, handler};
    dispatcher.addRoute(route);
    dispatcher.routeWS(ws_request("/ws"), [&](cndl::WSRouteBase& r) { dispatcher.removeRoute(r); });
    CHECK_THROWS_AS(dispatcher.routeWS(ws_request("/ws"), [](cndl::WSRouteBase&) {}), cndl::Error);
}
