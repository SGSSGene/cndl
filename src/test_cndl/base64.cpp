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
