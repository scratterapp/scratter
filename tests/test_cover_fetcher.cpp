// Fetching covers for am-ui (src/client/cover_fetcher.hpp, #320), against
// the local HTTP server in http_test_server.hpp, which serves the pictures
// in tests/data/covers/.

#include "client/cover_fetcher.hpp"

#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::client::CoverFetcher;
using am::client::CoverFetcherOptions;
using am::client::CoverRefusal;
using am::client::FetchedCover;
using am::client::ImageFormat;
using am::test::Answer;
using am::test::TestServer;

std::string read_cover(std::string_view name) {
    const std::string path = std::string(AM_COVER_SAMPLES) + "/" + std::string(name);
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// The test server's addresses, as well as Apple's, may be fetched.
bool local_or_apple(std::string_view url) {
    return url.starts_with("http://127.0.0.1:") || am::common::is_cover_art_url(url);
}

CoverFetcherOptions local_options(std::size_t in_flight = 4) {
    return {.max_in_flight = in_flight, .allowed = &local_or_apple};
}

// Waits for `count` fetches to finish, or 10 s.
std::vector<FetchedCover> wait_for(CoverFetcher& fetcher, std::size_t count) {
    std::vector<FetchedCover> done;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (done.size() < count && std::chrono::steady_clock::now() < deadline) {
        for (FetchedCover& cover : fetcher.take_finished()) {
            done.push_back(std::move(cover));
        }
        std::this_thread::sleep_for(5ms);
    }
    return done;
}

} // namespace

TEST_CASE("a cover is fetched without any of our tokens, checked and handed over",
          "[cover][fetch]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/a/96x96bb.jpg", Answer{.body = read_cover("baseline_4x3.jpg")});
    std::atomic<int> wakes{0};
    CoverFetcher fetcher{local_options(), [&] { ++wakes; }};
    REQUIRE(fetcher.fetch(server.url("/a/96x96bb.jpg")));

    const auto done = wait_for(fetcher, 1);
    REQUIRE(done.size() == 1);
    CHECK(done[0].url == server.url("/a/96x96bb.jpg"));
    REQUIRE(done[0].cover.has_value());
    CHECK(done[0].cover->info.format == ImageFormat::Jpeg);
    CHECK(done[0].cover->info.width == 4);
    CHECK(done[0].cover->info.height == 3);
    CHECK(done[0].cover->bytes.size() == read_cover("baseline_4x3.jpg").size());
    CHECK(wakes == 1);

    const std::string request = server.last_request();
    INFO(request);
    for (const char* header : {"authorization:", "music-user-token:", "cookie:"}) {
        std::string lower = request;
        for (char& c : lower) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        CHECK(lower.find(header) == std::string::npos);
    }
}

TEST_CASE("only allowed addresses are fetched", "[cover][fetch]") {
    std::atomic<int> wakes{0};
    CoverFetcher fetcher{{}, [&] { ++wakes; }}; // Apple's covers only
    CHECK_FALSE(fetcher.fetch("http://127.0.0.1:1/x.jpg"));
    CHECK_FALSE(fetcher.fetch("https://example.invalid/x.jpg"));
    CHECK_FALSE(fetcher.fetch("https://a.mzstatic.com@evil.example/x.jpg"));
    CHECK(fetcher.has_room());
    CHECK(fetcher.take_finished().empty());
    CHECK(wakes == 0);
}

TEST_CASE("what isn't a small JPEG or PNG is refused before the window sees it", "[cover][fetch]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/gif", Answer{.body = std::string("GIF89a\x01\x00\x01\x00", 10)});
    server.answer("/wide", Answer{.body = read_cover("too_wide_1201x2.png")});
    server.answer("/huge", Answer{.body = std::string(am::client::kMaxCoverBytes + 1, 'x')});
    server.answer("/gone", Answer{.status = 404, .body = read_cover("rgb_3x4.png")});
    CoverFetcher fetcher{local_options(), {}};
    for (const char* path : {"/gif", "/wide", "/huge", "/gone"}) {
        REQUIRE(fetcher.fetch(server.url(path)));
    }
    const auto done = wait_for(fetcher, 4);
    REQUIRE(done.size() == 4);
    for (const FetchedCover& cover : done) {
        INFO(cover.url);
        REQUIRE_FALSE(cover.cover.has_value());
        const CoverRefusal expected = cover.url.ends_with("/gif")    ? CoverRefusal::NotAnImage
                                      : cover.url.ends_with("/wide") ? CoverRefusal::BadSize
                                      : cover.url.ends_with("/huge") ? CoverRefusal::TooManyBytes
                                                                     : CoverRefusal::NotFetched;
        CHECK(cover.cover.error() == expected);
    }
}

TEST_CASE("no more than max_in_flight fetches are out at once", "[cover][fetch]") {
    TestServer server;
    REQUIRE(server.ok());
    for (const char* path : {"/1", "/2", "/3"}) {
        server.answer(path, Answer{.body = read_cover("rgb_3x4.png"), .delay = 200ms});
    }
    CoverFetcher fetcher{local_options(2), {}};
    CHECK(fetcher.fetch(server.url("/1")));
    CHECK(fetcher.fetch(server.url("/2")));
    CHECK_FALSE(fetcher.has_room());
    CHECK_FALSE(fetcher.fetch(server.url("/3")));
    CHECK(wait_for(fetcher, 2).size() == 2);
    CHECK(fetcher.has_room());
    CHECK(fetcher.fetch(server.url("/3")));
    CHECK(wait_for(fetcher, 1).size() == 1);
}

TEST_CASE("a fetcher closed with fetches out stops without calling back", "[cover][fetch]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/slow", Answer{.body = read_cover("rgb_3x4.png"), .delay = 2s});
    std::atomic<int> wakes{0};
    {
        CoverFetcher fetcher{local_options(), [&] { ++wakes; }};
        REQUIRE(fetcher.fetch(server.url("/slow")));
        REQUIRE(server.wait_for_requests(1, 5s));
    }
    CHECK(wakes == 0);
}
