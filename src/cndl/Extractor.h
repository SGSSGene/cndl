// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include <charconv>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace cndl {

template<typename T>
struct Extractor;

template<>
struct Extractor<std::string_view> {
    template<typename IterPairT>
    static bool extract(IterPairT in, std::string_view& out) noexcept {
        out = std::string_view{in.first, std::size_t(in.second-in.first)};
        return true;
    }
};

template<>
struct Extractor<std::string> {
    template<typename IterPairT>
    static bool extract(IterPairT in, std::string& out) noexcept {
        out = std::string{in.first, in.second};
        return true;
    }
};

// numbers (integers and floating point, e.g. int, unsigned, std::size_t, double); the whole match must be the number,
// a value out of range does not match (the request gets 404)
template<typename T>
    requires (std::is_arithmetic_v<T> and not std::is_same_v<T, bool>)
struct Extractor<T> {
    template<typename IterPairT>
    static bool extract(IterPairT in, T& out) noexcept {
        auto res = std::from_chars(in.first, in.second, out);
        if (res.ptr != in.second or res.ec != std::errc{}) {
            return false;
        }
        return true;
    }
};

}
