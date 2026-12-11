// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/base64.h>
#include <cndl/sha1.h>

#include <string>

namespace {
std::string hex(std::array<std::byte, 20> const& digest) {
    std::string out;
    for (auto b : digest) {
        out += "0123456789abcdef"[std::to_integer<int>(b) >> 4];
        out += "0123456789abcdef"[std::to_integer<int>(b) & 0xf];
    }
    return out;
}
}

TEST_CASE("sha1", "[sha1]") {
    // test vectors from FIPS 180 / RFC 3174, around the padding boundaries (55, 56 and 64 bytes)
    CHECK(hex(cndl::sha1("")) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    CHECK(hex(cndl::sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK(hex(cndl::sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))
          == "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    CHECK(hex(cndl::sha1(std::string(55, 'a'))) == "c1c8bbdc22796e28c0e15163d20899b65621d65a");
    CHECK(hex(cndl::sha1(std::string(64, 'a'))) == "0098ba824b5c16427bd7a1122a5a442a25ec644d");
    CHECK(hex(cndl::sha1(std::string(1'000'000, 'a'))) == "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
}

TEST_CASE("websocket accept key", "[sha1]") {
    // the example of RFC 6455, 1.3
    auto digest = cndl::sha1("dGhlIHNhbXBsZSBub25jZQ==258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    CHECK(cndl::base64_encode({digest.data(), digest.size()}) == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}
