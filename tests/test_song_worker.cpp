// SongWorker (daemon/native_player/song_worker.hpp) with a local server in Apple's place.

#include "daemon/native_player/song_worker.hpp"

#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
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
using namespace std::chrono_literals;


struct Song {
    int millis = 0;
};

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
        auto started = SongWorker::start({.route = apple.route()});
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

TEST_CASE("a song is reported with what the window shows of it", "[song_worker]") {
    FakeApple apple;
    apple.add(1, {.millis = 2500});
    Player player(apple);
    player.worker->load(1, 7);
    REQUIRE(player.run_to(PageEventKind::Error));

    const PageEvent* track = player.first(PageEventKind::Track);
    REQUIRE(track != nullptr);
    CHECK(track == &player.events.front());
    CHECK(track->load == 7);
    CHECK(track->track.catalog_id == 1);
    CHECK(track->track.title == "Song 1");
    CHECK(track->track.artist == "The Testers");
    CHECK(track->track.album == "Tones");
    CHECK(track->track.duration == 2500ms);
    CHECK(track->track.artwork_url == "https://is1-ssl.mzstatic.com/image/600x600bb.jpg");
    CHECK_FALSE(track->track.preview);
    // The catalog is the same for everyone.
    for (const std::string& request : apple.requests()) {
        CHECK(request.contains("made.up.developer-token"));
        CHECK(request.contains("made-up-user-token") != request.contains(" /v1/catalog/"));
    }
}

TEST_CASE("a song that can't be had says why", "[song_worker]") {
    FakeApple apple;
    apple.add(1, {.millis = 300});

    SECTION("too many requests") {
        apple.fail("/v1/catalog/", {.status = 429});
        CHECK(error_of(apple) == PageError::TooManyRequests);
    }
    SECTION("a refused developer token") {
        apple.fail("/v1/me/storefront", {.status = 401});
        CHECK(error_of(apple) == PageError::Token);
    }
    SECTION("not in this country") {
        apple.fail("/v1/catalog/", {.status = 404});
        CHECK(error_of(apple) == PageError::NotFound);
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
