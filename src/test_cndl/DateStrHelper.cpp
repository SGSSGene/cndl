// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/DateStrHelper.h>

#include <clocale>
#include <string>

TEST_CASE("HTTP dates", "[DateStrHelper]") {
    timespec const ts{784111777, 0};
    auto const date = std::string{"Sun, 06 Nov 1994 08:49:37 GMT"};

    auto check = [&] {
        CHECK(cndl::mkdatestr(ts) == date);
        auto tm = cndl::parsedatestr(date);
        REQUIRE(tm);
        CHECK(timegm(&*tm) == ts.tv_sec);
    };
    check();

    SECTION("independent of the locale") {
        // only checked if a locale with other day/month names is installed
        for (auto locale : {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8"}) {
            if (std::setlocale(LC_TIME, locale)) {
                check();
                break;
            }
        }
        std::setlocale(LC_TIME, "C");
    }

    SECTION("a struct tm is normalized") {
        struct tm tm{};
        tm.tm_year = 94;
        tm.tm_mon  = 10;
        tm.tm_mday = 6;
        tm.tm_hour = 8;
        tm.tm_min  = 49;
        tm.tm_sec  = 37; // tm_wday is not set
        CHECK(cndl::mkdatestr(tm) == date);
    }

    SECTION("the obsolete formats are accepted") {
        for (auto old : {"Sunday, 06-Nov-94 08:49:37 GMT", "Sun Nov  6 08:49:37 1994", "Sun Nov 06 08:49:37 1994"}) {
            auto tm = cndl::parsedatestr(old);
            REQUIRE(tm);
            CHECK(timegm(&*tm) == ts.tv_sec);
        }
        // a two digit year that is not far in the future stays in this century
        auto tm = cndl::parsedatestr("Wednesday, 01-Jan-25 00:00:00 GMT");
        REQUIRE(tm);
        CHECK(tm->tm_year + 1900 == 2025);
    }

    SECTION("invalid dates") {
        for (auto bad : {"", "garbage", "Sun, 06 Nov 1994 08:49:37 UTC", "Son, 06 Nov 1994 08:49:37 GMT",
                         "Sun, 06 Nob 1994 08:49:37 GMT", "Sun, 32 Nov 1994 08:49:37 GMT", "Sun, 06 Nov 1994 24:49:37 GMT",
                         "Sun, -6 Nov 1994 08:49:37 GMT", "Sun, 06-Nov-94 08:49:37 GMT", "Sunday, 06-Nov-9x 08:49:37 GMT",
                         "Sunday, 06-Nov-94 08:49:37 UTC", "Sun Nov  x 08:49:37 1994", "Sun Nov  6 08:49:37 19x4"}) {
            CHECK_FALSE(cndl::parsedatestr(bad));
        }
    }
}
