// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/Response.h>

#include <string>

namespace {
std::string serialize(cndl::Response const& r, bool with_body=true) {
    auto bytes = r.serialize(with_body);
    return {reinterpret_cast<char const*>(bytes.data()), bytes.size()};
}
}

TEST_CASE("Content-Type only on responses that may have a body", "[Response]") {
    for (int code : {101, 204, 304}) {
        cndl::Response r;
        r.status_code = code;
        CHECK(serialize(r).find("Content-Type") == std::string::npos);
    }
    cndl::Response ok{std::string_view{"hi"}};
    CHECK(serialize(ok).find("Content-Type: text/html; charset=utf-8\r\n") != std::string::npos);
}

TEST_CASE("a response without its body keeps the Content-Length", "[Response]") {
    cndl::Response r{std::string_view{"hello"}};
    auto full = serialize(r);
    auto head = serialize(r, false);
    CHECK(full.ends_with("\r\n\r\nhello"));
    CHECK(head.ends_with("\r\n\r\n"));
    CHECK(head.find("Content-Length: 5\r\n") != std::string::npos);
    CHECK(full == head + "hello");
}

TEST_CASE("header names are case-insensitive", "[Response]") {
    cndl::Response r{std::string_view{"{}"}};
    r.fields.emplace("content-length", "2");
    r.fields.emplace("connection", "keep-alive");
    r.fields.erase("Connection");
    r.fields.erase("CONTENT-TYPE");

    auto s = serialize(r);
    CHECK(s.find("content-length: 2\r\n") != std::string::npos);
    CHECK(s.find("Content-Length") == std::string::npos); // no second, generated Content-Length
    CHECK(s.find("onnection") == std::string::npos);
    CHECK(s.find("ontent-Type") == std::string::npos);
    CHECK(r.fields.contains("CONTENT-LENGTH"));
}

TEST_CASE("no body on responses that must not have one", "[Response]") {
    for (int code : {101, 204, 304}) {
        cndl::Response r{std::string_view{"body"}};
        r.status_code = code;
        auto s = serialize(r);
        CHECK(s.ends_with("\r\n\r\n")); // the head ends the response, the body set anyway is dropped
        CHECK(s.find("body") == std::string::npos);
    }
}
