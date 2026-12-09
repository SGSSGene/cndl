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

// parses an IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT"); nullopt if str is not one
std::optional<struct tm> parsedatestr(std::string_view str);

}
