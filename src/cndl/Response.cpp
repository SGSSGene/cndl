// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "Response.h"
#include "DateStrHelper.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

namespace cndl {

using namespace std::string_literals;
using namespace std::string_view_literals;

namespace {

const std::unordered_map<int, std::string_view> code2reason {
    // 1xx switching protocols
    {101, "Switching Protocols"},

    // 2xx success
    {200, "OK"},
    {201, "Created"},
    {202, "Accepted"},
    {203, "Non-Authoritative Information"},
    {204, "No Content"},
    {205, "Reset Content"},
    {206, "Partial Content"},
    {207, "Multi-Status"},
    {208, "Already Reported"},
    {226, "IM Used"},

    // 3xx redirection
    {300, "Multiple Choices"},
    {301, "Moved Permanently"},
    {302, "Found"},
    {303, "See Other"},
    {304, "Not Modified"},
    {305, "Use Proxy"},
    {306, "Switch Proxy"},
    {307, "Temporary Redirect"},
    {308, "Permanent Redirect"},

    // 4xx client errors
    {400, "Bad Request"},
    {401, "Unauthorized"},
    {402, "Payment Required"},
    {403, "Forbidden"},
    {404, "Not Found"},
    {405, "Method Not Allowed"},
    {406, "Not Acceptable"},
    {407, "Proxy Authentication Required"},
    {408, "Request Timeout"},
    {409, "Conflict"},

    {410, "Gone"},
    {411, "Length Required"},
    {412, "Precondition Failed"},
    {413, "Payload Too Large"},
    {414, "URI Too Long"},
    {415, "Unsupported Media Type"},
    {416, "Range Not Satisfiable"},
    {417, "Expectation Failed"},
    {418, "I'm a teapot"},

    {421, "Misdirected Request"},
    {422, "Unprocessable Entity"},
    {423, "Locked"},
    {424, "Failed Dependency"},
    {425, "Too Early"},
    {426, "Upgrade Required"},
    {428, "Precondition Required"},
    {429, "Too Many Requests"},

    {431, "Request Header Fields Too Large"},
    {451, "Unavailable For Legal Reasons"},


    // 5xx server errors
    {500, "Internal Server Error"},
    {501, "Not Implemented"},
    {502, "Bad Gateway"},
    {503, "Service Unavailable"},
    {504, "Gateway Timeout"},
    {505, "HTTP Version Not Supported"},
    {506, "Variant Also Negotiates"},
    {507, "Insufficient Storage"},
    {508, "Loop Detected"},
    {510, "Not Extended"},
    {511, "Network Authentication Required"},
};

const std::unordered_map<std::string_view, std::string_view> extension_lookup_table {
    {"html", "text/html"},
    {"htm", "text/html"},
    {"shtml", "text/html"},
    {"css", "text/css"},
    {"xml", "text/xml"},
    {"gif", "image/gif"},
    {"jpeg", "image/jpeg"},
    {"jpg", "image/jpeg"},
    {"js", "application/javascript"},
    {"mjs", "application/javascript"},
    {"map", "application/json"}, // source maps
    {"md", "text/markdown"},
    {"csv", "text/csv"},
    {"avif", "image/avif"},
    {"ttf", "font/ttf"},
    {"otf", "font/otf"},
    {"atom", "application/atom+xml"},
    {"rss", "application/rss+xml"},
    {"mml", "text/mathml"},
    {"txt", "text/plain"},
    {"jad", "text/vnd.sun.jme.app-descriptor"},
    {"wml", "text/vnd.wap.wml"},
    {"htc", "text/x-component"},
    {"png", "image/png"},
    {"svg", "image/svg+xml"},
    {"svgz", "image/svg+xml"},
    {"tif", "image/tiff"},
    {"tiff", "image/tiff"},
    {"wbmp", "image/vnd.wap.wbmp"},
    {"webp", "image/webp"},
    {"ico", "image/x-icon"},
    {"jng", "image/x-jng"},
    {"bmp", "image/x-ms-bmp"},
    {"woff", "font/woff"},
    {"woff2", "font/woff2"},
    {"jar", "application/java-archive"},
    {"war", "application/java-archive"},
    {"ear", "application/java-archive"},
    {"json", "application/json"},
    {"hqx", "application/mac-binhex40"},
    {"doc", "application/msword"},
    {"pdf", "application/pdf"},
    {"ps", "application/postscript"},
    {"eps", "application/postscript"},
    {"ai", "application/postscript"},
    {"rtf", "application/rtf"},
    {"m3u8", "application/vnd.apple.mpegurl"},
    {"kml", "application/vnd.google-earth.kml+xml"},
    {"kmz", "application/vnd.google-earth.kmz"},
    {"xls", "application/vnd.ms-excel"},
    {"eot", "application/vnd.ms-fontobject"},
    {"ppt", "application/vnd.ms-powerpoint"},
    {"odg", "application/vnd.oasis.opendocument.graphics"},
    {"odp", "application/vnd.oasis.opendocument.presentation"},
    {"ods", "application/vnd.oasis.opendocument.spreadsheet"},
    {"odt", "application/vnd.oasis.opendocument.text"},
    {"wmlc", "application/vnd.wap.wmlc"},
    {"7z", "application/x-7z-compressed"},
    {"cco", "application/x-cocoa"},
    {"jardiff", "application/x-java-archive-diff"},
    {"jnlp", "application/x-java-jnlp-file"},
    {"run", "application/x-makeself"},
    {"pl", "application/x-perl"},
    {"pm", "application/x-perl"},
    {"prc", "application/x-pilot"},
    {"pdb", "application/x-pilot"},
    {"rar", "application/x-rar-compressed"},
    {"rpm", "application/x-redhat-package-manager"},
    {"sea", "application/x-sea"},
    {"swf", "application/x-shockwave-flash"},
    {"sit", "application/x-stuffit"},
    {"tcl", "application/x-tcl"},
    {"tk", "application/x-tcl"},
    {"der", "application/x-x509-ca-cert"},
    {"pem", "application/x-x509-ca-cert"},
    {"crt", "application/x-x509-ca-cert"},
    {"xpi", "application/x-xpinstall"},
    {"xhtml", "application/xhtml+xml"},
    {"xspf", "application/xspf+xml"},
    {"zip", "application/zip"},
    {"bin", "application/octet-stream"},
    {"exe", "application/octet-stream"},
    {"dll", "application/octet-stream"},
    {"deb", "application/octet-stream"},
    {"dmg", "application/octet-stream"},
    {"iso", "application/octet-stream"},
    {"img", "application/octet-stream"},
    {"msi", "application/octet-stream"},
    {"msp", "application/octet-stream"},
    {"msm", "application/octet-stream"},
    {"mid", "audio/midi"},
    {"midi", "audio/midi"},
    {"kar", "audio/midi"},
    {"mp3", "audio/mpeg"},
    {"ogg", "audio/ogg"},
    {"m4a", "audio/x-m4a"},
    {"ra", "audio/x-realaudio"},
    {"3gpp", "video/3gpp"},
    {"3gp", "video/3gpp"},
    {"ts", "video/mp2t"},
    {"mp4", "video/mp4"},
    {"mpeg", "video/mpeg"},
    {"mpg", "video/mpeg"},
    {"mov", "video/quicktime"},
    {"webm", "video/webm"},
    {"flv", "video/x-flv"},
    {"m4v", "video/x-m4v"},
    {"mng", "video/x-mng"},
    {"asx", "video/x-ms-asf"},
    {"asf", "video/x-ms-asf"},
    {"wmv", "video/x-ms-wmv"},
    {"avi", "video/x-msvideo"},
    {"wasm", "application/wasm"},
};

}

Response::Response(Error const& from_error, ErrorBodyGenerator pageGenerator)
  : Response{}
{
    status_code = from_error.code();

    if (pageGenerator) {
        std::string body = pageGenerator(status_code, from_error.what());
        message_body.emplace();
        std::transform(begin(body), end(body), std::back_inserter(*message_body), [](char c) { return std::byte{static_cast<unsigned char>(c)}; });
    } else {
        std::string_view what{from_error.what()};
        fields.erase("Content-Type");
        fields.emplace("Content-Type", "text/plain; charset=utf-8");
        message_body.emplace();
        std::transform(begin(what), end(what), std::back_inserter(*message_body), [](char c) { return std::byte{static_cast<unsigned char>(c)}; });
    }
}

namespace {
// RFC 6265, 4.1.1: a value from user input must not be able to add attributes or further cookies
bool is_cookie_name(std::string_view name) { // a token (RFC 9110, 5.6.2)
    return not name.empty() and std::ranges::all_of(name, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) or std::string_view{"!#$%&'*+-.^_`|~"}.find(c) != std::string_view::npos;
    });
}
bool is_cookie_value(std::string_view value) {
    if (value.size() >= 2 and value.front() == '"' and value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    // cookie-octets: visible US-ASCII except DQUOTE, comma, semicolon and backslash
    return std::ranges::all_of(value, [](char c) {
        return c > 0x20 and c < 0x7f and c != '"' and c != ',' and c != ';' and c != '\\';
    });
}
bool is_cookie_attribute_value(std::string_view value) { // any CHAR except CTLs or ";"
    return std::ranges::all_of(value, [](char c) { return c >= 0x20 and c < 0x7f and c != ';'; });
}
}

void Response::setCookie(std::string_view name, std::string_view value, CookieAttributes attributes) {
    if (not is_cookie_name(name)) {
        throw std::invalid_argument("invalid cookie name");
    }
    if (not is_cookie_value(value)) {
        throw std::invalid_argument("invalid cookie value"); // e.g. encode it (base64, percent-encoding) first
    }
    if ((attributes.path and not is_cookie_attribute_value(*attributes.path))
        or (attributes.domain and not is_cookie_attribute_value(*attributes.domain))) {
        throw std::invalid_argument("invalid cookie path or domain");
    }
    if (attributes.same_site == SameSite::none_ and not attributes.secure) {
        throw std::invalid_argument("SameSite=None needs Secure");
    }
    std::string val = std::string{name} + "=" + std::string{value};
    if (auto expires = std::get_if<struct tm>(&attributes.lifetime); expires) {
        val += "; Expires=" + mkdatestr(*expires);
    }
    if (auto max_age = std::get_if<std::chrono::seconds>(&attributes.lifetime); max_age) {
        val += "; Max-Age=" + std::to_string(max_age->count());
    }
    if (attributes.secure) {
        val += "; Secure";
    }
    if (attributes.http_only) {
        val += "; HttpOnly";
    }
    if (attributes.path) {
        val += "; Path="+*attributes.path;
    }
    if (attributes.domain) {
        val += "; Domain="+*attributes.domain;
    }
    switch (attributes.same_site) {
    case SameSite::lax:    val += "; SameSite=Lax"; break;
    case SameSite::strict: val += "; SameSite=Strict"; break;
    case SameSite::none_:  val += "; SameSite=None"; break;
    case SameSite::omit:   break;
    }

    fields.emplace("Set-Cookie", std::move(val));
}

std::vector<std::byte> Response::serialize(bool with_body) const {
    using namespace std::string_view_literals;

    std::vector<std::byte> serialized;
    auto append_str = [](std::vector<std::byte>& target, auto const& str) {
        std::transform(begin(str), end(str), std::back_inserter(target), [](char c) { return std::byte{static_cast<unsigned char>(c)}; });
    };

    append_str(serialized, version);
    append_str(serialized, " "sv);
    append_str(serialized, std::to_string(status_code));
    append_str(serialized, " "sv);

    // refuse to serialize values that would end the line early (response splitting / header injection)
    auto check_line = [](std::string_view str) {
        if (str.find_first_of("\r\n\0"sv) != std::string_view::npos) {
            throw Error(500, "invalid character in response header");
        }
    };
    check_line(version);
    check_line(reason_phrase);
    for (auto const& [name, val] : fields) {
        check_line(name);
        check_line(val);
    }

    if (reason_phrase.empty()) {
        // the reason phrase is optional (RFC 9112), leave it empty for codes we do not know
        if (auto it = code2reason.find(status_code); it != code2reason.end()) {
            append_str(serialized, it->second);
        }
    } else {
        append_str(serialized, reason_phrase);
    }
    append_str(serialized, "\r\n"sv);

    // 1xx, 204 and 304 responses never carry a body (and must not announce one)
    bool const may_have_body = status_code >= 200 and status_code != 204 and status_code != 304;

    auto is_field = [](std::string_view name, std::string_view lower_case) {
        return std::ranges::equal(name, lower_case, [](char l, char r) {
            return ::tolower(static_cast<unsigned char>(l)) == r;
        });
    };
    // A Content-Length of the handler is sent as it is, except where it would be wrong: never on 1xx and 204 (RFC 9110,
    // 8.6), and not if it differs from the body that follows (a keep-alive client would wait for the rest, or take the
    // next response as body). A HEAD response (no body sent) keeps it, it tells the size of the GET response
    bool const no_length = status_code < 200 or status_code == 204;
    auto const body_length = std::to_string(message_body ? message_body->size() : 0);
    bool const own_length = may_have_body and with_body
                            and not (fields.count("Content-Length") == 1 and fields.find("Content-Length")->second == body_length);

    for (auto const& [name, val] : fields) {
        if (not may_have_body and is_field(name, "content-type"sv)) {
            continue; // there is no content to describe (and 304 must not send representation metadata, RFC 9110 15.4.5)
        }
        if ((no_length or own_length) and is_field(name, "content-length"sv)) {
            continue;
        }
        append_str(serialized, name);
        append_str(serialized, ": "sv);
        append_str(serialized, val);
        append_str(serialized, "\r\n"sv);
    }

    if (status_code >= 200 and fields.find("Date") == fields.end()) {
        // an origin server with a clock must send it (RFC 9110, 6.6.1; optional for 1xx)
        struct timespec now{};
        clock_gettime(CLOCK_REALTIME, &now);
        append_str(serialized, "Date: "sv);
        append_str(serialized, mkdatestr(now));
        append_str(serialized, "\r\n"sv);
    }

    if (may_have_body and (own_length or fields.find("Content-Length") == fields.end())) {
        // without a Content-Length a keep-alive client would wait for the body until the connection closes
        append_str(serialized, "Content-Length: "sv);
        append_str(serialized, body_length);
        append_str(serialized, "\r\n"sv);
    }
    append_str(serialized, "\r\n"sv);

    // a body set anyway is dropped: the client reads none, it would be taken for the start of the next response
    if (message_body and with_body and may_have_body) {
        serialized.insert(serialized.end(), message_body->begin(), message_body->end());
    }

    return serialized;
}


void Response::setContentTypeFromExtension(std::string_view extension) {
    fields.erase("Content-Type");
    fields.emplace("Content-Type", contentTypeLookup(extension));
}

std::string_view Response::contentTypeLookup(std::string_view extension) {
    if (extension.size() > 0 and extension[0] == '.') {
        extension = extension.substr(1);
    }
    // case-insensitive (e.g. "PHOTO.JPG"), the table is lower case
    std::string lower{extension};
    std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    auto it = extension_lookup_table.find(lower);
    if (it == extension_lookup_table.end()){
        return "application/octet-stream"; // unknown content must not be rendered as text
    }
    return it->second;
}

}
