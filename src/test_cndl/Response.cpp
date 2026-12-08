// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <cndl/Response.h>

#include <string>

namespace {
std::string serialize(cndl::Response const& r) {
    auto bytes = r.serialize();
    return {reinterpret_cast<char const*>(bytes.data()), bytes.size()};
}
}

TEST_CASE("Content-Type only on responses that may have a body", "[Response]") {
    for (int code : {101, 204, 304}) {
        cndl::Response r;
        r.status_code = code;
        CHECK(serialize(r).find("Content-Type") == std::string::npos);
    }
    cndl::Response ok{std::string_view{"hi"}};
    CHECK(serialize(ok).find("Content-Type: text/html; charset=utf-8\r\n") != std::string::npos);
}
