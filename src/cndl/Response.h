// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include "Error.h"
#include "unique_function.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <time.h>

namespace cndl {

// header field names are case-insensitive (RFC 9110, 5.1); ASCII only, independent of the locale
struct CaseInsensitiveLess {
    using is_transparent = void;
    bool operator()(std::string_view l, std::string_view r) const noexcept {
        auto lower = [](unsigned char c) { return (c >= 'A' and c <= 'Z') ? c + ('a' - 'A') : c; };
        return std::lexicographical_compare(begin(l), end(l), begin(r), end(r), [&](unsigned char a, unsigned char b) {
            return lower(a) < lower(b);
        });
    }
};

// SameSite attribute of a cookie; omit sends none (the browser decides, usually Lax). none_ (cross-site) needs secure
enum class SameSite { lax, strict, none_, omit };

// the defaults are the safe ones: Secure, HttpOnly (not readable by scripts) and SameSite=Lax
struct CookieAttributes {
    std::variant<std::monostate, struct tm, std::chrono::seconds> lifetime{std::monostate{}};
    bool http_only {true};
    bool secure {true};
    std::optional<std::string> path{};
    std::optional<std::string> domain{};
    SameSite same_site {SameSite::lax};
};

struct Response {
    using ErrorBodyGenerator = std::function<std::string(int code, std::string_view msg)>;

    using MessageBody = std::vector<std::byte>;

    std::string version {"HTTP/1.1"};
    int status_code {200};
    std::string reason_phrase {""}; // if empty, will be auto filled
    using FieldMap = std::multimap<std::string, std::string, CaseInsensitiveLess>;
    FieldMap fields{{"Content-Type", "text/html; charset=utf-8"}};

    std::optional<MessageBody> message_body;

    Response() = default;
    Response(Error const& from_error, ErrorBodyGenerator pageGenerator={});

    template<typename CharT>
    Response(std::span<const CharT> body) {
        auto bytes = std::as_bytes(body);
        message_body = MessageBody{bytes.begin(), bytes.end()};
    }

    Response(std::string_view body) : Response{std::span{body.data(), body.size()}} {
    }

    Response(std::string const& body) : Response{std::span{body.data(), body.size()}} {
    }
    
    Response(std::vector<std::byte> body) : message_body{std::move(body)} {
    }

    void setCookie(std::string_view name, std::string_view value, CookieAttributes attributes={});

    void setContentTypeFromExtension(std::string_view extension);
    
    static std::string_view contentTypeLookup(std::string_view extension);

    // with_body=false for responses to HEAD requests: the header (incl. Content-Length) is the same, the body is not sent
    std::vector<std::byte> serialize(bool with_body=true) const;
};

}
