// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "base64.h"

#include <array>
#include <string>

using namespace std::string_view_literals;

namespace {

constexpr std::string_view base64_chars = 
             "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
             "abcdefghijklmnopqrstuvwxyz"
             "0123456789+/"sv;

// maps a character to its 6 bit value, or 255 if it is not part of the (standard) base64 alphabet
constexpr auto base64_lookup = [] {
    std::array<unsigned char, 256> table{};
    table.fill(255);
    for (std::size_t i{0}; i < base64_chars.size(); ++i) {
        table[static_cast<unsigned char>(base64_chars[i])] = static_cast<unsigned char>(i);
    }
    return table;
}();

constexpr std::byte operator""_b(unsigned long long v){
    return std::byte(v);
}

}


namespace cndl {

std::string base64_encode(std::basic_string_view<std::byte> s) {
    std::string out;
    if (s.empty()) {
        return out;
    }

    auto min_len = (s.size()*4)/3;
    out.reserve(min_len + (4 - (min_len % 4)));

    int val=0;
    int valb=-6;

    for (auto b : s) {
        val = (val<<8) | std::to_integer<int>(b);
        valb += 8;
        while (valb>=0) {
            out.push_back(base64_chars[(val>>valb)&0x3F]);
            valb-=6;
        }
    }
    if (valb>-6) {
        out.push_back(base64_chars[((val<<8)>>(valb+8))&0x3F]);
    }
    while (out.size()%4) {
        out.push_back('=');
    } 

    return out;
}

std::vector<std::byte> base64_decode(const std::string_view in) {
    std::vector<std::byte> out;
    out.reserve((in.size()*3)/4);

    int val = 0;
    int valb = -8;
    for (auto c : in) {
        auto v = base64_lookup[static_cast<unsigned char>(c)];
        if (v == 255) {
            break; // padding ('=') or a character outside the alphabet ends the input
        }
        val = ((val << 6) | v) & 0xFFFF; // only the bits not yet taken out are needed; unbounded, it would overflow
        valb += 6;
        if (valb >= 0) {
            out.emplace_back(std::byte((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

}
