// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <time.h>

namespace cndl {

std::string mkdatestr(struct tm const& tm);
std::string mkdatestr(struct timespec const& ts);

// parses an HTTP date: IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT") or one of the obsolete formats
// ("Sunday, 06-Nov-94 08:49:37 GMT", "Sun Nov  6 08:49:37 1994"); nullopt if str is none of them
std::optional<struct tm> parsedatestr(std::string_view str);

}
