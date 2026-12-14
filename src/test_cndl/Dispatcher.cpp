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

TEST_CASE("the exception observer sees what handlers throw", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    cndl::Route throwing{std::regex{"/throw"}, [](cndl::Request const&) -> cndl::OptResponse {
        throw std::runtime_error{"secret detail"};
    }};
    cndl::Route throwing_int{std::regex{"/int"}, [](cndl::Request const&) -> cndl::OptResponse { throw 42; }};
    cndl::Route failing{std::regex{"/error"}, [](cndl::Request const&) -> cndl::OptResponse {
        throw cndl::Error{503, "try later"};
    }};
    dispatcher.addRoute(throwing);
    dispatcher.addRoute(throwing_int);
    dispatcher.addRoute(failing);

    cndl::Request request;
    request.header.method = "GET";
    auto get = [&](std::string const& resource) {
        request.header.resource = resource;
        return dispatcher.route(request);
    };

    std::vector<std::string> seen;
    dispatcher.setExceptionObserver([&](cndl::Request const& r, std::exception_ptr e) {
        try {
            std::rethrow_exception(e);
        } catch (std::exception const& ex) {
            seen.push_back(r.header.resource + ": " + ex.what());
        } catch (int value) {
            seen.push_back(r.header.resource + ": " + std::to_string(value));
        }
    });
    auto response = get("/throw");
    CHECK(response.status_code == 500);
    CHECK(body(response).find("secret") == std::string::npos); // still not sent to the client
    CHECK(get("/int").status_code == 500);
    CHECK(get("/error").status_code == 503); // the answer of the handler, not an unexpected exception
    CHECK(get("/missing").status_code == 404);
    CHECK(seen == std::vector<std::string>{"/throw: secret detail", "/int: 42"});

    // an observer that throws does not change the answer
    dispatcher.setExceptionObserver([](cndl::Request const&, std::exception_ptr) { throw std::runtime_error{"observer"}; });
    CHECK(get("/throw").status_code == 500);

    dispatcher.setExceptionObserver({});
    CHECK(get("/throw").status_code == 500);
    CHECK(seen.size() == 2);
}

TEST_CASE("the response of a handler is not copied", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    std::byte const* body_data{};
    cndl::Route big{std::regex{"/big"}, [&](cndl::Request const&) -> cndl::OptResponse {
        cndl::Response response{std::vector<std::byte>(1024)};
        body_data = response.message_body->data();
        return response;
    }};
    dispatcher.addRoute(big);

    cndl::Request request;
    request.header.method   = "GET";
    request.header.resource = "/big";
    auto response = dispatcher.route(request);
    REQUIRE(response.message_body);
    CHECK(response.message_body->data() == body_data);
}

TEST_CASE("the parameter types of a route are deduced for all kinds of patterns", "[Dispatcher]") {
    auto handler = [](cndl::Request const&) -> cndl::OptResponse { return std::nullopt; };
    cndl::Route from_literal{"/a", handler};
    cndl::Route from_string{std::string{"/a"}, handler};
    cndl::Route from_regex{std::regex{"/a"}, handler, {.methods={"POST"}}};
    STATIC_CHECK(std::is_same_v<decltype(from_literal), decltype(from_regex)>);
    STATIC_CHECK(std::is_same_v<decltype(from_string), decltype(from_regex)>);
}

TEST_CASE("a route handler may be a mutable lambda", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    cndl::Route counting{std::regex{"/count"}, [n = 0](cndl::Request const&) mutable -> cndl::OptResponse {
        return cndl::Response{std::to_string(++n)};
    }};
    dispatcher.addRoute(counting);

    cndl::Request request;
    request.header.method   = "GET";
    request.header.resource = "/count";
    CHECK(body(dispatcher.route(request)) == "1");
    CHECK(body(dispatcher.route(request)) == "2");
}

TEST_CASE("after a route removed itself, removeRoute from outside waits for its other invocations", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    std::promise<void> blocked, release;
    auto released = release.get_future().share();
    cndl::Route<cndl::OptResponse(cndl::Request const&, std::string)>* self{};
    cndl::Route<cndl::OptResponse(cndl::Request const&, std::string)> route{std::regex{"/(.*)"},
        [&](cndl::Request const&, std::string what) -> cndl::OptResponse {
            if (what == "block") {
                blocked.set_value();
                released.wait();
            } else {
                dispatcher.removeRoute(*self); // returns although the other invocation is still running
            }
            return cndl::Response{};
        }};
    self = &route;
    dispatcher.addRoute(route);
    auto call = [&](std::string resource) {
        cndl::Request request;
        request.header.method   = "GET";
        request.header.resource = std::move(resource);
        return dispatcher.route(request).status_code;
    };
    auto blocking = std::async(std::launch::async, call, "/block");
    blocked.get_future().wait();
    CHECK(call("/remove") == 200);

    auto removal = std::async(std::launch::async, [&] { dispatcher.removeRoute(route); });
    CHECK(removal.wait_for(std::chrono::milliseconds{100}) == std::future_status::timeout);
    release.set_value();
    CHECK(removal.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    CHECK(blocking.get() == 200);
}

namespace detection {
struct None : cndl::WebsocketHandler {};
struct Public : cndl::WebsocketHandler {
    bool canOpen(cndl::Request const&) const;
    void onOpen(cndl::Request const&, cndl::Websocket&);
};
struct Inherited : Public {};
class Private : public cndl::WebsocketHandler {
    bool canOpen(cndl::Request const&);
    void onOpen(cndl::Request const&, cndl::Websocket&);
};
struct Overloaded : cndl::WebsocketHandler {
    bool canOpen(cndl::Request const&);
    bool canOpen(cndl::Request const&, int);
    void onOpen(cndl::Request const&, cndl::Websocket&);
    void onOpen(cndl::Request const&, cndl::Websocket&, int);
};
struct Template : cndl::WebsocketHandler {
    template <typename... Args> bool canOpen(cndl::Request const&, Args...);
    template <typename... Args> void onOpen(cndl::Request const&, cndl::Websocket&, Args...);
};

// WSRoute refuses handlers that declare canOpen/onOpen but have no function it can call
template <typename T, bool declared, bool callable>
constexpr bool detected = cndl::detail::declares_canOpen_v<T> == declared and cndl::detail::has_canOpen_function_v<T> == callable
                      and cndl::detail::declares_onOpen_v<T> == declared and cndl::detail::has_onOpen_function_v<T> == callable;
static_assert(detected<None, false, false>);
static_assert(detected<Public, true, true>);
static_assert(detected<Inherited, true, true>);
static_assert(detected<Private, true, false>);
static_assert(detected<Overloaded, true, false>);
static_assert(detected<Template, true, false>);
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

TEST_CASE("a websocket route needs one capture group per URL argument", "[Dispatcher]") {
    struct TwoArgs : cndl::WebsocketHandler {
        void onOpen(cndl::Request const&, cndl::Websocket&, int, int) {}
    } two_args;
    struct CanOpenArg : cndl::WebsocketHandler {
        bool canOpen(cndl::Request const&, int) { return true; }
    } can_open_arg;
    struct NoArgs : cndl::WebsocketHandler {} no_args;
    CHECK_THROWS_AS((cndl::WSRoute{std::regex{"/ws/(\\d+)"}, two_args}), std::invalid_argument);
    CHECK_THROWS_AS((cndl::WSRoute{std::regex{"/ws"}, can_open_arg}), std::invalid_argument);
    CHECK_NOTHROW((cndl::WSRoute{std::regex{"/ws/(\\d+)/(\\d+)"}, two_args}));
    CHECK_NOTHROW((cndl::WSRoute{std::regex{"/ws/(\\d+)"}, can_open_arg}));
    CHECK_NOTHROW((cndl::WSRoute{std::regex{"/ws/(\\d+)"}, no_args})); // no canOpen/onOpen: nothing to pass
}

TEST_CASE("HEAD is served by GET routes", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    cndl::Route get{std::regex{"/get"}, [](cndl::Request const& r) -> cndl::OptResponse {
        return cndl::Response{std::string_view{r.header.method}};
    }};
    cndl::Route post{std::regex{"/post"}, [](cndl::Request const&) -> cndl::OptResponse {
        return cndl::Response{std::string_view{"posted"}};
    }, {.methods={"POST"}}};
    dispatcher.addRoute(get);
    dispatcher.addRoute(post);

    auto request = [](std::string method, std::string resource) {
        cndl::Request r;
        r.header.method   = std::move(method);
        r.header.resource = std::move(resource);
        return r;
    };

    auto head = dispatcher.route(request("HEAD", "/get"));
    CHECK(head.status_code == 200);
    REQUIRE(head.message_body);
    CHECK(body(head) == "HEAD"); // the handler runs, the body is dropped when serializing

    auto head_post = dispatcher.route(request("HEAD", "/post"));
    CHECK(head_post.status_code == 405);

    auto put = dispatcher.route(request("PUT", "/get"));
    CHECK(put.status_code == 405);
    auto allow = put.fields.find("Allow");
    REQUIRE(allow != put.fields.end());
    CHECK(allow->second == "GET, HEAD");
}

TEST_CASE("exceptions while routing do not terminate", "[Dispatcher]") {
    // the error body generator is user code and may throw, e.g. for the 404 built outside a route handler
    cndl::Dispatcher dispatcher{[](int, std::string_view) -> std::string { throw std::runtime_error{"generator failed"}; }};
    cndl::Request request;
    request.header.method   = "GET";
    request.header.resource = "/unknown";
    CHECK_THROWS_AS(dispatcher.route(request), std::runtime_error); // the caller answers with a 500
}

TEST_CASE("route parameters of number types", "[Dispatcher]") {
    cndl::Dispatcher dispatcher;
    cndl::Route sized{std::regex{"/sized/(\\d+)"}, [](cndl::Request const&, std::size_t n) -> cndl::OptResponse {
        return cndl::Response{std::to_string(n)};
    }};
    cndl::Route scaled{std::regex{"/scaled/([0-9.]+)"}, [](cndl::Request const&, double d) -> cndl::OptResponse {
        return cndl::Response{std::to_string(d * 2)};
    }};
    cndl::Route failing{std::regex{"/failing"}, [](cndl::Request const&) -> cndl::OptResponse {
        throw cndl::Error{418, std::string{"built "} + "at runtime"};
    }};
    dispatcher.addRoute(sized);
    dispatcher.addRoute(scaled);
    dispatcher.addRoute(failing);
    auto get = [&](std::string resource) {
        cndl::Request request;
        request.header.method   = "GET";
        request.header.resource = std::move(resource);
        auto response = dispatcher.route(request);
        auto& body    = *response.message_body;
        return std::make_pair(response.status_code, std::string{reinterpret_cast<char const*>(body.data()), body.size()});
    };
    CHECK(get("/sized/18446744073709551615") == std::make_pair(200, std::string{"18446744073709551615"}));
    CHECK(get("/sized/18446744073709551616").first == 404); // out of range
    CHECK(get("/scaled/1.25") == std::make_pair(200, std::to_string(2.5)));
    CHECK(get("/scaled/1.2.3").first == 404);               // not a number as a whole
    CHECK(get("/failing") == std::make_pair(418, std::string{"built at runtime"}));
    dispatcher.removeRoute(sized);
    dispatcher.removeRoute(scaled);
    dispatcher.removeRoute(failing);
}
