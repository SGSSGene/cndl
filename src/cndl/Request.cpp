// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "Request.h"
#include "Error.h"
#include "overloaded.h"

#include <algorithm>
#include <charconv>
#include <optional>
#include <span>

namespace cndl {

std::string url_unescape(std::string_view str) {
    std::string unescaped;
    std::size_t start{0};
    while (true) {
        auto pos = str.find('%', start);
        unescaped += str.substr(start, pos-start);
        if (pos == std::string_view::npos) {
            break;
        }
        auto is_hex = [](char c) {
            return (c >= '0' and c <= '9') or (c >= 'a' and c <= 'f') or (c >= 'A' and c <= 'F');
        };
        if (pos + 2 >= str.size() or not is_hex(str[pos+1]) or not is_hex(str[pos+2])) {
            throw Error(400, "Bad URL escaping");
        }
        int val{};
        std::from_chars(str.data()+pos+1, str.data()+pos+3, val, 16);
        unescaped += char(val);
        start = pos+3;
    }
    return unescaped;
}

std::string to_lower(std::string str) {
    std::transform(begin(str), end(str), begin(str), [](unsigned char c) { return static_cast<char>(::tolower(c)); }); // unsigned char: ::tolower is UB for negative values
    return str;
}

std::string to_lower(std::string_view str) {
    return to_lower(std::string{str});
}

std::vector<FieldVal> extractFieldVals(std::string_view str, std::string_view delimiters, bool quoted_strings) {
    if (str.empty()) {
        return {};
    }

    using namespace std::string_view_literals;

    // the position of the first of chars that is not inside a quoted-string (RFC 9110, 5.6.4), or npos
    auto find_unquoted = [&](std::string_view s, std::string_view chars, std::size_t pos) {
        bool in_quotes = false;
        for (; pos < s.size(); ++pos) {
            if (in_quotes) {
                if (s[pos] == '\\') {
                    ++pos; // quoted-pair: the next character is taken literally
                } else if (s[pos] == '"') {
                    in_quotes = false;
                }
            } else if (quoted_strings and s[pos] == '"') {
                in_quotes = true;
            } else if (chars.find(s[pos]) != std::string_view::npos) {
                return pos;
            }
        }
        return std::string_view::npos;
    };

    auto spaces = " \t";
    auto trim = [&](std::string_view v) {
        auto b = v.find_first_not_of(spaces);
        if (b == std::string_view::npos) {
            return std::string_view{};
        }
        return v.substr(b, v.find_last_not_of(spaces) - b + 1);
    };

    auto remove_quots = [&](std::string_view v) {
        // without quoted_strings, quotes are ordinary characters (e.g. in a URL query) and are kept
        if (not quoted_strings or v.size() < 2 or v[0] != '"' or v[v.size()-1] != '"') {
            return std::string{v};
        }
        v = v.substr(1, v.size()-2);
        std::string unescaped;
        for (std::size_t i{0}; i < v.size(); ++i) {
            if (v[i] == '\\' and i + 1 < v.size()) {
                ++i;
            }
            unescaped += v[i];
        }
        return unescaped;
    };

    std::vector<FieldVal> fields;

    auto start {0uz};
    while (true) {
        start = str.find_first_not_of(spaces, start);
        if (start == std::string_view::npos) {
            break; // only whitespace (or nothing) left after the last delimiter
        }
        auto end = find_unquoted(str, delimiters, start);
        auto chunk = str.substr(start, end-start);
        if (chunk.empty()) {
            // an empty list element (e.g. "a, , b" or "a=1&&b=2") is skipped, the rest is still parsed (RFC 9110, 5.6.1)
            start = end + 1;
            continue;
        }
        chunk = chunk.substr(0, chunk.find_last_not_of(spaces)+1);
        if (chunk.empty()) {
            break;
        }
        auto eq_sign = find_unquoted(chunk, "=", 0);
        if (eq_sign != std::string_view::npos) {
            fields.emplace_back(std::make_pair(remove_quots(trim(chunk.substr(0, eq_sign))), remove_quots(trim(chunk.substr(eq_sign+1)))));
        } else {
            fields.emplace_back(remove_quots(chunk));
        }

        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }

    return fields;
}

namespace {
// token characters (RFC 9110, 5.6.2)
bool is_tchar(char c) {
    return (c >= '0' and c <= '9') or (c >= 'a' and c <= 'z') or (c >= 'A' and c <= 'Z')
        or std::string_view{"!#$%&'*+-.^_`|~"}.find(c) != std::string_view::npos;
}
// control characters (CTL) other than HTAB, incl. CR, LF and NUL: never allowed in a field value (RFC 9110, 5.5)
bool is_ctl(char c) {
    auto u = static_cast<unsigned char>(c);
    return (u < 0x20 and c != '\t') or u == 0x7f;
}
// uri-host [ ":" port ] (RFC 3986, 3.2.2): reg-name, IPv4 or a bracketed IP literal. Only the characters that may occur;
// an empty Host is valid (a request target without authority)
bool is_valid_host(std::string_view host) {
    return std::ranges::all_of(host, [](char c) {
        return (c >= '0' and c <= '9') or (c >= 'a' and c <= 'z') or (c >= 'A' and c <= 'Z')
            or std::string_view{"-._~!$&'()*+,;=%:[]"}.find(c) != std::string_view::npos;
    });
}
}

Request::Header::HeaderFieldMap parse_fields(std::string_view fields) {
    Request::Header::HeaderFieldMap fields_map;
    std::string_view illegal_chars{" \t\r\n"};
    std::size_t pos{0};
    while (pos < fields.size()) {
        auto const eol = fields.find("\r\n", pos);
        if (eol == std::string_view::npos) {
            break;
        }
        std::string_view line = fields.substr(pos, eol-pos);
        auto colon_idx = line.find(':');
        if (colon_idx == std::string_view::npos || colon_idx == 0) {
            throw Error(400, "invalid header field");
        }

        std::string field_name = to_lower(line.substr(0, colon_idx));
        if (not std::all_of(begin(field_name), end(field_name), is_tchar)) {
            throw Error(400, "invalid header field name");
        }
        // e.g. a bare LF: a proxy that treats it as a line end would see other header fields (request smuggling)
        if (std::any_of(begin(line) + colon_idx + 1, end(line), is_ctl)) {
            throw Error(400, "invalid character in header field value");
        }

        std::string field_value; // an empty field value is valid (RFC 9110)
        auto field_val_beg = line.find_first_not_of(illegal_chars, colon_idx+1);
        if (field_val_beg != std::string_view::npos) {
            auto field_val_end = line.find_last_not_of(illegal_chars);
            field_value = line.substr(field_val_beg, field_val_end-field_val_beg+1);
        }

        fields_map.emplace(std::move(field_name), std::move(field_value));
        pos = eol+2;
    }
    return fields_map;
}

Request::Header parse_header(std::string_view request) {
    using namespace std::string_view_literals;

    Request::Header header;

    auto first_line_end = request.find("\r\n"sv);
    if (first_line_end == std::string_view::npos) {
        throw Error(400, "invalid Request-Line");
    }

    // only search within the request line, never in the header fields
    auto request_line = request.substr(0, first_line_end);

    auto method_end = request_line.find(' ');
    if (method_end == std::string_view::npos) {
        throw Error(400, "invalid Request-Line");
    }

    auto URL_end = request_line.find(' ', method_end+1);
    if (URL_end == std::string_view::npos) {
        throw Error(400, "invalid Request-Line");
    }

    auto raw_url = std::string_view{request.data()+method_end+1, URL_end-method_end-1};
    auto method  = request_line.substr(0, method_end);
    auto version = request_line.substr(URL_end+1);

    // method = token (RFC 9110, 9.1)
    if (method.empty() or not std::all_of(begin(method), end(method), is_tchar)) {
        throw Error(400, "invalid method");
    }

    // HTTP-version = "HTTP/" DIGIT "." DIGIT (RFC 9112, 2.3); this also rejects extra spaces in the request line
    auto is_digit = [](char c) { return c >= '0' and c <= '9'; };
    if (version.size() != 8 or not version.starts_with("HTTP/") or not is_digit(version[5]) or version[6] != '.'
        or not is_digit(version[7])) {
        throw Error(400, "invalid HTTP version");
    }
    if (version[5] != '1') {
        throw Error(505, "HTTP version not supported");
    }

    if (std::any_of(begin(raw_url), end(raw_url), is_ctl) or raw_url.find('\t') != std::string_view::npos) {
        throw Error(400, "invalid character in request target");
    }

    // request-target (RFC 9112, 3.2): origin-form, absolute-form, or asterisk-form (OPTIONS only).
    // An absolute-form target is turned into origin-form, its authority replaces the Host header (RFC 9112, 3.2.2)
    std::string origin_form;
    std::optional<std::string> authority;
    if (raw_url.starts_with('/') or (raw_url == "*" and method == "OPTIONS")) {
        // used as is
    } else if (auto scheme_end = raw_url.find("://"); scheme_end != std::string_view::npos
               and (to_lower(raw_url.substr(0, scheme_end)) == "http" or to_lower(raw_url.substr(0, scheme_end)) == "https")) {
        auto rest = raw_url.substr(scheme_end + 3);
        auto authority_end = std::min(rest.find_first_of("/?"), rest.size());
        authority = std::string{rest.substr(0, authority_end)};
        if (authority->empty()) {
            throw Error(400, "invalid request target");
        }
        auto path = rest.substr(authority_end);
        origin_form = (path.starts_with('/') ? "" : "/") + std::string{path};
        raw_url = origin_form;
    } else {
        throw Error(400, "invalid request target");
    }

    header.method = method;
    header.url = url_unescape(raw_url);
    // split off the query before unescaping, an encoded '?' (%3F) belongs to the path
    auto const raw_path = raw_url.substr(0, raw_url.find('?'));
    // an encoded slash would be taken for a path separator by the routes (and file lookups) once decoded; it is refused,
    // like web servers do by default
    if (to_lower(raw_path).find("%2f") != std::string::npos) {
        throw Error(400, "encoded slash in request path");
    }
    header.resource = url_unescape(raw_path);
    if (header.resource.find('\0') != std::string::npos) {
        // no valid path contains it, and it would end the path for any C api (e.g. "/a.txt%00.png" opening "a.txt")
        throw Error(400, "NUL in request path");
    }
    header.version = version;

    auto trailer_idx = raw_url.find('?');
    if (trailer_idx != std::string_view::npos and trailer_idx + 1 < raw_url.size()) {
        std::string_view args_part = raw_url.substr(trailer_idx+1); // drop the '?'
        args_part = args_part.substr(0, args_part.find('#'));

        // query components encode spaces as '+' (application/x-www-form-urlencoded)
        auto query_unescape = [](std::string str) {
            std::replace(begin(str), end(str), '+', ' ');
            return url_unescape(str);
        };
        auto fields = extractFieldVals(args_part, "&"sv, false); // quotes are not special in a URL
        for (auto const& f: fields) {
            std::visit(detail::overloaded{
                [&](KV_Pair const& pair) {
                    header.url_args.emplace(
                        query_unescape(pair.first),
                        query_unescape(pair.second));
                },
                [&](std::string const& str) {
                    header.url_args.emplace(
                        query_unescape(str),
                        "");
                }
            }, f);
        }
    }

    header.fields = parse_fields(request.substr(first_line_end+2));
    if (authority) {
        header.fields.erase("host");
        header.fields.emplace("host", std::move(*authority));
    }

    // a transfer coding (e.g. chunked) changes the message framing; it is not supported,
    // so refuse the request instead of misreading the body as the next request (request smuggling)
    if (header.fields.contains("transfer-encoding")) {
        throw Error(501, "transfer-encoding is not supported");
    }

    auto [cl_begin, cl_end] = header.fields.equal_range("content-length");
    for (auto cl_it = cl_begin; cl_it != cl_end; ++cl_it) {
        std::string_view sv{cl_it->second};
        std::size_t content_length{};
        auto res = std::from_chars(sv.data(), sv.data() + sv.size(), content_length);
        if (sv.empty() or res.ec != std::errc{} or res.ptr != sv.data() + sv.size()) {
            throw Error(400, "invalid content-length");
        }
        if (cl_it != cl_begin and content_length != header.content_length) {
            throw Error(400, "conflicting content-length");
        }
        header.content_length = content_length;
    }

    // a HTTP/1.1 request needs exactly one Host header (RFC 9112, 3.2)
    if (auto host_count = header.fields.count("host"); host_count > 1 or (host_count == 0 and version != "HTTP/1.0")) {
        throw Error(400, "missing or duplicate Host header");
    }
    if (auto host = header.fields.find("host"); host != header.fields.end() and not is_valid_host(host->second)) {
        throw Error(400, "invalid Host header");
    }

    auto cookies = header.fields.equal_range("cookie");
    while (cookies.first != cookies.second) {
        // cookies are separated by ';' only and are no quoted-strings (RFC 6265, 4.2.1): a stray quote in one must not
        // swallow the others
        auto extracted = extractFieldVals(cookies.first->second, ";"sv, false);
        for (auto const& c : extracted) {
            if (auto kvp = std::get_if<KV_Pair>(&c); kvp) {
                std::string_view value{kvp->second};
                if (value.size() >= 2 and value.front() == '"' and value.back() == '"') {
                    value = value.substr(1, value.size() - 2); // a quoted cookie-value
                }
                // of several cookies of one name, the first is kept: browsers send the one with the most specific path
                // first (RFC 6265, 5.4)
                header.cookies.try_emplace(kvp->first, value);
            }
        }
        ++cookies.first;
    }

    return header;
}


namespace {
// browsers send backslashes in names and file names literally (e.g. "C:\dir"), other clients escape them and quotes
// with a backslash: only \\ and \" are taken as escapes. The other backslashes are doubled, for extractFieldVals.
// Only those in quoted-strings: elsewhere a backslash is an ordinary character
std::string keep_literal_backslashes(std::string_view value) {
    std::string result;
    bool in_quotes{false};
    for (std::size_t i{0}; i < value.size(); ++i) {
        result += value[i];
        if (value[i] == '"') {
            in_quotes = not in_quotes;
        } else if (in_quotes and value[i] == '\\') {
            if (i + 1 < value.size() and (value[i+1] == '\\' or value[i+1] == '"')) {
                result += value[++i]; // a quote that is escaped does not end the quoted-string
            } else {
                result += '\\';
            }
        }
    }
    return result;
}
}

Request::Header::BodyArgMap readMultipartBody(std::string_view body, std::string_view boundary, std::size_t max_parts) {
    using namespace std::string_view_literals;
    Request::Header::BodyArgMap body_args;

    // 1 to 70 characters (RFC 2046, 5.1.1): an empty one would take any "CRLF--" in a part for a delimiter
    if (boundary.empty() or boundary.size() > 70) {
        throw Error(400, "invalid boundary in multipart body");
    }

    // a delimiter is CRLF "--" boundary (RFC 2046), the first one may start at the very beginning of the body
    std::string const delimiter = "\r\n--" + std::string{boundary};
    std::size_t start{};
    if (body.starts_with(std::string_view{delimiter}.substr(2))) {
        start = delimiter.size() - 2;
    } else if (auto first = body.find(delimiter); first != std::string_view::npos) {
        start = first + delimiter.size(); // skip the preamble
    } else {
        throw Error(400, "missing boundary in multipart body");
    }
    while (true) {
        if (body.substr(start, 2) == "--"sv) {
            break; // close delimiter, the rest is the epilogue
        }
        if (body_args.size() >= max_parts) {
            throw Error(413, "too many parts in multipart body");
        }
        start = std::min(body.find_first_not_of(" \t", start), body.size()); // transport padding
        if (body.substr(start, 2) != "\r\n"sv) {
            throw Error(400, "missing CRLF after boundary");
        }
        start += 2;
        auto body_end = body.find(delimiter, start);
        if (body_end == std::string_view::npos) {
            throw Error(400, "missing closing boundary in multipart body");
        }
        auto content = body.substr(start, body_end-start);

        auto header_end = content.find("\r\n\r\n");
        if (header_end == std::string_view::npos) {
            throw Error(400, "missing header information in multipart body");
        }
        auto fields = parse_fields(content.substr(0, header_end+2));

        auto cd_it = fields.find("content-disposition");
        if (cd_it == fields.end()) {
            throw Error(400, "missing content-disposition header in multipart body");
        }

        auto cd_split = extractFieldVals(keep_literal_backslashes(cd_it->second));
        auto name_it = std::find_if(begin(cd_split), end(cd_split), [](FieldVal const& fv){
            // parameter names are case-insensitive (RFC 9110, 5.6.6)
            return std::holds_alternative<KV_Pair>(fv) and to_lower(std::get<KV_Pair>(fv).first) == "name";
        });
        if (name_it == cd_split.end()) {
            throw Error(400, "missing name field in content-disposition");
        }

        Request::Header::BodyArg ba;
        for (auto const& s : cd_split) {
            std::visit(detail::overloaded{
                [&](std::string const& s) {ba.fields.emplace(s, "");},
                [&](KV_Pair const& kv) {ba.fields.emplace(kv.first, kv.second);}
            }, s);
        }
        for (auto const& [k, v] : fields) {
            ba.fields.emplace(k, v);
        }

        auto body_content = content.substr(header_end+4);
        auto const content_bytes = std::as_bytes(std::span{body_content}); // one copy, sized up front
        ba.content.assign(content_bytes.begin(), content_bytes.end());
        body_args.emplace(std::get<KV_Pair>(*name_it).second, std::move(ba));
        start = body_end + delimiter.size();
    }
    return body_args;
}

}
