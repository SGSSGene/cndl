// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "StaticFileHandler.h"
#include "DateStrHelper.h"

#include <simplyfile/FileDescriptor.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <cerrno>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sys/stat.h>

#include <format>

namespace cndl {

namespace {

// the normalized resource, relative to the base dir; nullopt if it would escape it lexically (symlinks are handled by
// open_regular_file)
auto safe_join(std::string const& resource) -> std::optional<std::filesystem::path> {
    if (resource.find('\0') != std::string::npos) {
        return std::nullopt; // would truncate the path at the C api
    }
    auto rel = std::filesystem::path{resource}.lexically_normal();
    if (rel.has_root_path() or (not rel.empty() and *rel.begin() == "..")) {
        return std::nullopt;
    }
    return rel;
}

// whether a component of the path is hidden: starts with '.'
bool is_hidden(std::filesystem::path const& rel) {
    return std::ranges::any_of(rel, [](auto const& part) { return part.native().starts_with('.'); });
}

// the fallback without openat2: one component at a time, none of which may be a symlink (also not one that stays inside
// of the base dir). Returns -1 on failure
int open_without_symlinks(int base_fd, std::filesystem::path const& rel) {
    int current = ::dup(base_fd);
    if (current < 0) {
        return -1;
    }
    auto it = rel.begin();
    for (auto const end = rel.end(); it != end; ) {
        auto const& name = it->native();
        ++it;
        bool const last = it == end;
        if (name.empty() or name == "." or name == "..") {
            ::close(current);
            return -1;
        }
        int const next = last ? ::openat(current, name.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW)
                              : ::openat(current, name.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        ::close(current);
        if (next < 0) {
            return -1;
        }
        current = next;
    }
    if (rel.empty()) {
        ::close(current);
        return -1;
    }
    return current;
}

// opens base_dir/rel if it is a regular file. Symlinks may not lead out of base_dir (RESOLVE_BENEATH; without openat2
// none is followed at all)
auto open_regular_file(std::filesystem::path const& base_dir, std::filesystem::path const& rel, struct stat& statbuf)
    -> std::optional<simplyfile::FileDescriptor> {
    simplyfile::FileDescriptor dir{::open(base_dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)};
    if (not dir) {
        return std::nullopt;
    }
    // O_NONBLOCK: opening e.g. a FIFO must not block until a writer appears (it is refused below, only regular files
    // are served, which ignore O_NONBLOCK)
    open_how how{};
    how.flags   = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH;
    long fd = ::syscall(SYS_openat2, static_cast<int>(dir), rel.c_str(), &how, sizeof(how));
    if (fd < 0 and (errno == ENOSYS or errno == EPERM)) {
        // no openat2: a kernel before 5.6, or a sandbox (seccomp) that refuses it
        fd = open_without_symlinks(dir, rel);
    }
    simplyfile::FileDescriptor f{static_cast<int>(fd)};
    if (not f or fstat(f, &statbuf) != 0 or not S_ISREG(statbuf.st_mode)) {
        return std::nullopt; // e.g. not found, or a directory
    }
    return f;
}

// splits "bytes=<digits>-<digits>" (either number may be empty) into the two numbers; nullopt for anything else.
// Not with std::regex: it (libstdc++ up to GCC 15) overflows the stack for long values
auto split_range(std::string_view value) -> std::optional<std::pair<std::string_view, std::string_view>> {
    constexpr std::string_view unit{"bytes="};
    if (not value.starts_with(unit)) {
        return std::nullopt;
    }
    value.remove_prefix(unit.size());
    auto const dash = value.find('-');
    if (dash == std::string_view::npos) {
        return std::nullopt;
    }
    auto const first = value.substr(0, dash);
    auto const last  = value.substr(dash + 1);
    constexpr std::string_view digits{"0123456789"};
    if (first.find_first_not_of(digits) != std::string_view::npos
        or last.find_first_not_of(digits) != std::string_view::npos) {
        return std::nullopt;
    }
    return std::pair{first, last};
}

}

StaticFileHandler::StaticFileHandler(std::filesystem::path bd, bool i_serve_hidden, std::size_t i_max_response_size)
    : base_dir{std::move(bd)}
    , serve_hidden{i_serve_hidden}
    , max_response_size{std::min<std::size_t>(i_max_response_size, 0x7ffff000)} // more is not read by one pread
{}

OptResponse StaticFileHandler::operator()(Request const& request, std::string const& resource) const {
    auto path = safe_join(resource);
    if (not path or (not serve_hidden and is_hidden(*path))) {
        throw cndl::Error(404);
    }
    struct stat statbuf;
    auto f = open_regular_file(base_dir, *path, statbuf);
    if (not f) {
        throw cndl::Error(404);
    }

    cndl::Response response;
    response.fields.emplace("cache-control", "no-cache");
    auto const last_modified = mkdatestr(statbuf.st_mtim);
    response.fields.emplace("last-modified", last_modified);
    response.fields.emplace("Accept-Ranges", "bytes");
    response.setContentTypeFromExtension(std::filesystem::path{resource}.extension().native());

    // conditions and ranges are not applied to other methods (RFC 9110, 13.1.3 and 14.2)
    bool const get_or_head = request.header.method == "GET" or request.header.method == "HEAD";
    if (auto it = request.header.fields.find("if-modified-since");
        get_or_head and it != request.header.fields.end()) {
        // an invalid date is ignored (RFC 9110, 13.1.3)
        auto req_tm = parsedatestr(it->second);
        if (req_tm and timegm(&*req_tm) >= statbuf.st_mtim.tv_sec) { // the parsed date is in GMT, not local time
            response.status_code = 304;
            return response;
        }
    }

    std::size_t start_offset = 0;
    std::size_t end_offset   = statbuf.st_size;
    auto [it, end] = request.header.fields.equal_range("range");
    // If-Range (RFC 9110, 13.1.5): a part is only sent if the file is still the one the client has the rest of, else
    // the whole file. It must repeat Last-Modified exactly; entity tags never match, none are sent
    if (auto if_range = request.header.fields.find("if-range");
        not get_or_head or (if_range != request.header.fields.end() and if_range->second != last_modified)) {
        it = end;
    }
    for (; it != end; ++it) {
        if (auto const range = split_range(it->second)) {
            auto const [first_str, last_str] = *range;
            std::size_t const file_size = statbuf.st_size;
            // numbers too large for size_t are clamped, they are beyond the end of any file anyway
            auto to_number = [](std::string_view str) {
                std::size_t value{};
                if (std::from_chars(str.data(), str.data() + str.size(), value).ec != std::errc{}) {
                    value = std::numeric_limits<std::size_t>::max();
                }
                return value;
            };
            std::size_t first{};
            std::size_t end_excl{file_size};
            if (not first_str.empty()) { // bytes=first-[last], last is inclusive
                first = to_number(first_str);
                if (not last_str.empty()) {
                    auto last = to_number(last_str);
                    if (last < first) {
                        break; // invalid range: ignore the header and serve the whole file
                    }
                    end_excl = std::min(file_size, last == std::numeric_limits<std::size_t>::max() ? last : last + 1);
                }
            } else if (not last_str.empty()) { // bytes=-suffix_length
                auto suffix_length = to_number(last_str);
                first = suffix_length == 0 ? file_size // an empty suffix is not satisfiable
                                           : file_size - std::min(file_size, suffix_length);
            } else {
                break; // "bytes=-" is invalid: ignore the header
            }
            if (first >= file_size) {
                response.status_code = 416;
                response.fields.emplace("Content-Range", std::format("bytes */{}", file_size));
                return response;
            }
            start_offset = first;
            end_offset   = end_excl;
            if (start_offset != 0 or end_offset != file_size) {
                response.status_code = 206;
                response.fields.emplace("Content-Range", std::format("bytes {}-{}/{}", start_offset, end_offset - 1, statbuf.st_size));
            }
            break;
        }
    }

    if (end_offset - start_offset > max_response_size) {
        throw cndl::Error(413, "file too large, request a smaller range");
    }

    if (request.header.method == "HEAD") {
        // the header fields of the GET response (incl. a range), without reading the file
        response.fields.emplace("Content-Length", std::to_string(end_offset - start_offset));
        return response;
    }

    response.message_body.emplace();
    response.message_body->resize(end_offset - start_offset);
    auto bytes_read = ::pread(*f, response.message_body->data(), response.message_body->size(), start_offset);
    if (bytes_read != static_cast<std::int64_t>(response.message_body->size())) {
        throw cndl::Error(500);
    }
    return response;
}

bool StaticFileHandler::can_serve_resource(std::string const& resource) const {
    auto path = safe_join(resource);
    if (not path or (not serve_hidden and is_hidden(*path))) {
        return false;
    }
    struct stat statbuf;
    return open_regular_file(base_dir, *path, statbuf).has_value();
}

}
