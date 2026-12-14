// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/DateStrHelper.h>
#include <cndl/Response.h>

#include <optional>
#include <stdexcept>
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
    r.fields.emplace("Date", "Sun, 06 Nov 1994 08:49:37 GMT"); // fixed, else both may differ in the generated one
    auto full = serialize(r);
    auto head = serialize(r, false);
    CHECK(full.ends_with("\r\n\r\nhello"));
    CHECK(head.ends_with("\r\n\r\n"));
    CHECK(head.find("Content-Length: 5\r\n") != std::string::npos);
    CHECK(full == head + "hello");
}

TEST_CASE("content type from the file extension", "[Response]") {
    CHECK(cndl::Response::contentTypeLookup(".png") == "image/png");
    CHECK(cndl::Response::contentTypeLookup(".PNG") == "image/png");
    CHECK(cndl::Response::contentTypeLookup("Html") == "text/html");
    CHECK(cndl::Response::contentTypeLookup(".mjs") == "application/javascript");
    CHECK(cndl::Response::contentTypeLookup(".map") == "application/json");
    CHECK(cndl::Response::contentTypeLookup(".md") == "text/markdown");
    CHECK(cndl::Response::contentTypeLookup(".csv") == "text/csv");
    CHECK(cndl::Response::contentTypeLookup(".avif") == "image/avif");
    CHECK(cndl::Response::contentTypeLookup(".ttf") == "font/ttf");
    CHECK(cndl::Response::contentTypeLookup(".otf") == "font/otf");
    CHECK(cndl::Response::contentTypeLookup(".unknown") == "application/octet-stream");
    CHECK(cndl::Response::contentTypeLookup("") == "application/octet-stream");
}

TEST_CASE("a Date header is sent", "[Response]") {
    auto date_of = [](std::string const& s) -> std::optional<std::string> {
        auto pos = s.find("\r\nDate: ");
        if (pos == std::string::npos) {
            return std::nullopt;
        }
        pos += 8;
        return s.substr(pos, s.find("\r\n", pos) - pos);
    };
    for (int code : {200, 304, 404, 500}) {
        cndl::Response r;
        r.status_code = code;
        auto date = date_of(serialize(r));
        REQUIRE(date);
        CHECK(cndl::parsedatestr(*date)); // an IMF-fixdate
    }
    SECTION("not for 1xx") {
        cndl::Response r;
        r.status_code = 101;
        CHECK_FALSE(date_of(serialize(r)));
    }
    SECTION("the handler's own Date is kept") {
        cndl::Response r;
        r.fields.emplace("date", "Sun, 06 Nov 1994 08:49:37 GMT");
        auto s = serialize(r);
        CHECK(date_of(s) == std::nullopt); // only the handler's (lower case) field, no generated one
        CHECK(s.find("\r\ndate: Sun, 06 Nov 1994 08:49:37 GMT\r\n") != std::string::npos);
    }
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

TEST_CASE("a Content-Length of the handler is sent only if it is right", "[Response]") {
    auto length_fields = [](std::string const& s) {
        std::size_t count{0};
        for (auto pos = s.find("ontent-Length"); pos != std::string::npos; pos = s.find("ontent-Length", pos + 1)) {
            ++count;
        }
        return count;
    };
    SECTION("a wrong one is replaced by the size of the body") {
        cndl::Response r{std::string_view{"12345"}};
        r.fields.emplace("Content-Length", "10");
        auto s = serialize(r);
        CHECK(s.find("Content-Length: 5\r\n") != std::string::npos);
        CHECK(length_fields(s) == 1);
    }
    SECTION("several are replaced by one") {
        cndl::Response r{std::string_view{"12345"}};
        r.fields.emplace("Content-Length", "5");
        r.fields.emplace("content-length", "5");
        auto s = serialize(r);
        CHECK(s.find("Content-Length: 5\r\n") != std::string::npos);
        CHECK(length_fields(s) == 1);
    }
    SECTION("the response to HEAD keeps it, there is no body that could differ") {
        cndl::Response r;
        r.fields.emplace("Content-Length", "10");
        CHECK(serialize(r, false).find("Content-Length: 10\r\n") != std::string::npos);
    }
    SECTION("none is sent with 1xx and 204, but a 304 may have one") {
        for (int code : {101, 204, 304}) {
            CAPTURE(code);
            cndl::Response r;
            r.status_code = code;
            r.fields.emplace("Content-Length", "10");
            CHECK(length_fields(serialize(r)) == (code == 304 ? 1u : 0u));
        }
    }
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

TEST_CASE("setCookie", "[Response]") {
    SECTION("valid cookies") {
        cndl::Response r;
        r.setCookie("session", "abc123", {.path = "/app"});
        r.setCookie("quoted", "\"a=b\"");
        auto s = serialize(r);
        CHECK(s.find("Set-Cookie: session=abc123; Secure; HttpOnly; Path=/app; SameSite=Lax\r\n") != std::string::npos);
        CHECK(s.find("Set-Cookie: quoted=\"a=b\"; Secure; HttpOnly; SameSite=Lax\r\n") != std::string::npos);
    }
    SECTION("SameSite and HttpOnly can be changed") {
        cndl::Response r;
        r.setCookie("a", "1", {.http_only = false, .same_site = cndl::SameSite::strict});
        r.setCookie("b", "2", {.same_site = cndl::SameSite::none_});
        r.setCookie("c", "3", {.same_site = cndl::SameSite::omit});
        auto s = serialize(r);
        CHECK(s.find("Set-Cookie: a=1; Secure; SameSite=Strict\r\n") != std::string::npos);
        CHECK(s.find("Set-Cookie: b=2; Secure; HttpOnly; SameSite=None\r\n") != std::string::npos);
        CHECK(s.find("Set-Cookie: c=3; Secure; HttpOnly\r\n") != std::string::npos);
        CHECK_THROWS_AS(r.setCookie("d", "4", {.secure = false, .same_site = cndl::SameSite::none_}), std::invalid_argument);
    }
    SECTION("input that could add attributes or cookies is refused") {
        cndl::Response r;
        CHECK_THROWS_AS(r.setCookie("x", "v; Domain=evil.example; Max-Age=999999"), std::invalid_argument);
        CHECK_THROWS_AS(r.setCookie("x", "a,b"), std::invalid_argument);
        CHECK_THROWS_AS(r.setCookie("x", "a b"), std::invalid_argument);
        CHECK_THROWS_AS(r.setCookie("x", "a\\b"), std::invalid_argument);
        CHECK_THROWS_AS(r.setCookie("a=b", "v"), std::invalid_argument);
        CHECK_THROWS_AS(r.setCookie("", "v"), std::invalid_argument);
        CHECK_THROWS_AS(r.setCookie("x y", "v"), std::invalid_argument);
        CHECK_THROWS_AS(r.setCookie("x", "v", {.path = "/; Domain=evil.example"}), std::invalid_argument);
        CHECK_THROWS_AS(r.setCookie("x", "v", {.domain = "a.example; Secure"}), std::invalid_argument);
        CHECK(r.fields.find("Set-Cookie") == r.fields.end());
    }
}
