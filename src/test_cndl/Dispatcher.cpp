// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/Dispatcher.h>
#include <cndl/Route.h>

#include <stdexcept>
#include <string>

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
