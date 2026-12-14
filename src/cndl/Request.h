// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace cndl {

// header field names are case-insensitive (RFC 9110, 5.1); ASCII only, independent of the locale
struct CaseInsensitiveHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept {
        std::size_t h = 14695981039346656037ull; // FNV-1a
        for (unsigned char c : s) {
            h = (h ^ ((c >= 'A' and c <= 'Z') ? c + ('a' - 'A') : c)) * 1099511628211ull;
        }
        return h;
    }
};
struct CaseInsensitiveEqual {
    using is_transparent = void;
    bool operator()(std::string_view l, std::string_view r) const noexcept {
        auto lower = [](unsigned char c) { return (c >= 'A' and c <= 'Z') ? c + ('a' - 'A') : c; };
        return l.size() == r.size() and std::equal(l.begin(), l.end(), r.begin(), [&](char a, char b) {
            return lower(a) == lower(b);
        });
    }
};

struct Request {
    struct Header {
        // names are case-sensitive (e.g. of url_args); the header fields use HeaderFieldMap
        using FieldMap = std::unordered_multimap<std::string, std::string>;
        // the header fields: found independent of the case of the name (the names are stored in lower case)
        using HeaderFieldMap = std::unordered_multimap<std::string, std::string, CaseInsensitiveHash, CaseInsensitiveEqual>;

        struct BodyArg {
            HeaderFieldMap fields; // the parameters of Content-Disposition (name, filename) and the headers of the part
            std::vector<std::byte> content;
        };
        using BodyArgMap = std::unordered_multimap<std::string, BodyArg>;

        std::string method;
        std::string resource;    // the path for the resource (excl. parameters)
        // the requested URL (incl. parameters), percent-decoded as a whole, e.g. for display. Do not parse it: an
        // encoded delimiter (%3F, %26, %3D) looks like a real one, use resource and url_args instead. It may contain
        // any byte, incl. NUL and line breaks: escape it before logging
        std::string url;
        std::string version;

        std::map<std::string, std::string> cookies;
        HeaderFieldMap fields;
        FieldMap url_args;

        BodyArgMap body_args;    // arguments that were passed via multipart/form-data

        std::size_t content_length{0}; // requests with a Transfer-Encoding (chunked) are refused, see parse_header
    };

    using MessageBody = std::vector<std::byte>;
    Header header;
    MessageBody message_body;
};

using KV_Pair = std::pair<std::string, std::string>;
using FieldVal  = std::variant<std::string, KV_Pair>;

// splits str at the delimiters into values and key=value pairs. With quoted_strings, delimiters (and '=') inside a
// quoted-string are not split at, and the quoted-string is unescaped (RFC 9110, 5.6.4)
std::vector<FieldVal> extractFieldVals(std::string_view str, std::string_view delimiter=";,", bool quoted_strings=true);

std::string url_unescape(std::string_view str);
Request::Header::HeaderFieldMap parse_fields(std::string_view fields);
// more than max_parts parts: Error 413
Request::Header::BodyArgMap readMultipartBody(std::string_view body, std::string_view boundary,
                                              std::size_t max_parts = std::numeric_limits<std::size_t>::max());
Request::Header parse_header(std::string_view request);

}
