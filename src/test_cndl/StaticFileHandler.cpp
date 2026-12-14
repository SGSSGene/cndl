// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0
#include <catch2/catch_all.hpp>
#include <cndl/Error.h>
#include <cndl/StaticFileHandler.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        auto tmpl = (std::filesystem::temp_directory_path() / "cndl_test_XXXXXX").string();
        REQUIRE(::mkdtemp(tmpl.data()) != nullptr);
        path = tmpl;
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

int status_of(cndl::StaticFileHandler const& handler, std::string const& resource) {
    cndl::Request request;
    request.header.method = "GET";
    try {
        auto response = handler(request, resource);
        return response ? response->status_code : 0;
    } catch (cndl::Error const& e) {
        return e.code();
    }
}

}

TEST_CASE("StaticFileHandler", "[StaticFileHandler]") {
    TempDir dir;
    std::ofstream{dir.path / "a.txt"} << "hello";
    cndl::StaticFileHandler handler{dir.path};

    SECTION("a regular file is served") {
        cndl::Request request;
        request.header.method = "GET";
        auto response = handler(request, "a.txt");
        REQUIRE(response);
        CHECK(response->status_code == 200);
        REQUIRE(response->message_body);
        CHECK(response->message_body->size() == 5);
        CHECK(handler.can_serve_resource("a.txt"));
    }
    SECTION("HEAD has the header fields of GET, also for a range") {
        for (std::string method : {"GET", "HEAD"}) {
            CAPTURE(method);
            cndl::Request request;
            request.header.method = method;
            request.header.fields.emplace("range", "bytes=1-2");
            auto response = handler(request, "a.txt");
            REQUIRE(response);
            CHECK(response->status_code == 206);
            auto range = response->fields.find("Content-Range");
            REQUIRE(range != response->fields.end());
            CHECK(range->second == "bytes 1-2/5");
            auto serialized = response->serialize(false);
            CHECK(std::string{reinterpret_cast<char const*>(serialized.data()), serialized.size()}.contains("Content-Length: 2\r\n"));
        }
    }
    SECTION("conditions and ranges only apply to GET and HEAD") {
        cndl::Request request;
        request.header.method = "POST";
        request.header.fields.emplace("range", "bytes=1-2");
        request.header.fields.emplace("if-modified-since", "Fri, 01 Jan 2100 00:00:00 GMT");
        auto response = handler(request, "a.txt");
        REQUIRE(response);
        CHECK(response->status_code == 200);
        REQUIRE(response->message_body);
        CHECK(response->message_body->size() == 5);
    }
    SECTION("range forms") {
        auto get = [&](std::string const& range) {
            cndl::Request request;
            request.header.method = "GET";
            request.header.fields.emplace("range", range);
            auto response = handler(request, "a.txt");
            REQUIRE(response);
            return std::pair{response->status_code, response->message_body ? response->message_body->size() : 0};
        };
        CHECK(get("bytes=1-") == std::pair{206, std::size_t{4}});
        CHECK(get("bytes=-2") == std::pair{206, std::size_t{2}});
        CHECK(get("bytes=0-99999999999999999999999") == std::pair{200, std::size_t{5}});
        CHECK(get("bytes=5-") == std::pair{416, std::size_t{0}});
        // invalid or unsupported ranges are ignored
        for (std::string bad : {"bytes=-", "bytes=2-1", "bytes=1", "bytes=a-2", "bytes=1-2,3-4", "bytes=1--2", "items=1-2"}) {
            CAPTURE(bad);
            CHECK(get(bad) == std::pair{200, std::size_t{5}});
        }
    }
    SECTION("If-Range: a part of the same file only") {
        auto get = [&](std::string const& range, std::string const& if_range) {
            cndl::Request request;
            request.header.method = "GET";
            request.header.fields.emplace("range", range);
            request.header.fields.emplace("if-range", if_range);
            auto response = handler(request, "a.txt");
            REQUIRE(response);
            return std::pair{response->status_code, response->message_body ? response->message_body->size() : 0};
        };
        cndl::Request request;
        request.header.method = "GET";
        auto const last_modified = handler(request, "a.txt")->fields.find("last-modified")->second;

        CHECK(get("bytes=1-2", last_modified) == std::pair{206, std::size_t{2}});
        // changed since (also an older date is no match), an entity tag or garbage: the whole file
        for (std::string other : {"Sun, 06 Nov 1994 08:49:37 GMT", "\"some-etag\"", ""}) {
            CAPTURE(other);
            CHECK(get("bytes=1-2", other) == std::pair{200, std::size_t{5}});
            CHECK(get("bytes=9-", other) == std::pair{200, std::size_t{5}}); // not 416
        }
    }
    SECTION("a very long range does not overflow the stack") {
        cndl::Request request;
        request.header.method = "GET";
        request.header.fields.emplace("range", "bytes=" + std::string(60 * 1024, '1') + "-");
        // on its own thread, like the IO threads that handle requests
        auto status = std::async(std::launch::async, [&] { return handler(request, "a.txt")->status_code; });
        CHECK(status.get() == 416);
    }
    SECTION("only regular files are served") {
        std::filesystem::create_directory(dir.path / "sub");
        CHECK(status_of(handler, "sub") == 404);
        CHECK_FALSE(handler.can_serve_resource("sub"));
        CHECK_FALSE(handler.can_serve_resource("missing.txt"));
    }
    SECTION("paths with a NUL are refused") {
        CHECK(status_of(handler, std::string{"a.txt\0.png", 10}) == 404);
        CHECK_FALSE(handler.can_serve_resource(std::string{"a.txt\0.png", 10}));
    }
    SECTION("a FIFO is refused without blocking") {
        auto fifo = dir.path / "fifo";
        REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
        auto result = std::async(std::launch::async, [&] { return status_of(handler, "fifo"); });
        bool done = result.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
        if (not done) {
            // unblock the handler: a writer appears
            int w = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK);
            ::close(w);
        }
        CHECK(done);
        CHECK(result.get() == 404);
        CHECK_FALSE(handler.can_serve_resource("fifo"));
    }
}

TEST_CASE("StaticFileHandler does not follow symlinks out of the base dir", "[StaticFileHandler]") {
    TempDir outside;
    TempDir root;
    std::ofstream{outside.path / "secret.txt"} << "secret";
    std::ofstream{root.path / "inside.txt"} << "inside";
    std::filesystem::create_directory(root.path / "sub");
    std::filesystem::create_symlink(outside.path / "secret.txt", root.path / "file_link");
    std::filesystem::create_directory_symlink(outside.path, root.path / "dir_link");
    std::filesystem::create_symlink("../inside.txt", root.path / "sub" / "inner_link");

    cndl::StaticFileHandler handler{root.path};
    CHECK(status_of(handler, "inside.txt") == 200);
    CHECK(status_of(handler, "file_link") == 404);
    CHECK(status_of(handler, "dir_link/secret.txt") == 404);
    CHECK_FALSE(handler.can_serve_resource("file_link"));
    CHECK(status_of(handler, "sub/inner_link") == 200); // stays inside
}

TEST_CASE("StaticFileHandler hides dotfiles unless asked to serve them", "[StaticFileHandler]") {
    TempDir root;
    std::ofstream{root.path / ".env"} << "x";
    std::ofstream{root.path / "visible.txt"} << "x";
    std::filesystem::create_directory(root.path / ".well-known");
    std::ofstream{root.path / ".well-known" / "a.txt"} << "x";
    std::filesystem::create_directory(root.path / "dir");
    std::ofstream{root.path / "dir" / ".hidden"} << "x";

    cndl::StaticFileHandler handler{root.path};
    CHECK(status_of(handler, "visible.txt") == 200);
    CHECK(status_of(handler, ".env") == 404);
    CHECK(status_of(handler, ".well-known/a.txt") == 404);
    CHECK(status_of(handler, "dir/.hidden") == 404);
    CHECK_FALSE(handler.can_serve_resource(".env"));

    cndl::StaticFileHandler open_handler{root.path, true};
    CHECK(status_of(open_handler, ".env") == 200);
    CHECK(status_of(open_handler, ".well-known/a.txt") == 200);
}

TEST_CASE("StaticFileHandler refuses responses above max_response_size", "[StaticFileHandler]") {
    TempDir root;
    std::ofstream{root.path / "big.txt"} << std::string(100, 'x');
    cndl::StaticFileHandler handler{root.path, false, 50};
    CHECK(status_of(handler, "big.txt") == 413);

    cndl::Request request;
    request.header.method = "GET";
    request.header.fields.emplace("range", "bytes=0-49");
    auto response = handler(request, "big.txt");
    REQUIRE(response);
    CHECK(response->status_code == 206);
    CHECK(response->message_body->size() == 50);

    CHECK(status_of(cndl::StaticFileHandler{root.path, false, 100}, "big.txt") == 200);
}
