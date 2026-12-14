// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/base64.h>

#include <string>

namespace {
std::basic_string_view<std::byte> bytes(std::string_view s) {
    return {reinterpret_cast<std::byte const*>(s.data()), s.size()};
}
std::string to_string(std::vector<std::byte> const& v) {
    return {reinterpret_cast<char const*>(v.data()), v.size()};
}
}

TEST_CASE("base64 round trip", "[base64]") {
    for (std::string s : {"", "f", "fo", "foo", "foob", "fooba", "foobar"}) {
        CHECK(to_string(cndl::base64_decode(cndl::base64_encode(bytes(s)))) == s);
    }
    CHECK(cndl::base64_encode(bytes("foobar")) == "Zm9vYmFy");
    CHECK(cndl::base64_encode(bytes("fo")) == "Zm8=");
}

TEST_CASE("base64_decode stops at characters outside the alphabet", "[base64]") {
    CHECK(to_string(cndl::base64_decode("Zm9v<<<<")) == "foo"); // '<' used to decode as 0
    CHECK(to_string(cndl::base64_decode("Zm9v-_8=")) == "foo"); // url-safe characters are not standard base64
    CHECK(to_string(cndl::base64_decode("Zm9vYg==")) == "foob");
}

TEST_CASE("base64_decode of long input", "[base64]") {
    std::string const s(100000, 'x');
    CHECK(to_string(cndl::base64_decode(cndl::base64_encode(bytes(s)))) == s);
    std::string mixed;
    for (int i{0}; i < 3000; ++i) { mixed += static_cast<char>(i * 7); }
    CHECK(to_string(cndl::base64_decode(cndl::base64_encode(bytes(mixed)))) == mixed);
}
