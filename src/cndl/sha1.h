// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <string_view>

namespace cndl {

// SHA-1 (RFC 3174), for the websocket handshake (RFC 6455, 4.2.2) only: SHA-1 is not collision resistant, do not use
// it for anything that needs security
auto sha1(std::string_view data) -> std::array<std::byte, 20>;

}
