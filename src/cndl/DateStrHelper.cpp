// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "DateStrHelper.h"

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <string_view>

using namespace std::string_view_literals;

namespace cndl {

namespace {
// HTTP dates are always in GMT and use English names, independent of the locale (RFC 9110, 5.6.7, IMF-fixdate):
// "Sun, 06 Nov 1994 08:49:37 GMT"
constexpr std::array<std::string_view, 7>  day_names{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
constexpr std::array<std::string_view, 12> month_names{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
constexpr std::array<std::string_view, 7>  long_day_names{"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday",
                                                          "Friday", "Saturday"};

// rewrites the obsolete formats (RFC 9110, 5.6.7) as IMF-fixdate, which then validates the fields; nullopt if str has
// the layout of neither
std::optional<std::string> from_obsolete_date(std::string_view str) {
    // asctime: "Sun Nov  6 08:49:37 1994"
    if (str.size() == 24 and str[3] == ' ' and str[7] == ' ' and str[10] == ' ' and str[19] == ' ') {
        return std::format("{}, {}{} {} {} {} GMT", str.substr(0, 3), str[8] == ' ' ? '0' : str[8], str[9],
                           str.substr(4, 3), str.substr(20), str.substr(11, 8));
    }
    // rfc850: "Sunday, 06-Nov-94 08:49:37 GMT"
    auto const comma = str.find(", "sv);
    if (comma == std::string_view::npos or str.size() != comma + 24) {
        return std::nullopt;
    }
    auto const day  = std::find(begin(long_day_names), end(long_day_names), str.substr(0, comma));
    auto const rest = str.substr(comma + 2); // "06-Nov-94 08:49:37 GMT"
    auto is_digit = [](char c) { return c >= '0' and c <= '9'; };
    if (day == end(long_day_names) or rest[2] != '-' or rest[6] != '-' or not is_digit(rest[7]) or not is_digit(rest[8])) {
        return std::nullopt;
    }
    // a two digit year more than 50 years in the future is in the past century
    time_t const now = time(nullptr);
    struct tm today;
    gmtime_r(&now, &today);
    int const this_year = today.tm_year + 1900;
    int year = this_year - this_year % 100 + (rest[7] - '0') * 10 + (rest[8] - '0');
    if (year > this_year + 50) {
        year -= 100;
    }
    return std::format("{}, {} {} {:04}{}", day->substr(0, 3), rest.substr(0, 2), rest.substr(3, 3), year, rest.substr(9));
}
}

std::string mkdatestr(struct tm const& in_tm) {
    // normalize (e.g. a tm filled in by hand without tm_wday); the fields are taken as GMT
    struct tm tm = in_tm;
    time_t t = timegm(&tm);
    gmtime_r(&t, &tm);
    return std::format("{}, {:02} {} {:04} {:02}:{:02}:{:02} GMT", day_names.at(tm.tm_wday), tm.tm_mday,
                       month_names.at(tm.tm_mon), tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

std::string mkdatestr(struct timespec const& ts) {
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    return mkdatestr(tm);
}

std::optional<struct tm> parsedatestr(std::string_view str) {
    auto const converted = from_obsolete_date(str);
    if (converted) {
        str = *converted;
    }
    // fixed layout: "Www, DD Mon YYYY HH:MM:SS GMT"
    if (str.size() != 29 or str.substr(3, 2) != ", "sv or str[7] != ' ' or str[11] != ' ' or str[16] != ' '
        or str[19] != ':' or str[22] != ':' or str.substr(25) != " GMT"sv) {
        return std::nullopt;
    }
    auto number = [&](std::size_t pos, std::size_t len) {
        int value{0};
        for (auto c : str.substr(pos, len)) {
            if (c < '0' or c > '9') {
                return -1;
            }
            value = value * 10 + (c - '0');
        }
        return value;
    };
    auto index_of = [](auto const& names, std::string_view name) {
        auto it = std::find(begin(names), end(names), name);
        return it == end(names) ? -1 : static_cast<int>(it - begin(names));
    };

    struct tm tm{};
    tm.tm_wday = index_of(day_names, str.substr(0, 3));
    tm.tm_mday = number(5, 2);
    tm.tm_mon  = index_of(month_names, str.substr(8, 3));
    int year   = number(12, 4);
    tm.tm_hour = number(17, 2);
    tm.tm_min  = number(20, 2);
    tm.tm_sec  = number(23, 2);
    if (tm.tm_wday < 0 or tm.tm_mday < 1 or tm.tm_mday > 31 or tm.tm_mon < 0 or year < 0 or tm.tm_hour < 0
        or tm.tm_hour > 23 or tm.tm_min < 0 or tm.tm_min > 59 or tm.tm_sec < 0 or tm.tm_sec > 60) {
        return std::nullopt;
    }
    tm.tm_year = year - 1900;
    return tm;
}

}
