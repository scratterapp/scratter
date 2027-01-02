// SongWorker (daemon/native_player/song_worker.hpp) with a local server in Apple's place,
// tests/fake_cdm.cpp in Widevine's and made-up tones for songs.

#include "daemon/native_player/song_worker.hpp"

#include "http_test_server.hpp"
#include "song_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using am::daemon::PageError;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::SongWorker;
using am::test::Answer;
using am::test::Bytes;
using namespace std::chrono_literals;

constexpr int kSongRate = 44100;
constexpr double kLow = 440.0;
constexpr double kHigh = 2000.0;

// A song as Apple has it: its playlist, and the one file the playlist's ranges are in. The fake
// CDM unlocks by XOR, so the samples are locked that way instead.
struct Song {
    std::string playlist;
    std::string file;
    int millis = 0;
};

// `seconds` of a low tone, and with `end` a high one for the last 200 ms.
Song make(double seconds, double hz, bool end = false) {
    const auto samples = static_cast<std::size_t>(seconds * kSongRate);
    std::vector<float> sound = am::test::tone(samples, kSongRate, hz);
    if (end) {
        const auto tail = am::test::tone(kSongRate / 5, kSongRate, kHigh);
        std::ranges::copy(tail, sound.end() - static_cast<std::ptrdiff_t>(tail.size()));
    }
    const Bytes made =
        am::test::make_song({.rate = kSongRate, .locked = true, .in_parts = true}, sound, sound);
    am::test::SplitSong split = am::test::split(made);
    for (Bytes& part : split.parts) {
        const auto read = am::daemon::read_part(split.head, part);
        REQUIRE(read.has_value());
        for (const am::daemon::SongPacket& packet : read->packets) {
            Bytes clear(packet.data.size());
            REQUIRE(am::test::unlock(packet, clear));
            const auto at = std::ranges::search(part, packet.data).begin();
            REQUIRE(at != part.end());
            std::ranges::transform(clear, at, [](std::byte b) { return b ^ std::byte{0x5a}; });
        }
    }

    Song song;
    song.millis = static_cast<int>(seconds * 1000);
    const auto add = [&song](const Bytes& bytes) {
        song.file.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    add(split.head);
    song.playlist = "#EXTM3U\n"
                    "#EXT-X-KEY:METHOD=SAMPLE-AES-CTR,URI=\"data:;base64,"
                    "EBESExQVFhcYGRobHB0eHw==\"\n"
                    "#EXT-X-MAP:URI=\"song.mp4\",BYTERANGE=\"" +
                    std::to_string(split.head.size()) + "@0\"\n";
    for (const Bytes& part : split.parts) {
        song.playlist += "#EXTINF:1.0,\n#EXT-X-BYTERANGE:" + std::to_string(part.size()) + "@" +
                         std::to_string(song.file.size()) + "\nsong.mp4\n";
        add(part);
    }
    return song;
}

// The number that follows `before` in `text`, or 0.
std::uint64_t number_after(std::string_view text, std::string_view before) {
    std::uint64_t value = 0;
    if (const auto at = text.find(before); at != std::string_view::npos) {
        const auto rest = text.substr(at + before.size());
        std::from_chars(rest.data(), rest.data() + rest.size(), value);
    }
    return value;
}

class FakeApple {
  public:
    FakeApple() {
        REQUIRE(server_.ok());
        server_.answer_with([this](const std::string& request) { return answer(request); });
    }

    void add(std::uint64_t id, Song song) {
        const std::lock_guard lock(mutex_);
        songs_[id] = std::move(song);
    }

    // Every request whose path holds `path` gets `how` instead.
    void fail(std::string path, Answer how) {
        const std::lock_guard lock(mutex_);
        broken_ = std::move(path);
        broken_answer_ = std::move(how);
    }

    // "https://play.itunes.apple.com/x" is "/x" on our own server.
    std::function<void(std::string&)> route() {
        return [this](std::string& url) { url = server_.url(url.substr(url.find('/', 8))); };
    }

    std::vector<std::string> requests() {
        const std::lock_guard lock(mutex_);
        return requests_;
    }

  private:
    std::optional<Answer> answer(const std::string& request) {
        const std::lock_guard lock(mutex_);
        requests_.push_back(request);
        const auto start = request.find(' ') + 1;
        const std::string path = request.substr(start, request.find(' ', start) - start);
        if (!broken_.empty() && path.contains(broken_)) {
            return broken_answer_;
        }
        const auto json = [](std::string body) { return Answer{.body = std::move(body)}; };
        if (path == "/v1/me/storefront") {
            return json(R"({"data":[{"id":"ca","type":"storefronts"}]})");
        }
        if (path.starts_with("/v1/catalog/ca/songs?ids=")) {
            const std::uint64_t id = number_after(path, "ids=");
            const std::string number = std::to_string(id);
            return json(R"({"data":[{"id":")" + number +
                        R"(","type":"songs","attributes":{"name":"Song )" + number +
                        R"(","artistName":"The Testers","albumName":"Tones","durationInMillis":)" +
                        std::to_string(songs_[id].millis) +
                        R"(,"artwork":{"width":3000,"height":3000,)"
                        R"("url":"https://is1-ssl.mzstatic.com/image/{w}x{h}bb.jpg"}}}]})");
        }
        if (path.ends_with("/webPlayback")) {
            const std::string id = std::to_string(number_after(request, R"("salableAdamId":")"));
            return json(R"({"songList":[{"widevine-cert-url":"https://play.itunes.apple.com/cert",)"
                        R"("hls-key-server-url":"https://play.itunes.apple.com/licence",)"
                        R"("assets":[{"flavor":"28:ctrp256",)"
                        R"("URL":"https://aod.itunes.apple.com/)" +
                        id + R"(/list.m3u8"}]}]})");
        }
        if (path == "/cert") {
            return json("a certificate");
        }
        if (path == "/licence") {
            return json(R"({"status":0,"license":"a2V5"})"); // "key", which the fake takes
        }
        const Song& song = songs_[number_after(path, "/")];
        if (path.ends_with("/list.m3u8")) {
            return json(song.playlist);
        }
        const auto range = request.find("\r\nRange: bytes=");
        if (path.ends_with("/song.mp4") && range != std::string::npos) {
            const auto from = number_after(request, "bytes=");
            const auto to = number_after(std::string_view(request).substr(range + 2), "-");
            return Answer{.status = 206, .body = song.file.substr(from, to - from + 1)};
        }
        return std::nullopt;
    }

    std::mutex mutex_;
    std::map<std::uint64_t, Song> songs_;
    std::vector<std::string> requests_;
    std::string broken_;
    Answer broken_answer_;
    am::test::TestServer server_; // Last, so its threads stop before the rest goes.
};

// The daemon's side: it starts the worker and takes its events.
struct Player {
    explicit Player(FakeApple& apple, bool signed_in = true) {
        auto cdm = am::pal::CdmHost::load(AM_FAKE_CDM);
        REQUIRE(cdm.has_value());
        auto started = SongWorker::start(std::move(*cdm), {.route = apple.route()});
        REQUIRE(started.has_value());
        worker.emplace(std::move(*started));
        worker->set_developer_token("made.up.developer-token");
        worker->set_user_token(signed_in ? "made-up-user-token" : "");
    }

    // Takes events until `done` or `timeout`.
    bool run(std::chrono::milliseconds timeout, const std::function<bool()>& done = {}) {
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < timeout) {
            std::this_thread::sleep_for(2ms);
            for (PageEvent& event : worker->take_events()) {
                events.push_back(std::move(event));
            }
            if (done && done()) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] int count(PageEventKind kind) const {
        return static_cast<int>(std::ranges::count(events, kind, &PageEvent::kind));
    }

    [[nodiscard]] const PageEvent* first(PageEventKind kind) const {
        const auto found = std::ranges::find(events, kind, &PageEvent::kind);
        return found == events.end() ? nullptr : &*found;
    }

    bool run_to(PageEventKind kind, std::chrono::milliseconds timeout = 10s) {
        return run(timeout, [&] { return count(kind) > 0; });
    }

    std::optional<SongWorker> worker;
    std::vector<PageEvent> events;
};

PageError error_of(FakeApple& apple, bool signed_in = true) {
    Player player(apple, signed_in);
    player.worker->load(1, 5);
    REQUIRE(player.run_to(PageEventKind::Error));
    CHECK(player.first(PageEventKind::Error)->load == 5);
    return player.first(PageEventKind::Error)->error;
}

} // namespace

TEST_CASE("the tokens go to Apple's services and never with the song itself", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(0.3, kLow));
    Player player(apple);
    player.worker->load(1, 1);
    REQUIRE(player.run_to(PageEventKind::Error));
    CHECK(apple.requests().size() == 7);

    for (const std::string& request : apple.requests()) {
        const bool service = request.contains(" /v1/") || request.contains("/webPlayback") ||
                             request.contains(" /licence");
        CHECK(request.contains("made.up.developer-token") == service);
        // The catalog is the same for everyone.
        CHECK(request.contains("made-up-user-token") ==
              (service && !request.contains(" /v1/catalog/")));
    }
}

TEST_CASE("a song that can't be had says why", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(0.3, kLow));

    SECTION("too many requests") {
        apple.fail("/webPlayback", {.status = 429});
        CHECK(error_of(apple) == PageError::TooManyRequests);
    }
    SECTION("a refused developer token") {
        apple.fail("/v1/me/storefront", {.status = 401});
        CHECK(error_of(apple) == PageError::Token);
    }
    SECTION("a refused sign-in") {
        apple.fail("/licence", {.status = 403});
        CHECK(error_of(apple) == PageError::SignIn);
    }
    SECTION("not in this country") {
        apple.fail("/v1/catalog/", {.status = 404});
        CHECK(error_of(apple) == PageError::NotFound);
    }
    SECTION("the connection drops on the song's file") {
        apple.fail("/song.mp4", {.hang_up = true});
        CHECK(error_of(apple) == PageError::Network);
    }
    SECTION("signed out, as there are no previews yet") {
        CHECK(error_of(apple, false) == PageError::Other);
    }
}

TEST_CASE("the worker quits at once while it waits for an answer", "[song_worker]") {
    FakeApple apple;
    apple.fail("/v1/me/storefront", {.delay = 20s});
    const auto start = std::chrono::steady_clock::now();
    {
        Player player(apple);
        player.worker->load(1, 1);
        player.run(200ms);
    }
    CHECK(std::chrono::steady_clock::now() - start < 5s);
}
