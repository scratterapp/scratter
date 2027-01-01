#include "net/http_client.hpp"
#include "net/curl_features.hpp"
#include "net/music_api.hpp"
#include "net/spare_buffers.hpp"
#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::net::HttpClient;
using am::net::HttpError;
using am::net::HttpResponse;
using am::net::kBodyPadding;
using am::net::RequestId;
using am::test::Answer;
using am::test::TestServer;

struct Seen {
    RequestId id = 0;
    HttpError error = HttpError::None;
    long status = 0;
    int http_version = 0;
    std::string body;
    bool padded = false; // kBodyPadding zero bytes after the body
    bool maybe_sent = false;
    std::vector<am::net::HttpHeader> headers;
    std::string detail;
};

class Recorder {
  public:
    HttpClient::Callback callback() {
        return [this](const HttpResponse& r) {
            Seen seen{.id = r.id,
                      .error = r.error,
                      .status = r.status,
                      .http_version = r.http_version,
                      .body =
                          std::string(reinterpret_cast<const char*>(r.body.data()), r.body.size()),
                      .padded = true,
                      .maybe_sent = r.maybe_sent,
                      .headers = r.headers,
                      .detail = r.detail};
            if (r.body.data() != nullptr) {
                const std::byte* after = r.body.data() + r.body.size();
                seen.padded = std::all_of(after, after + kBodyPadding,
                                          [](std::byte b) { return b == std::byte{0}; });
            }
            {
                const std::lock_guard lock(mutex_);
                seen_.push_back(std::move(seen));
            }
            changed_.notify_all();
        };
    }

    std::optional<std::vector<Seen>> wait_for(std::size_t count,
                                              std::chrono::milliseconds timeout = 10s) {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, timeout, [&] { return seen_.size() >= count; })) {
            return std::nullopt;
        }
        return seen_;
    }

    [[nodiscard]] std::size_t count() {
        const std::lock_guard lock(mutex_);
        return seen_.size();
    }

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<Seen> seen_;
};

} // namespace

TEST_CASE("only https://, or plain http:// to this machine", "[http]") {
    CHECK(HttpClient::allowed_url("https://api.music.apple.com/v1/catalog/us/songs/1"));
    CHECK(HttpClient::allowed_url("HTTPS://Example.com/"));
    CHECK(HttpClient::allowed_url("http://127.0.0.1:8080/x"));
    CHECK(HttpClient::allowed_url("http://localhost/"));
    CHECK(HttpClient::allowed_url("http://[::1]:80/"));

    CHECK_FALSE(HttpClient::allowed_url("http://api.music.apple.com/"));
    CHECK_FALSE(HttpClient::allowed_url("http://127.0.0.1@example.com/"));
    CHECK_FALSE(HttpClient::allowed_url("http://localhost.example.com/"));
    CHECK_FALSE(HttpClient::allowed_url("ftp://127.0.0.1/"));
    CHECK_FALSE(HttpClient::allowed_url("file:///etc/passwd"));
    CHECK_FALSE(HttpClient::allowed_url("https://"));
    CHECK_FALSE(HttpClient::allowed_url("api.music.apple.com/v1"));
    CHECK_FALSE(HttpClient::allowed_url(""));
    CHECK_FALSE(HttpClient::allowed_url(std::string_view("https://a.example\0.com/", 23)));
}

TEST_CASE("a 200 comes back with its body, padded, and the headers asked for", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/album", {.status = 200,
                             .body = R"({"data":[{"id":"1440857781"}]})",
                             .headers = {{"Content-Type", "application/json"}, {"X-Test", "yes"}}});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    const RequestId id = (*http)->get(
        {.url = server.url("/album"),
         .headers = {{"Authorization", "Bearer test-token"}, {"Music-User-Token", "user-token"}},
         .want_headers = {"content-type", "X-Missing"}});
    const auto done = seen.wait_for(1);
    REQUIRE(done.has_value());
    const Seen& r = done->front();
    CHECK(r.id == id);
    CHECK(r.error == HttpError::None);
    CHECK(r.status == 200);
    CHECK(r.http_version == 1);
    CHECK(r.body == R"({"data":[{"id":"1440857781"}]})");
    CHECK(r.padded);
    REQUIRE(r.headers.size() == 1);
    CHECK(r.headers[0].name == "content-type");
    CHECK(r.headers[0].value == "application/json");

    const std::string request = server.last_request();
    CHECK(request.starts_with("GET /album HTTP/1.1\r\n"));
    CHECK(request.find("\r\nAuthorization: Bearer test-token\r\n") != std::string::npos);
    CHECK(request.find("\r\nMusic-User-Token: user-token\r\n") != std::string::npos);
}

TEST_CASE("each request sends its own token, after the last one's were wiped", "[http]") {
    // Token-sized headers on a reused handle: wiping one request's must not touch the next one's.
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/token", {.body = "ok"});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    for (std::size_t i = 0; i < 3; ++i) {
        const std::string token(300, static_cast<char>('a' + i));
        const std::string user_token(200, static_cast<char>('x' + i));
        (void)(*http)->get(
            {.url = server.url("/token"),
             .headers = {{"Authorization", "Bearer " + token}, {"Music-User-Token", user_token}}});
        const auto done = seen.wait_for(i + 1);
        REQUIRE(done.has_value());
        CHECK(done->back().error == HttpError::None);
        CHECK(done->back().status == 200);
        const std::string request = server.last_request();
        CHECK(request.find("\r\nAuthorization: Bearer " + token + "\r\n") != std::string::npos);
        CHECK(request.find("\r\nMusic-User-Token: " + user_token + "\r\n") != std::string::npos);
    }
}

TEST_CASE("a 404 is an answer, not an error", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    (void)(*http)->get({.url = server.url("/nothing-here")});
    const auto done = seen.wait_for(1);
    REQUIRE(done.has_value());
    CHECK(done->front().error == HttpError::None);
    CHECK(done->front().status == 404);
    CHECK(done->front().body == "not found");
}

TEST_CASE("a slow server runs into the timeout", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/slow", {.body = "late", .delay = 5s});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    const auto started = std::chrono::steady_clock::now();
    (void)(*http)->get({.url = server.url("/slow"), .timeout = 200ms});
    const auto done = seen.wait_for(1);
    REQUIRE(done.has_value());
    CHECK(done->front().error == HttpError::TimedOut);
    CHECK(done->front().status == 0);
    CHECK_FALSE(done->front().detail.empty());
    CHECK(std::chrono::steady_clock::now() - started < 3s);
}

TEST_CASE("a body over the limit stops, with or without a length up front", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/big", {.body = std::string(5000, 'x')});
    server.answer("/big-unannounced", {.body = std::string(5000, 'x'), .send_length = false});
    server.answer("/fits", {.body = std::string(1000, 'y')});
    Recorder seen;
    auto http = HttpClient::create(seen.callback(), {.max_body_bytes = 1000});
    REQUIRE(http.has_value());

    const RequestId big = (*http)->get({.url = server.url("/big")});
    const RequestId unannounced = (*http)->get({.url = server.url("/big-unannounced")});
    const RequestId fits = (*http)->get({.url = server.url("/fits")});
    const auto done = seen.wait_for(3);
    REQUIRE(done.has_value());
    for (const Seen& r : *done) {
        if (r.id == big || r.id == unannounced) {
            INFO("request " << r.id);
            CHECK(r.error == HttpError::TooLarge);
            CHECK(r.body.empty());
        } else {
            CHECK(r.id == fits);
            CHECK(r.error == HttpError::None);
            CHECK(r.body.size() == 1000);
        }
    }
}

TEST_CASE("a request can be cancelled while it's in flight", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/slow", {.body = "late", .delay = 5s});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    const RequestId id = (*http)->get({.url = server.url("/slow")});
    REQUIRE(server.wait_for_requests(1, 5s));
    const auto cancelled_at = std::chrono::steady_clock::now();
    (*http)->cancel(id);
    const auto done = seen.wait_for(1);
    REQUIRE(done.has_value());
    CHECK(done->front().id == id);
    CHECK(done->front().error == HttpError::Cancelled);
    CHECK(std::chrono::steady_clock::now() - cancelled_at < 2s);

    (*http)->cancel(id);
    (*http)->cancel(id + 100);
    std::this_thread::sleep_for(100ms);
    CHECK(seen.count() == 1);
}

TEST_CASE("50 requests at once all come back, each with its own body", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    constexpr int kRequests = 50;
    for (int i = 0; i < kRequests; ++i) {
        server.answer("/track/" + std::to_string(i), {.body = "track " + std::to_string(i)});
    }
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    std::map<RequestId, std::string> expected;
    for (int i = 0; i < kRequests; ++i) {
        const RequestId id = (*http)->get({.url = server.url("/track/" + std::to_string(i))});
        expected[id] = "track " + std::to_string(i);
    }
    const auto done = seen.wait_for(kRequests, 20s);
    REQUIRE(done.has_value());
    CHECK(done->size() == kRequests);
    for (const Seen& r : *done) {
        INFO("request " << r.id);
        CHECK(r.error == HttpError::None);
        CHECK(r.status == 200);
        CHECK(r.padded);
        CHECK(r.body == expected[r.id]);
    }
}

TEST_CASE("only a few body buffers are kept, and no big ones", "[http]") {
    using am::net::SpareBuffers;
    SpareBuffers spares;
    CHECK(spares.take().capacity() == 0);

    spares.give_back(std::vector<std::byte>(SpareBuffers::kMaxCapacity + 1));
    CHECK(spares.count() == 0);

    for (std::size_t i = 0; i < SpareBuffers::kMaxCount + 3; ++i) {
        spares.give_back(std::vector<std::byte>(1000));
    }
    CHECK(spares.count() == SpareBuffers::kMaxCount);

    const std::vector<std::byte> again = spares.take();
    CHECK(again.empty());
    CHECK(again.capacity() >= 1000);
    CHECK(spares.count() == SpareBuffers::kMaxCount - 1);
}

TEST_CASE("requests from many threads at once", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/ok", {.body = "ok"});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    constexpr int kAskers = 4;
    std::vector<std::thread> askers;
    askers.reserve(kAskers);
    for (int t = 0; t < kAskers; ++t) {
        askers.emplace_back([&] {
            for (int i = 0; i < 5; ++i) {
                (void)(*http)->get({.url = server.url("/ok")});
            }
        });
    }
    for (std::thread& asker : askers) {
        asker.join();
    }
    const auto done = seen.wait_for(20, 20s);
    REQUIRE(done.has_value());
    CHECK(std::ranges::all_of(*done, [](const Seen& r) { return r.body == "ok"; }));
}

TEST_CASE("shutting down with requests in flight is quick and calls nothing back", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/slow", {.body = "late", .delay = 10s});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    for (int i = 0; i < 3; ++i) {
        (void)(*http)->get({.url = server.url("/slow")});
    }
    REQUIRE(server.wait_for_requests(3, 5s));
    const auto stopping = std::chrono::steady_clock::now();
    http->reset();
    CHECK(std::chrono::steady_clock::now() - stopping < 2s);
    CHECK(seen.count() == 0);
}

TEST_CASE("refused requests never reach the network", "[http]") {
    TestServer server;
    REQUIRE(server.ok());
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    (void)(*http)->get({.url = "http://example.com/"});
    (void)(*http)->get({.url = server.url("/x"), .headers = {{"X-Evil", "a\r\nHost: elsewhere"}}});
    (void)(*http)->get({.url = server.url("/x"), .headers = {{"Bad:Name", "v"}}});
    const auto done = seen.wait_for(3);
    REQUIRE(done.has_value());
    for (const Seen& r : *done) {
        CHECK(r.error == HttpError::BadRequest);
        CHECK(r.status == 0);
    }
    CHECK(server.requests() == 0);
}

TEST_CASE("nobody listening is a network error", "[http]") {
    std::string url;
    {
        TestServer gone;
        REQUIRE(gone.ok());
        url = gone.url("/");
    }
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    (void)(*http)->get({.url = url});
    const auto done = seen.wait_for(1, 15s);
    REQUIRE(done.has_value());
    CHECK(done->front().error == HttpError::Network);
    CHECK(done->front().http_version == 0);
    CHECK_FALSE(done->front().detail.empty());
}

// Linux's libcurl has it and the Windows build adds nghttp2 (#113); this fails if either loses it.
TEST_CASE("this libcurl speaks HTTP/2", "[http]") { CHECK(HttpClient::speaks_http2()); }

// Apple sometimes sends gzip although it wasn't asked for, such as for a new playlist with many
// songs (#909). Linux's libcurl reads it and the Windows build adds zlib; these fail if either
// loses it.
// gzip of {"data":[{"id":"p.abc"}]}
constexpr unsigned char kGzipPlaylist[] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x0a, 0xab, 0x56, 0x4a, 0x49, 0x2c,
    0x49, 0x54, 0xb2, 0x8a, 0xae, 0x56, 0xca, 0x4c, 0x51, 0xb2, 0x52, 0x2a, 0xd0, 0x4b, 0x4c,
    0x4a, 0x56, 0xaa, 0x8d, 0xad, 0x05, 0x00, 0x44, 0x31, 0x1b, 0x8b, 0x19, 0x00, 0x00, 0x00,
};
// gzip of 1000 times 'a'
constexpr unsigned char kGzipThousand[] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x0a, 0x4b, 0x4c, 0x1c, 0x05, 0xa3,
    0x60, 0x14, 0x0c, 0x77, 0x00, 0x00, 0x03, 0xda, 0x38, 0x9a, 0xe8, 0x03, 0x00, 0x00,
};

template <std::size_t N> static std::string as_body(const unsigned char (&bytes)[N]) {
    return {reinterpret_cast<const char*>(bytes), N};
}

TEST_CASE("a gzip answer is unpacked, to a GET and to a POST", "[http][post]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(
        "/gzip",
        {.status = 201, .body = as_body(kGzipPlaylist), .headers = {{"Content-Encoding", "gzip"}}});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    (void)(*http)->get({.url = server.url("/gzip")});
    (void)(*http)->post({.url = server.url("/gzip"), .body = "{}"});
    const auto done = seen.wait_for(2);
    REQUIRE(done.has_value());
    for (const Seen& r : *done) {
        INFO(r.detail);
        CHECK(r.error == HttpError::None);
        CHECK(r.status == 201);
        CHECK(r.body == R"({"data":[{"id":"p.abc"}]})");
        CHECK(r.padded);
    }
}

TEST_CASE("a gzip answer that unpacks to more than the limit stops", "[http]") {
    static_assert(sizeof(kGzipThousand) < 100);
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/big",
                  {.body = as_body(kGzipThousand), .headers = {{"Content-Encoding", "gzip"}}});
    Recorder seen;
    auto http = HttpClient::create(seen.callback(), {.max_body_bytes = 100});
    REQUIRE(http.has_value());

    (void)(*http)->get({.url = server.url("/big")});
    const auto done = seen.wait_for(1);
    REQUIRE(done.has_value());
    CHECK(done->front().error == HttpError::TooLarge);
    CHECK(done->front().body.empty());
}

static_assert(am::net::has_curl_feature(0x10000, 0x10000));
static_assert(am::net::has_curl_feature(0x10000 + 0x4, 0x10000));
static_assert(!am::net::has_curl_feature(0x4, 0x10000));
static_assert(!am::net::has_curl_feature(0, 0x10000));
static_assert(am::net::has_curl_feature(-1, 0x10000));
static_assert(!am::net::has_curl_feature(0x7FFF'FFFF - 0x10000, 0x10000));

// Needs the internet, so hidden: run with `test_http_client [network]`.
TEST_CASE("certificates are checked (needs the internet)", "[.][network]") {
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    const RequestId good = (*http)->get({.url = "https://badssl.com/"});
    const RequestId expired = (*http)->get({.url = "https://expired.badssl.com/"});
    const RequestId wrong_host = (*http)->get({.url = "https://wrong.host.badssl.com/"});
    const RequestId self_signed = (*http)->get({.url = "https://self-signed.badssl.com/"});
    const auto done = seen.wait_for(4, 30s);
    REQUIRE(done.has_value());
    for (const Seen& r : *done) {
        INFO("request " << r.id << ": " << r.detail);
        if (r.id == good) {
            CHECK(r.error == HttpError::None);
            CHECK(r.status == 200);
        } else {
            CHECK((r.id == expired || r.id == wrong_host || r.id == self_signed));
            CHECK(r.error == HttpError::Network);
        }
    }
}

TEST_CASE("an https answer comes over HTTP/2 (needs the internet)", "[.][network]") {
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    (void)(*http)->get({.url = "https://www.apple.com/"});
    const auto done = seen.wait_for(1, 30s);
    REQUIRE(done.has_value());
    const Seen& r = done->front();
    INFO(r.detail);
    CHECK(r.error == HttpError::None);
    CHECK(r.http_version == 2);
}

// ---- POST (#467): sent once, never retried ----

TEST_CASE("a POST sends its body and headers, and a 204 comes back", "[http][post]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/add", {.status = 204});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    const std::string body = R"({"data":[{"id":"1","type":"songs"}]})";
    const RequestId id = (*http)->post(
        {.url = server.url("/add"),
         .headers = {{"Content-Type", "application/json"}, {"Music-User-Token", "user-token"}},
         .body = body});
    const auto done = seen.wait_for(1);
    REQUIRE(done.has_value());
    CHECK(done->front().id == id);
    CHECK(done->front().error == HttpError::None);
    CHECK(done->front().status == 204);
    CHECK(done->front().maybe_sent);

    const std::string request = server.last_request();
    CHECK(request.starts_with("POST /add HTTP/1.1\r\n"));
    CHECK(request.find("\r\nContent-Type: application/json\r\n") != std::string::npos);
    CHECK(request.find("\r\nMusic-User-Token: user-token\r\n") != std::string::npos);
    CHECK(request.find("\r\nContent-Length: " + std::to_string(body.size()) + "\r\n") !=
          std::string::npos);
    CHECK(request.ends_with("\r\n\r\n" + body));
}

TEST_CASE("a big POST doesn't stop to ask whether to send its body", "[http][post]") {
    // "Expect: 100-continue" lets a 417 answer make curl send the POST again.
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/add", {.status = 204});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    const std::string body(std::size_t{2} * 1024 * 1024, 'x');
    (void)(*http)->post({.url = server.url("/add"), .body = body});
    const auto done = seen.wait_for(1);
    REQUIRE(done.has_value());
    CHECK(done->front().status == 204);
    const std::string request = server.last_request();
    CHECK(request.find("\r\nExpect:") == std::string::npos);
    CHECK(request.ends_with("\r\n\r\n" + body));
}

TEST_CASE("a POST that fails makes exactly one request", "[http][post]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/500", {.status = 500, .body = "boom"});
    server.answer("/moved", {.status = 307, .headers = {{"Location", "/500"}}});
    server.answer("/417", {.status = 417});
    server.answer("/hang-up", {.hang_up = true});
    server.answer("/slow", {.delay = 5s});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    int calls = 0;
    for (const char* path : {"/500", "/moved", "/417", "/hang-up", "/slow"}) {
        INFO(path);
        (void)(*http)->post({.url = server.url(path), .timeout = 500ms, .body = "{}"});
        ++calls;
        const auto done = seen.wait_for(static_cast<std::size_t>(calls));
        REQUIRE(done.has_value());
        CHECK(done->back().maybe_sent);
        CHECK(server.requests() == calls);
    }
}

TEST_CASE("a POST never reuses a connection, so curl can't send it again", "[http][post]") {
    // On a kept-alive connection that dies before answering, curl resends by itself.
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/keep", {.body = "ok", .keep_alive = true});
    server.answer("/hang-up", {.hang_up = true});
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    (void)(*http)->get({.url = server.url("/keep")});
    REQUIRE(seen.wait_for(1).has_value());
    (void)(*http)->post({.url = server.url("/hang-up"), .body = "{}"});
    const auto done = seen.wait_for(2);
    REQUIRE(done.has_value());
    CHECK(done->back().error == HttpError::Network);
    CHECK(done->back().maybe_sent);
    CHECK(server.requests() == 2);
}

TEST_CASE("a POST that never left says it wasn't sent", "[http][post]") {
    std::string url;
    {
        TestServer gone;
        REQUIRE(gone.ok());
        url = gone.url("/add");
    }
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    (void)(*http)->post({.url = url, .body = "{}"});
    (void)(*http)->post({.url = "http://example.com/add", .body = "{}"});
    const auto done = seen.wait_for(2, 15s);
    REQUIRE(done.has_value());
    for (const Seen& r : *done) {
        CHECK(r.error != HttpError::None);
        CHECK_FALSE(r.maybe_sent);
    }
}

TEST_CASE("a GET doesn't take a body", "[http][post]") {
    TestServer server;
    REQUIRE(server.ok());
    Recorder seen;
    auto http = HttpClient::create(seen.callback());
    REQUIRE(http.has_value());

    (void)(*http)->get({.url = server.url("/x"), .body = "{}"});
    const auto done = seen.wait_for(1);
    REQUIRE(done.has_value());
    CHECK(done->front().error == HttpError::BadRequest);
    CHECK(server.requests() == 0);
}

TEST_CASE("adding tracks says added, not added, or unknown", "[http][post]") {
    using am::net::AddTracksResult;
    TestServer server;
    REQUIRE(server.ok());
    const std::array<am::net::TrackRef, 1> tracks{{{.id = "1440857786"}}};
    const auto one = [&](Answer how) {
        server.answer("/v1/me/library/playlists/p.abc/tracks", std::move(how));
        auto request =
            am::net::add_playlist_tracks_request("dev", "usr", "p.abc", tracks, server.url(""));
        REQUIRE(request.has_value());
        request->timeout = 500ms;
        std::mutex mutex;
        std::condition_variable done;
        std::optional<AddTracksResult> answered;
        auto client = HttpClient::create([&](const HttpResponse& r) {
            const std::lock_guard lock(mutex);
            answered = am::net::add_tracks_result(r);
            done.notify_all();
        });
        REQUIRE(client.has_value());
        (void)(*client)->post(std::move(*request));
        std::unique_lock lock(mutex);
        REQUIRE(done.wait_for(lock, 10s, [&] { return answered.has_value(); }));
        return *answered;
    };
    CHECK(one({.status = 204}) == AddTracksResult::Added);
    CHECK(one({.status = 401}) == AddTracksResult::NotAdded);
    CHECK(one({.status = 403}) == AddTracksResult::NotAdded);
    CHECK(one({.status = 429}) == AddTracksResult::NotAdded);
    CHECK(one({.status = 500}) == AddTracksResult::Unknown);
    CHECK(one({.status = 307}) == AddTracksResult::Unknown);
    CHECK(one({.hang_up = true}) == AddTracksResult::Unknown);
    CHECK(one({.delay = 5s}) == AddTracksResult::Unknown);
    CHECK(server.requests() == 8);

    HttpResponse unsent;
    unsent.error = HttpError::Network;
    CHECK(am::net::add_tracks_result(unsent) == AddTracksResult::NotAdded);
}
