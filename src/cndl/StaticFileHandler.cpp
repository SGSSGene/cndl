// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "StaticFileHandler.h"
#include "DateStrHelper.h"

#include <simplyfile/FileDescriptor.h>

#include <charconv>
#include <limits>
#include <optional>
#include <string_view>

#include <sys/stat.h>

#include <format>

namespace cndl {

namespace {

template<typename Func>
struct Finally final {
	Finally(Func && f) : _f(f) {}
	~Finally() {_f();}
private:
	Func _f;
};

template<typename Func>
Finally(Func && f) -> Finally<Func>;

// joins base_dir and resource; returns nullopt if resource would escape base_dir
auto safe_join(std::filesystem::path const& base_dir, std::string const& resource) -> std::optional<std::filesystem::path> {
    auto rel = std::filesystem::path{resource}.lexically_normal();
    if (rel.has_root_path() or (not rel.empty() and *rel.begin() == "..")) {
        return std::nullopt;
    }
    return base_dir / rel;
}

}

StaticFileHandler::StaticFileHandler(std::filesystem::path bd)
    : base_dir{std::move(bd)}
{}

OptResponse StaticFileHandler::operator()(Request const& request, std::string const& resource) const {
    auto path = safe_join(base_dir, resource);
    if (not path) {
        throw cndl::Error(404);
    }
    auto pat = path->native();
    simplyfile::FileDescriptor f{::open(pat.c_str(), O_RDONLY)};
    if (not f) {
        throw cndl::Error(404);
    }
    struct stat statbuf;
    if (fstat(f, &statbuf) != 0) {
        throw cndl::Error(500);
    }
    if (not S_ISREG(statbuf.st_mode)) {
        throw cndl::Error(404); // only regular files are served, e.g. not directories
    }

    cndl::Response response;
    response.fields.emplace("cache-control", "max-age=3600, no-cache");
    response.fields.emplace("last-modified", mkdatestr(statbuf.st_mtim));
    response.fields.emplace("Accept-Ranges", "bytes");
    response.setContentTypeFromExtension(std::filesystem::path{resource}.extension().native());

    if (auto it = request.header.fields.find("if-modified-since"); it != request.header.fields.end()) {
        auto req_tm = parsedatestr(it->second);
        time_t req_time = timegm(&req_tm); // the parsed date is in GMT, not local time
        if (req_time >= statbuf.st_mtim.tv_sec) {
            response.status_code = 304;
            return response;
        }
    }

    if (request.header.method == "HEAD") {
        response.fields.emplace("Content-Length", std::to_string(statbuf.st_size));
        return response;
    }

    std::size_t start_offset = 0;
    std::size_t end_offset   = statbuf.st_size;
    auto [it, end] = request.header.fields.equal_range("range");
    for (; it != end; ++it) {
        auto const& val = it->second;
        const std::regex reg{R"(bytes=(\d*)-(\d*))"};
        std::smatch match;
        if (std::regex_match(val, match, reg)) {
            std::size_t const file_size = statbuf.st_size;
            // numbers too large for size_t are clamped, they are beyond the end of any file anyway
            auto to_number = [](auto const& sub_match) {
                std::size_t value{};
                auto str = sub_match.str();
                if (std::from_chars(str.data(), str.data() + str.size(), value).ec != std::errc{}) {
                    value = std::numeric_limits<std::size_t>::max();
                }
                return value;
            };
            std::size_t first{};
            std::size_t end_excl{file_size};
            if (match[1].length()) { // bytes=first-[last], last is inclusive
                first = to_number(match[1]);
                if (match[2].length()) {
                    auto last = to_number(match[2]);
                    if (last < first) {
                        break; // invalid range: ignore the header and serve the whole file
                    }
                    end_excl = std::min(file_size, last == std::numeric_limits<std::size_t>::max() ? last : last + 1);
                }
            } else if (match[2].length()) { // bytes=-suffix_length
                auto suffix_length = to_number(match[2]);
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
            if (start_offset != 0 or end_offset != statbuf.st_size) {
                response.status_code = 206;
                response.fields.emplace("Content-Range", std::format("bytes {}-{}/{}", start_offset, end_offset - 1, statbuf.st_size));
            }
            break;
        }
    }

    response.message_body.emplace();
    response.message_body->resize(end_offset - start_offset);
    auto bytes_read = ::pread(f, response.message_body->data(), response.message_body->size(), start_offset);
    if (bytes_read != static_cast<std::int64_t>(response.message_body->size())) {
        throw cndl::Error(500);
    }
    return response;
}

bool StaticFileHandler::can_serve_resource(std::string const& resource) const {
    auto path = safe_join(base_dir, resource);
    if (not path) {
        return false;
    }
    std::error_code ec;
    if (not std::filesystem::is_regular_file(*path, ec)) {
        return false; // only regular files are served, e.g. not directories
    }
    auto pat = path->native();
    std::FILE* f = std::fopen(pat.c_str(), "r");
    if (not f) {
        return false;
    }
    std::fclose(f);
    return true;
}

}
