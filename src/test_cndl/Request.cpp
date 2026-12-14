// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/Error.h>
#include <cndl/Request.h>

#include <string>

using namespace std::string_literals;

namespace {
int error_code(auto&& f) {
    try {
        f();
    } catch (cndl::Error const& e) {
        return e.code();
    }
    return 0;
}
std::string to_string(std::vector<std::byte> const& v) {
    return {reinterpret_cast<char const*>(v.data()), v.size()};
}
}

TEST_CASE("url_unescape", "[Request]") {
    CHECK(cndl::url_unescape("abc") == "abc");
    CHECK(cndl::url_unescape("a%20b") == "a b");
    CHECK(cndl::url_unescape("%41%42") == "AB");
    CHECK(error_code([] { cndl::url_unescape("%"); }) == 400);
    CHECK(error_code([] { cndl::url_unescape("%4"); }) == 400);
    CHECK(error_code([] { cndl::url_unescape("%4z"); }) == 400);
}

TEST_CASE("extractFieldVals", "[Request]") {
    auto v = cndl::extractFieldVals("text/html; charset=utf-8");
    REQUIRE(v.size() == 2);
    CHECK(std::get<std::string>(v[0]) == "text/html");
    CHECK(std::get<cndl::KV_Pair>(v[1]) == cndl::KV_Pair{"charset", "utf-8"});

    SECTION("trailing delimiter") {
        auto v = cndl::extractFieldVals("a=b;");
        REQUIRE(v.size() == 1);
        CHECK(std::get<cndl::KV_Pair>(v[0]) == cndl::KV_Pair{"a", "b"});
    }
    SECTION("empty list elements are skipped") {
        auto v = cndl::extractFieldVals("keep-alive, , Upgrade", ",;");
        REQUIRE(v.size() == 2);
        CHECK(std::get<std::string>(v[0]) == "keep-alive");
        CHECK(std::get<std::string>(v[1]) == "Upgrade");

        auto h = cndl::parse_header("GET /?&a=1&&b=2 HTTP/1.1\r\nHost: h\r\nCookie: a=1;; b=2\r\n");
        CHECK(h.url_args.size() == 2);
        CHECK(h.url_args.find("b")->second == "2");
        CHECK(h.cookies.at("b") == "2");
    }
    SECTION("quoted values keep their delimiters") {
        auto v = cndl::extractFieldVals(R"(form-data; name="f"; filename="a; b,c.txt")");
        REQUIRE(v.size() == 3);
        CHECK(std::get<std::string>(v[0]) == "form-data");
        CHECK(std::get<cndl::KV_Pair>(v[1]) == cndl::KV_Pair{"name", "f"});
        CHECK(std::get<cndl::KV_Pair>(v[2]) == cndl::KV_Pair{"filename", "a; b,c.txt"});
    }
    SECTION("escaped characters in quoted values") {
        auto v = cndl::extractFieldVals(R"(filename="a\"b;c\\d"; x=y)");
        REQUIRE(v.size() == 2);
        CHECK(std::get<cndl::KV_Pair>(v[0]) == cndl::KV_Pair{"filename", R"(a"b;c\d)"});
        CHECK(std::get<cndl::KV_Pair>(v[1]) == cndl::KV_Pair{"x", "y"});
    }
    SECTION("whitespace around the equals sign") {
        auto v = cndl::extractFieldVals(R"(multipart/form-data; boundary = "x;y")");
        REQUIRE(v.size() == 2);
        CHECK(std::get<cndl::KV_Pair>(v[1]) == cndl::KV_Pair{"boundary", "x;y"});
    }
    SECTION("quotes are not special in query strings") {
        auto h = cndl::parse_header("GET /?a=\"x&b=y\" HTTP/1.1\r\nHost: h\r\n");
        CHECK(h.url_args.find("a")->second == "\"x");
        CHECK(h.url_args.find("b")->second == "y\"");

        auto q = cndl::parse_header("GET /?q=\"hi\"&\"k\"=v HTTP/1.1\r\nHost: h\r\n");
        REQUIRE(q.url_args.contains("q"));
        CHECK(q.url_args.find("q")->second == "\"hi\"");
        REQUIRE(q.url_args.contains("\"k\""));
        CHECK(q.url_args.find("\"k\"")->second == "v");
    }
    SECTION("values are not url-unescaped") {
        auto v = cndl::extractFieldVals("a=%zz");
        REQUIRE(v.size() == 1);
        CHECK(std::get<cndl::KV_Pair>(v[0]).second == "%zz");
    }
}

TEST_CASE("parse_header", "[Request]") {
    SECTION("control characters and invalid field names are refused") {
        using namespace std::string_literals;
        for (auto const& request : {
                 "GET / HTTP/1.1\r\nHost: h\r\nX: a\nContent-Length: 5\r\n"s, // bare LF
                 "GET / HTTP/1.1\r\nHost: h\r\nX: a\rb\r\n"s,                  // bare CR
                 "GET / HTTP/1.1\r\nHost: h\r\nX: a\x01b\r\n"s,
                 "GET / HTTP/1.1\r\nHost: h\r\nX: a\0b\r\n"s,
                 "GET / HTTP/1.1\r\nHost: h\r\nX@Y: a\r\n"s,                    // not a token
                 "GET /a\x01b HTTP/1.1\r\nHost: h\r\n"s,
                 "GET /a\tb HTTP/1.1\r\nHost: h\r\n"s,
             }) {
            CAPTURE(request);
            CHECK(error_code([&] { cndl::parse_header(request); }) == 400);
        }
        // tabs, spaces and non-ASCII bytes are allowed in values
        auto h = cndl::parse_header("GET / HTTP/1.1\r\nHost: h\r\nX: a\tb c\xc3\xa4\r\n");
        CHECK(h.fields.find("x")->second == "a\tb c\xc3\xa4");
    }
    SECTION("a NUL in the path is refused") {
        CHECK_THROWS_AS(cndl::parse_header("GET /a.txt%00.png HTTP/1.1\r\nHost: h\r\n"), cndl::Error);
        // in the query it is only data
        CHECK_NOTHROW(cndl::parse_header("GET /a.txt?x=%00 HTTP/1.1\r\nHost: h\r\n"));
    }
    auto h = cndl::parse_header("GET /a%20b?x=1&y=a+b HTTP/1.1\r\nHost: localhost\r\nReferer: http://x/%zz\r\nCookie: k=v;\r\nX-Empty:\r\nContent-Length: 5\r\n");
    CHECK(h.method == "GET");
    CHECK(h.resource == "/a b");
    CHECK(h.version == "HTTP/1.1");
    CHECK(h.content_length == 5);
    CHECK(h.fields.find("referer")->second == "http://x/%zz");
    CHECK(h.fields.find("x-empty")->second == "");
    CHECK(h.cookies.at("k") == "v");
    CHECK(h.url_args.find("x")->second == "1");
    CHECK(h.url_args.find("y")->second == "a b");

    SECTION("malformed requests") {
        CHECK(error_code([] { cndl::parse_header("GET /%zz HTTP/1.1\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET / HTTP/1.1\r\nContent-Length: abc\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 2\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n"); }) == 501);
    }

    SECTION("invalid request lines") {
        CHECK(error_code([] { cndl::parse_header("GET / FOO\r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET / HTTP/1.1 \r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET /  HTTP/1.1\r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET  / HTTP/1.1\r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header(" GET / HTTP/1.1\r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("G(T / HTTP/1.1\r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET foo HTTP/1.1\r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET * HTTP/1.1\r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET ftp://h/ HTTP/1.1\r\nHost: h\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET / HTTP/2.0\r\nHost: h\r\n"); }) == 505);
        CHECK(cndl::parse_header("OPTIONS * HTTP/1.1\r\nHost: h\r\n").resource == "*");
    }

    SECTION("Host header") {
        CHECK(error_code([] { cndl::parse_header("GET / HTTP/1.1\r\n"); }) == 400);
        CHECK(error_code([] { cndl::parse_header("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n"); }) == 400);
        CHECK(cndl::parse_header("GET / HTTP/1.0\r\n").version == "HTTP/1.0");
    }

    SECTION("absolute-form targets") {
        auto a = cndl::parse_header("GET http://example.com:8080/p%20q?x=1 HTTP/1.1\r\nHost: other\r\n");
        CHECK(a.resource == "/p q");
        CHECK(a.url == "/p q?x=1");
        CHECK(a.url_args.find("x")->second == "1");
        CHECK(a.fields.count("host") == 1);
        CHECK(a.fields.find("host")->second == "example.com:8080");

        auto b = cndl::parse_header("GET HTTPS://example.com?y=2 HTTP/1.1\r\nHost: example.com\r\n");
        CHECK(b.resource == "/");
        CHECK(b.url_args.find("y")->second == "2");
    }
}

TEST_CASE("an encoded slash in the path is refused", "[Request]") {
    for (auto const* target : {"/a%2Fb", "/a%2fb", "/%2f..%2f", "/a%2Fb?x=1"}) {
        CAPTURE(target);
        CHECK(error_code([&] { cndl::parse_header(std::string{"GET "} + target + " HTTP/1.1\r\nHost: h\r\n"); }) == 400);
    }
    // in the query it is only data
    auto h = cndl::parse_header("GET /a?x=b%2Fc HTTP/1.1\r\nHost: h\r\n");
    CHECK(h.url_args.find("x")->second == "b/c");
    CHECK(cndl::parse_header("GET /a%20b HTTP/1.1\r\nHost: h\r\n").resource == "/a b");
}

TEST_CASE("the Host header", "[Request]") {
    auto error_code = [](std::string const& host) {
        try {
            cndl::parse_header("GET / HTTP/1.1\r\nHost: " + host + "\r\n");
        } catch (cndl::Error const& e) {
            return e.code();
        }
        return 0;
    };
    for (std::string valid : {"example.com", "localhost:8080", "127.0.0.1", "[::1]:8080", "a-b_c.d~e", "h%41", ""}) {
        CAPTURE(valid);
        CHECK(error_code(valid) == 0);
    }
    for (std::string invalid : {"bad host!", "a b", "a/b", "user@host", "host?x=1", "host#f", "a\\b", "h\"x"}) {
        CAPTURE(invalid);
        CHECK(error_code(invalid) == 400);
    }
}

TEST_CASE("cookies", "[Request]") {
    auto cookies = [](std::string const& value) {
        return cndl::parse_header("GET / HTTP/1.1\r\nHost: h\r\nCookie: " + value + "\r\n").cookies;
    };
    using Cookies = std::map<std::string, std::string>;
    CHECK(cookies("id=specific; id=generic") == Cookies{{"id", "specific"}});
    CHECK(cookies("x=\"oops; id=1") == Cookies{{"x", "\"oops"}, {"id", "1"}});
    CHECK(cookies("a=\"quoted\"; b=\"\"; c=x,y; d=a=b") == Cookies{{"a", "quoted"}, {"b", ""}, {"c", "x,y"}, {"d", "a=b"}});
}

TEST_CASE("the name of a multipart part is found independent of case", "[Request]") {
    auto args = cndl::readMultipartBody("--XY\r\nContent-Disposition: form-data; NAME=\"Field\"\r\n\r\nv\r\n--XY--\r\n", "XY");
    CHECK(args.contains("Field")); // the value keeps its case
}

TEST_CASE("the fields of a multipart part are found independent of case", "[Request]") {
    auto args = cndl::readMultipartBody("--b\r\nContent-Disposition: form-data; name=\"f\"; FileName=\"a.txt\"\r\n"
                                        "Content-Type: text/plain\r\n\r\nx\r\n--b--\r\n", "b");
    REQUIRE(args.count("f") == 1);
    auto const& fields = args.find("f")->second.fields;
    CHECK(fields.find("Content-Type")->second == "text/plain");
    CHECK(fields.find("filename")->second == "a.txt");
    CHECK(fields.find("NAME")->second == "f");
}

TEST_CASE("backslashes in a multipart file name", "[Request]") {
    auto file_name = [](std::string const& quoted) {
        auto args = cndl::readMultipartBody("--b\r\nContent-Disposition: form-data; name=\"f\"; filename=\"" + quoted
                                            + "\"\r\n\r\nx\r\n--b--\r\n", "b");
        REQUIRE(args.count("f") == 1);
        return args.find("f")->second.fields.find("filename")->second;
    };
    CHECK(file_name(R"(C:\dir\x.txt)") == R"(C:\dir\x.txt)"); // literal, as sent by browsers
    CHECK(file_name(R"(a\"b;c\\d)") == R"(a"b;c\d)");       // escaped

    // outside of quotes a backslash is an ordinary character
    auto args = cndl::readMultipartBody("--b\r\nContent-Disposition: form-data; name=f; filename=a\\b\r\n\r\nx\r\n--b--\r\n", "b");
    REQUIRE(args.count("f") == 1);
    CHECK(args.find("f")->second.fields.find("filename")->second == R"(a\b)");
}

TEST_CASE("the length of the multipart boundary is limited", "[Request]") {
    CHECK(error_code([&] { cndl::readMultipartBody("\r\n--\r\n", ""); }) == 400);
    auto const too_long = std::string(71, 'b');
    CHECK(error_code([&] { cndl::readMultipartBody("--" + too_long + "--", too_long); }) == 400);
    auto const longest = std::string(70, 'b');
    CHECK(cndl::readMultipartBody("--" + longest + "--", longest).empty());
}

TEST_CASE("the number of parts of a multipart body is limited", "[Request]") {
    auto body = [](int parts) {
        std::string result;
        for (int i{0}; i < parts; ++i) {
            result += "--b\r\nContent-Disposition: form-data; name=\"p" + std::to_string(i) + "\"\r\n\r\nv\r\n";
        }
        return result + "--b--\r\n";
    };
    CHECK(cndl::readMultipartBody(body(3), "b", 3).size() == 3);
    CHECK(cndl::readMultipartBody(body(0), "b", 0).empty());
    try {
        cndl::readMultipartBody(body(4), "b", 3);
        FAIL("too many parts were accepted");
    } catch (cndl::Error const& e) {
        CHECK(e.code() == 413);
    }
    CHECK(cndl::readMultipartBody(body(2000), "b").size() == 2000); // unlimited by default
}

TEST_CASE("readMultipartBody", "[Request]") {
    auto body = "preamble\r\n"
                "--XY\r\n"
                "Content-Disposition: form-data; name=\"a\"\r\n\r\n"
                "contains --XY in the middle\r\n"
                "--XY\r\n"
                "Content-Disposition: form-data; name=\"b\"\r\n\r\n"
                "second\r\n"
                "--XY--\r\n"s;
    auto args = cndl::readMultipartBody(body, "XY");
    REQUIRE(args.count("a") == 1);
    REQUIRE(args.count("b") == 1);
    CHECK(to_string(args.find("a")->second.content) == "contains --XY in the middle");
    CHECK(to_string(args.find("b")->second.content) == "second");

    SECTION("quoted file name with delimiters") {
        auto a = cndl::readMultipartBody("--XY\r\n"
                                         "Content-Disposition: form-data; name=\"f\"; filename=\"a; b.txt\"\r\n\r\n"
                                         "data\r\n"
                                         "--XY--\r\n", "XY");
        REQUIRE(a.count("f") == 1);
        auto const& fields = a.find("f")->second.fields;
        REQUIRE(fields.count("filename") == 1);
        CHECK(fields.find("filename")->second == "a; b.txt");
    }
    SECTION("missing closing boundary") {
        CHECK_THROWS(cndl::readMultipartBody("--XY\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nx", "XY"));
    }
}

TEST_CASE("header fields are found independent of the case of the name", "[Request]") {
    auto h = cndl::parse_header("GET / HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nX-Y: 1\r\n");
    CHECK(h.fields.find("Content-Type")->second == "text/plain");
    CHECK(h.fields.find("content-type")->second == "text/plain");
    CHECK(h.fields.find("x-Y")->second == "1");
    CHECK(h.fields.count("HOST") == 1);
    CHECK(h.fields.find("Content-Typ") == h.fields.end());
}
