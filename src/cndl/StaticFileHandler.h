// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include "Route.h"

#include <filesystem>

namespace cndl {

// serves the regular files below base_dir. Paths that leave base_dir (e.g. with "..") are refused, as are symbolic
// links that lead out of it. Hidden files and directories (a name starting with '.', e.g. ".git" or ".env") are not
// served (404) unless serve_hidden is set, e.g. for "/.well-known/".
// Meant for small files: the requested file (or range) is read into memory as a whole and copied again to be sent, so
// each request in progress needs memory proportional to its size. A response of more than max_response_size bytes is
// refused with 413 (a client may still fetch a larger file with Range requests of that size). Serve large files by other
// means (e.g. a reverse proxy)
struct StaticFileHandler {
    StaticFileHandler(std::filesystem::path base_dir, bool serve_hidden = false,
                      std::size_t max_response_size = 16 * 1024 * 1024);

    OptResponse operator()(Request const& request, std::string const& resource) const;
    // whether operator() would find the file now (it may still be removed or changed before it is served)
    bool can_serve_resource(std::string const& resource) const;
private:
    std::filesystem::path base_dir;
    bool serve_hidden;
    std::size_t max_response_size;
};

}
