// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: MIT
#include "sha1.h"

#include <bit>
#include <cstdint>

namespace cndl {

namespace {
struct Sha1 {
    std::array<std::uint32_t, 5> h{0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};

    void block(std::array<unsigned char, 64> const& chunk) {
        std::array<std::uint32_t, 80> w;
        for (std::size_t i{0}; i < 16; ++i) {
            w[i] = std::uint32_t{chunk[4*i]} << 24 | std::uint32_t{chunk[4*i + 1]} << 16
                 | std::uint32_t{chunk[4*i + 2]} << 8 | std::uint32_t{chunk[4*i + 3]};
        }
        for (std::size_t i{16}; i < 80; ++i) {
            w[i] = std::rotl(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        }
        auto [a, b, c, d, e] = h;
        for (std::size_t i{0}; i < 80; ++i) {
            std::uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            auto t = std::rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = std::rotl(b, 30);
            b = a;
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
};
}

auto sha1(std::string_view data) -> std::array<std::byte, 20> {
    Sha1 state;
    std::array<unsigned char, 64> chunk{};
    std::size_t used{0};
    auto append = [&](unsigned char c) {
        chunk[used++] = c;
        if (used == chunk.size()) {
            state.block(chunk);
            used = 0;
        }
    };
    for (char c : data) {
        append(static_cast<unsigned char>(c));
    }
    // padding: a 1 bit, zeros up to 56 bytes in the last block, the message length in bits (big endian)
    std::uint64_t const bits = std::uint64_t{data.size()} * 8;
    append(0x80);
    while (used != 56) {
        append(0);
    }
    for (int shift{56}; shift >= 0; shift -= 8) {
        append(static_cast<unsigned char>(bits >> shift));
    }

    std::array<std::byte, 20> digest;
    for (std::size_t i{0}; i < 20; ++i) {
        digest[i] = static_cast<std::byte>(state.h[i / 4] >> (24 - 8 * (i % 4)));
    }
    return digest;
}

}
