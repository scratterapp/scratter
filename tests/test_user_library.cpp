// Tests for am-ui's user library loader (src/client/user_library.hpp, #257),
// against the local HTTP server in http_test_server.hpp. Tokens come from a
// stand-in keyring, so nothing here needs a real keyring or Apple account.

#include "client/user_library.hpp"
#include "credential_vault.hpp"
#include "net/music_api.hpp"

#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::client::FetchStatus;
using am::client::LibraryState;
using am::client::LibraryStatus;
using am::client::LibraryTokens;
using am::client::SongAddStatus;
using am::client::TracksStatus;
using am::client::UserLibrary;
using am::client::UserLibraryOptions;
using am::test::Answer;
using am::test::TestServer;

constexpr std::string_view kDevToken = "test-dev-token";
constexpr std::string_view kUserToken = "test-user-token";

std::string playlists_path(std::uint32_t limit = 100) {
    return am::net::library_playlists_request(kDevToken, kUserToken, limit, "").url;
}

std::string tracks_path(std::string_view id, std::uint32_t limit = 100) {
    return am::net::library_playlist_tracks_request(kDevToken, kUserToken, id, limit, "")->url;
}

class Keyring {
  public:
    am::client::LibraryTokenSource source() {
        return [this](const std::stop_token&) -> std::expected<LibraryTokens, std::string> {
            ++reads_;
            if (!has_tokens_) {
                return std::unexpected("Sign in with your Apple ID to view your library");
            }
            return LibraryTokens{.developer_token = std::string{kDevToken},
                                 .user_token = std::string{kUserToken}};
        };
    }
    void set_has_tokens(bool has) { has_tokens_ = has; }
    [[nodiscard]] int reads() const { return reads_; }

  private:
    std::atomic<int> reads_{0};
    std::atomic<bool> has_tokens_{true};
};

class Wakes {
  public:
    UserLibrary::WakeCallback callback() {
        return [this] {
            {
                const std::scoped_lock lock(mutex_);
                ++count_;
            }
            changed_.notify_all();
        };
    }
    [[nodiscard]] int count() const {
        const std::scoped_lock lock(mutex_);
        return count_;
    }
    [[nodiscard]] bool wait_for(const UserLibrary& lib,
                                const std::function<bool(const LibraryState&)>& done,
                                std::chrono::milliseconds timeout = 5s) {
        const auto until = std::chrono::steady_clock::now() + timeout;
        std::unique_lock lock(mutex_);
        for (;;) {
            const int seen = count_;
            lock.unlock();
            if (done(lib.state())) {
                return true;
            }
            lock.lock();
            if (!changed_.wait_until(lock, until, [&] { return count_ != seen; })) {
                lock.unlock();
                return done(lib.state());
            }
        }
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    int count_ = 0;
};

bool playlists_done(const LibraryState& s) {
    return s.status != LibraryStatus::Idle && s.status != LibraryStatus::Loading;
}

bool tracks_done(const LibraryState& s) {
    return s.tracks_status != TracksStatus::Idle && s.tracks_status != TracksStatus::Loading;
}

UserLibraryOptions options_for(const TestServer& server, std::size_t max_pages = 50) {
    return UserLibraryOptions{.page_limit = 100, .max_pages = max_pages, .origin = server.url("")};
}

constexpr std::string_view kPlaylistsPage1 =
    R"({"data":[{"id":"p.1","type":"library-playlists","attributes":{"name":"First"}}],)"
    R"("next":"/v1/me/library/playlists?offset=1"})";
constexpr std::string_view kPlaylistsPage2 =
    R"({"data":[{"id":"p.2","type":"library-playlists","attributes":{"name":"Second","curatorName":"Apple Music"}}]})";

constexpr std::string_view kTracksP1Page1 =
    R"({"data":[{"id":"i.a","type":"library-songs","attributes":{)"
    R"("name":"Track A","artistName":"Artist A","albumName":"Album A",)"
    R"("durationInMillis":180000,"playParams":{"catalogId":"1001"}}}],)"
    R"("next":"/v1/me/library/playlists/p.1/tracks?offset=1"})";
constexpr std::string_view kTracksP1Page2 =
    R"({"data":[{"id":"i.b","type":"library-songs","attributes":{)"
    R"("name":"Track B","artistName":"Artist B","albumName":"Album B",)"
    R"("durationInMillis":200000,"playParams":{"catalogId":"1002"}}}]})";
constexpr std::string_view kTracksP2 =
    R"({"data":[{"id":"i.c","type":"library-songs","attributes":{)"
    R"("name":"Track C","artistName":"Artist C","albumName":"Album C",)"
    R"("durationInMillis":120000}}]})";

TEST_CASE("UserLibrary starts lazily and paginates playlists and tracks", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(playlists_path(), Answer{.body = std::string{kPlaylistsPage1}});
    server.answer("/v1/me/library/playlists?offset=1&limit=100",
                  Answer{.body = std::string{kPlaylistsPage2}});
    server.answer(tracks_path("p.1"), Answer{.body = std::string{kTracksP1Page1}});
    server.answer("/v1/me/library/playlists/p.1/tracks?offset=1&limit=100",
                  Answer{.body = std::string{kTracksP1Page2}});
    server.answer(tracks_path("p.2"), Answer{.body = std::string{kTracksP2}});

    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    CHECK(lib.state().status == LibraryStatus::Idle);
    CHECK(keyring.reads() == 0);
    CHECK(server.requests() == 0);

    lib.load();
    lib.load(); // idempotent while Loading
    REQUIRE(wakes.wait_for(lib, playlists_done));

    const LibraryState s = lib.state();
    REQUIRE(s.status == LibraryStatus::Ready);
    REQUIRE(s.playlists);
    REQUIRE(s.playlists->playlists.size() == 2);
    CHECK(s.playlists->playlists[0].id == "p.1");
    CHECK(s.playlists->playlists[0].name == "First");
    CHECK(s.playlists->playlists[1].id == "p.2");
    CHECK(s.playlists->playlists[1].curator == "Apple Music");
    CHECK(server.last_request().find("Authorization: Bearer test-dev-token") != std::string::npos);
    CHECK(server.last_request().find("Music-User-Token: test-user-token") != std::string::npos);
    CHECK(keyring.reads() == 1);

    // Calling load() again while Ready does nothing.
    lib.load();
    CHECK(server.requests() == 2);

    // Opening p.1 fetches both pages of its tracks.
    lib.open_playlist(""); // ignored
    lib.open_playlist("p.1");
    REQUIRE(wakes.wait_for(lib, tracks_done));
    const LibraryState t1 = lib.state();
    REQUIRE(t1.tracks_status == TracksStatus::Ready);
    REQUIRE(t1.tracks);
    REQUIRE(t1.tracks->tracks.size() == 2);
    CHECK(t1.tracks->tracks[0].title == "Track A");
    CHECK(t1.tracks->tracks[0].catalog_id == 1001);
    CHECK(t1.tracks->tracks[1].title == "Track B");
    CHECK(t1.tracks->tracks[1].catalog_id == 1002);
    CHECK(server.requests() == 4);

    // Open p.2, then switch back to p.1: p.1 comes straight from cache.
    lib.open_playlist("p.2");
    REQUIRE(wakes.wait_for(
        lib, [](const LibraryState& n) { return n.open_playlist_id == "p.2" && tracks_done(n); }));
    REQUIRE(lib.state().tracks_status == TracksStatus::Ready);
    REQUIRE(lib.state().tracks->tracks.size() == 1);
    CHECK(lib.state().tracks->tracks[0].catalog_id == 0);
    CHECK(server.requests() == 5);

    lib.open_playlist("p.1");
    CHECK(lib.state().tracks_status == TracksStatus::Ready);
    REQUIRE(lib.state().tracks);
    CHECK(lib.state().tracks->playlist_id == "p.1");
    CHECK(lib.state().tracks->tracks.size() == 2);
    CHECK(server.requests() == 5); // cached

    // Refresh drops the track cache and re-fetches playlists.
    lib.refresh();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    CHECK(lib.state().status == LibraryStatus::Ready);
    CHECK(lib.state().tracks_status == TracksStatus::Idle);
    CHECK(server.requests() == 7);
}

TEST_CASE("an empty library playlist returning 404 on /tracks is Ready with zero songs",
          "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(playlists_path(),
                  Answer{.body = R"({"data":[{"id":"p.empty","type":"library-playlists",)"
                                 R"("attributes":{"name":"Empty"}}]})"});
    // /tracks is unanswered so TestServer returns 404, matching Apple Music API.
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    lib.open_playlist("p.empty");
    REQUIRE(wakes.wait_for(lib, tracks_done));
    const LibraryState s = lib.state();
    REQUIRE(s.tracks_status == TracksStatus::Ready);
    REQUIRE(s.tracks);
    CHECK(s.tracks->tracks.empty());
}

TEST_CASE("missing tokens and 401/403 wipe cached tokens and re-read next time", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    keyring.set_has_tokens(false);
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    CHECK(lib.state().status == LibraryStatus::NoToken);
    CHECK(server.requests() == 0);

    // Calling load() again after NoToken is a no-op (prevents retry storms on redraw).
    lib.load();
    CHECK(lib.state().status == LibraryStatus::NoToken);
    CHECK(keyring.reads() == 1);

    keyring.set_has_tokens(true);
    server.answer(playlists_path(), Answer{.status = 401, .body = ""});
    lib.refresh();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    CHECK(lib.state().status == LibraryStatus::NoToken);
    CHECK(lib.state().message.find("401") != std::string::npos);
    CHECK(keyring.reads() == 2);

    server.answer(playlists_path(), Answer{.status = 403, .body = ""});
    lib.refresh();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    CHECK(lib.state().status == LibraryStatus::NoToken);
    CHECK(lib.state().message.find("403") != std::string::npos);
    CHECK(keyring.reads() == 3);

    server.answer(playlists_path(), Answer{.body = R"({"data":[]})"});
    lib.refresh();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    CHECK(lib.state().status == LibraryStatus::Ready);
    REQUIRE(lib.state().playlists);
    CHECK(lib.state().playlists->playlists.empty());
    CHECK(keyring.reads() == 4);
}

TEST_CASE("HTTP, parse, and invalid-next errors report clear messages", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    SECTION("429 rate limit") {
        server.answer(playlists_path(), Answer{.status = 429, .body = ""});
        lib.load();
        REQUIRE(wakes.wait_for(lib, playlists_done));
        CHECK(lib.state().status == LibraryStatus::Failed);
        CHECK(lib.state().message.find("429") != std::string::npos);
    }
    SECTION("500 server error") {
        server.answer(playlists_path(), Answer{.status = 500, .body = ""});
        lib.load();
        REQUIRE(wakes.wait_for(lib, playlists_done));
        CHECK(lib.state().status == LibraryStatus::Failed);
        CHECK(lib.state().message == "Apple answered HTTP 500");
    }
    SECTION("malformed JSON") {
        server.answer(playlists_path(), Answer{.body = "{bad"});
        lib.load();
        REQUIRE(wakes.wait_for(lib, playlists_done));
        CHECK(lib.state().status == LibraryStatus::Failed);
        CHECK(lib.state().message.starts_with("Can't read Apple's answer"));
    }
    SECTION("unsafe next link") {
        server.answer(
            playlists_path(),
            Answer{.body = R"({"data":[],"next":"https://evil.example/v1/me/library/x"})"});
        lib.load();
        REQUIRE(wakes.wait_for(lib, playlists_done));
        CHECK(lib.state().status == LibraryStatus::Failed);
        CHECK(lib.state().message.find("next link") != std::string::npos);
    }
    SECTION("malformed tracks JSON") {
        server.answer(tracks_path("p.bad"), Answer{.body = "not-json"});
        lib.open_playlist("p.bad");
        REQUIRE(wakes.wait_for(lib, tracks_done));
        CHECK(lib.state().tracks_status == TracksStatus::Failed);
        CHECK(lib.state().tracks_message.starts_with("Can't read Apple's answer"));
    }
}

TEST_CASE("pagination stops at max_pages", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(playlists_path(), Answer{.body = std::string{kPlaylistsPage1}});
    server.answer("/v1/me/library/playlists?offset=1&limit=100",
                  Answer{.body = std::string{kPlaylistsPage2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server, 1), keyring.source(), wakes.callback()};

    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    REQUIRE(lib.state().status == LibraryStatus::Ready);
    REQUIRE(lib.state().playlists->playlists.size() == 1);
    CHECK(server.requests() == 1);
}

TEST_CASE("all the library's songs open like a playlist (#679)", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/v1/me/library/songs?limit=100",
                  Answer{.body = R"({"data":[{"id":"i.a","type":"library-songs","attributes":{)"
                                 R"("name":"Track A","playParams":{"catalogId":"1001"}}}],)"
                                 R"("next":"/v1/me/library/songs?offset=1"})"});
    server.answer("/v1/me/library/songs?offset=1&limit=100",
                  Answer{.body = std::string{kTracksP1Page2}});
    server.answer(tracks_path("p.2"), Answer{.body = std::string{kTracksP2}});
    Keyring keyring;
    Wakes wakes;
    std::size_t songs = 2;
    int requests = 2;
    std::size_t max_pages = 50;
    SECTION("every page") {}
    SECTION("as many as fit, and says there are more") {
        max_pages = 1;
        songs = 1;
        requests = 1;
    }
    UserLibrary lib{options_for(server, max_pages), keyring.source(), wakes.callback()};
    lib.open_playlist(am::client::kLibrarySongsId);
    REQUIRE(wakes.wait_for(lib, tracks_done));
    const LibraryState state = lib.state();
    REQUIRE(state.tracks_status == TracksStatus::Ready);
    CHECK(state.tracks->playlist_id == am::client::kLibrarySongsId);
    REQUIRE(state.tracks->tracks.size() == songs);
    CHECK(state.tracks->tracks[0].title == "Track A");
    CHECK(state.tracks->tracks[0].catalog_id == 1001);
    CHECK(state.tracks->cut_short == (songs == 1));
    CHECK(server.requests() == requests);

    // A playlist and back: they're kept.
    lib.open_playlist("p.2");
    REQUIRE(wakes.wait_for(lib, tracks_done));
    CHECK_FALSE(lib.state().tracks->cut_short);
    lib.open_playlist(am::client::kLibrarySongsId);
    CHECK(lib.state().tracks == state.tracks);
    CHECK(server.requests() == requests + 1);
}

TEST_CASE("a library without songs is empty, not a failure (#679)", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    SECTION("no songs") {
        server.answer("/v1/me/library/songs?limit=100", Answer{.body = R"({"data":[]})"});
    }
    SECTION("Apple's 404 for nothing there") {}
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    lib.open_playlist(am::client::kLibrarySongsId);
    REQUIRE(wakes.wait_for(lib, tracks_done));
    REQUIRE(lib.state().tracks_status == TracksStatus::Ready);
    CHECK(lib.state().tracks->tracks.empty());
}

TEST_CASE("switching playlists cancels or drops an older slow track fetch", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(tracks_path("p.slow"),
                  Answer{.body = std::string{kTracksP1Page2}, .delay = 400ms});
    server.answer(tracks_path("p.fast"), Answer{.body = std::string{kTracksP2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    lib.open_playlist("p.slow");
    REQUIRE(server.wait_for_requests(1, 5s));
    lib.open_playlist("p.fast");
    REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) {
        return s.open_playlist_id == "p.fast" && tracks_done(s);
    }));
    std::this_thread::sleep_for(500ms);
    const LibraryState s = lib.state();
    CHECK(s.open_playlist_id == "p.fast");
    REQUIRE(s.tracks_status == TracksStatus::Ready);
    REQUIRE(s.tracks);
    CHECK(s.tracks->playlist_id == "p.fast");
    CHECK(s.tracks->tracks[0].title == "Track C");
}

TEST_CASE("clear() resets state, wipes tokens, and drops pages cleanly", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(playlists_path(), Answer{.body = std::string{kPlaylistsPage2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    const std::shared_ptr<const am::client::PlaylistListPage> kept = lib.state().playlists;
    REQUIRE(kept);

    lib.clear();
    const LibraryState cleared = lib.state();
    CHECK(cleared.status == LibraryStatus::Idle);
    CHECK(cleared.tracks_status == TracksStatus::Idle);
    CHECK_FALSE(cleared.playlists);
    CHECK_FALSE(cleared.tracks);
    CHECK(cleared.open_playlist_id.empty());
    // Previously published page stays valid after clear().
    CHECK(kept->playlists[0].name == "Second");

    // Next load re-reads the keyring because clear() wiped the cached tokens.
    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    CHECK(keyring.reads() == 2);
}

TEST_CASE("unreachable server fails cleanly", "[library]") {
    std::string origin;
    {
        const TestServer gone;
        REQUIRE(gone.ok());
        origin = gone.url("");
    }
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{
        {.page_limit = 100, .max_pages = 50, .origin = origin}, keyring.source(), wakes.callback()};
    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    CHECK(lib.state().status == LibraryStatus::Failed);
    CHECK(lib.state().message.starts_with("No answer from Apple"));
}

TEST_CASE("closing during a keyring read doesn't wait for the keyring", "[library]") {
    struct Prompt {
        std::mutex mutex;
        std::condition_variable cv;
        bool reading = false;
        bool answered = false;
    };
    auto prompt = std::make_shared<Prompt>();
    auto source = [prompt](const std::stop_token&) -> std::expected<LibraryTokens, std::string> {
        std::unique_lock lock(prompt->mutex);
        prompt->reading = true;
        prompt->cv.notify_all();
        prompt->cv.wait(lock, [&] { return prompt->answered; });
        return LibraryTokens{.developer_token = std::string{kDevToken},
                             .user_token = std::string{kUserToken}};
    };
    Wakes wakes;
    const auto start = std::chrono::steady_clock::now();
    {
        UserLibrary lib{{}, source, wakes.callback()};
        lib.load();
        std::unique_lock lock(prompt->mutex);
        REQUIRE(prompt->cv.wait_for(lock, 5s, [&] { return prompt->reading; }));
        CHECK(UserLibrary::token_reads_under_way());
    }
    CHECK(std::chrono::steady_clock::now() - start < 2s);
    const int wakes_before = wakes.count();

    {
        const std::scoped_lock lock(prompt->mutex);
        prompt->answered = true;
    }
    prompt->cv.notify_all();
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (UserLibrary::token_reads_under_way() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK_FALSE(UserLibrary::token_reads_under_way());
    CHECK(wakes.count() == wakes_before);
}

TEST_CASE("half-empty tokens, bad playlist ids, and concurrent 401 during pagination fail cleanly",
          "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    Wakes wakes;

    SECTION("token source returning empty user_token fails instead of stalling") {
        UserLibrary lib{options_for(server),
                        [](const std::stop_token&) {
                            return std::expected<LibraryTokens, std::string>{
                                LibraryTokens{.developer_token = "dev", .user_token = ""}};
                        },
                        wakes.callback()};
        lib.load();
        REQUIRE(wakes.wait_for(lib, playlists_done));
        CHECK(lib.state().status == LibraryStatus::NoToken);
        CHECK(server.requests() == 0);
    }

    SECTION("open_playlist fails cleanly on missing tokens or invalid id") {
        Keyring keyring;
        keyring.set_has_tokens(false);
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
        lib.open_playlist("p.1");
        REQUIRE(wakes.wait_for(lib, tracks_done));
        CHECK(lib.state().tracks_status == TracksStatus::Failed);

        keyring.set_has_tokens(true);
        lib.open_playlist("..");
        REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) {
            return s.open_playlist_id == ".." && tracks_done(s);
        }));
        CHECK(lib.state().tracks_status == TracksStatus::Failed);
        CHECK(lib.state().tracks_message == "Invalid playlist id");
        CHECK(server.requests() == 0);
    }

    SECTION("concurrent 401 on tracks doesn't hang a paginating playlists fetch") {
        server.answer(playlists_path(),
                      Answer{.body = std::string{kPlaylistsPage1}, .delay = 150ms});
        server.answer("/v1/me/library/playlists?offset=1&limit=100",
                      Answer{.body = std::string{kPlaylistsPage2}});
        server.answer(tracks_path("p.auth"), Answer{.status = 401, .body = ""});
        Keyring keyring;
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

        lib.load();
        lib.open_playlist("p.auth");
        REQUIRE(wakes.wait_for(
            lib, [](const LibraryState& s) { return tracks_done(s) && playlists_done(s); }));
        CHECK(lib.state().tracks_status == TracksStatus::Failed);
        CHECK(lib.state().status == LibraryStatus::NoToken);
    }

    SECTION("clear() mid-token-read drops the read without publishing") {
        struct Gate {
            std::mutex mutex;
            std::condition_variable cv;
            bool entered = false;
            bool release = false;
        };
        auto gate = std::make_shared<Gate>();
        auto source = [gate](const std::stop_token&) -> std::expected<LibraryTokens, std::string> {
            std::unique_lock lock(gate->mutex);
            gate->entered = true;
            gate->cv.notify_all();
            gate->cv.wait(lock, [&] { return gate->release; });
            return LibraryTokens{.developer_token = std::string{kDevToken},
                                 .user_token = std::string{kUserToken}};
        };
        UserLibrary lib{options_for(server), source, wakes.callback()};
        lib.clear(); // no-op when Idle
        lib.load();
        {
            std::unique_lock lock(gate->mutex);
            REQUIRE(gate->cv.wait_for(lock, 5s, [&] { return gate->entered; }));
        }
        lib.clear();
        {
            const std::scoped_lock lock(gate->mutex);
            gate->release = true;
        }
        gate->cv.notify_all();
        std::this_thread::sleep_for(50ms);
        CHECK(lib.state().status == LibraryStatus::Idle);
        CHECK(server.requests() == 0);
    }

    SECTION("tracks cache evicts once past 32 playlists") {
        Keyring keyring;
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
        for (int i = 0; i < 33; ++i) {
            const std::string id = "p." + std::to_string(i);
            server.answer(tracks_path(id), Answer{.body = std::string{kTracksP2}});
            lib.open_playlist(id);
            REQUIRE(wakes.wait_for(lib, [&](const LibraryState& s) {
                return s.open_playlist_id == id && tracks_done(s);
            }));
            REQUIRE(lib.state().tracks_status == TracksStatus::Ready);
        }
        CHECK(server.requests() == 33);
        // p.0 was evicted when the 33rd playlist was inserted, so reopening it
        // fetches it again.
        lib.open_playlist("p.0");
        REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) {
            return s.open_playlist_id == "p.0" && tracks_done(s);
        }));
        CHECK(server.requests() == 34);
    }
}

} // namespace

TEST_CASE("the sign-in comes from the keyring entry asked for (#283)", "[library][vault]") {
    // Entries of this test's own, new in every run, so it never reads the real ones.
    const std::string run = std::to_string(std::random_device{}());
    const std::string usual = std::string{am::pal::kVaultService} + "-test-library-usual-" + run;
    const std::string other = std::string{am::pal::kVaultService} + "-test-library-other-" + run;
    auto usual_vault = am::pal::CredentialVault::open(usual);
    auto other_vault = am::pal::CredentialVault::open(other);
    if (!usual_vault || !other_vault) {
        CHECK_FALSE(am::client::keyring_token_source(other, usual)({}).has_value());
        WARN("no password store here, skipping the rest");
        return;
    }
    // A made-up developer token that runs out in 2100, months after it's signed,
    // as Apple wants, in the three parts of a JWT.
    const std::string developer = std::string{"eyJhbGciOiJFUzI1NiIsImtpZCI6IksifQ"} + "." +
                                  "eyJpc3MiOiJUIiwiaWF0Ijo0MDkyNDQ0ODAwLCJleHAiOjQxMDI0NDQ4MDB9" +
                                  ".sig";
    const auto clean_up = [&] {
        CHECK(usual_vault->remove(am::pal::kDeveloperTokenSecret).has_value());
        CHECK(usual_vault->remove(am::pal::kMusicUserTokenSecret).has_value());
        CHECK(other_vault->remove(am::pal::kMusicUserTokenSecret).has_value());
    };
    CHECK(usual_vault->store(am::pal::kDeveloperTokenSecret, developer).has_value());
    CHECK(usual_vault->store(am::pal::kMusicUserTokenSecret, "usual-sign-in").has_value());

    // Signed out in the other entry, whatever the usual one holds.
    CHECK_FALSE(am::client::keyring_token_source(other, usual)({}).has_value());

    CHECK(other_vault->store(am::pal::kMusicUserTokenSecret, "other-sign-in").has_value());
    const auto tokens = am::client::keyring_token_source(other, usual)({});
    const auto usual_tokens = am::client::library_tokens_from_keyring(usual, usual);
    clean_up();
    REQUIRE(tokens.has_value());
    CHECK(tokens->developer_token == developer);
    CHECK(tokens->user_token == "other-sign-in");
    REQUIRE(usual_tokens.has_value());
    CHECK(usual_tokens->user_token == "usual-sign-in");
}

// The answer to a POST that adds to `id`; the URL has no page limit.
static std::string add_path(std::string_view id) {
    return "/v1/me/library/playlists/" + std::string{id} + "/tracks";
}

static bool add_done(const LibraryState& s) {
    return s.add.status != SongAddStatus::None && s.add.status != SongAddStatus::Adding;
}

TEST_CASE("add_song() adds once, says so and fetches the open playlist again (#467)",
          "[library][add]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(playlists_path(), Answer{.body = std::string{kPlaylistsPage2}});
    server.answer(tracks_path("p.2"), Answer{.body = std::string{kTracksP2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    lib.open_playlist("p.2");
    REQUIRE(wakes.wait_for(lib, tracks_done));
    REQUIRE(lib.state().tracks->tracks.size() == 1);
    CHECK(lib.state().add.status == SongAddStatus::None);

    SECTION("added") {
        server.answer(add_path("p.2"), Answer{.status = 204});
        server.answer(tracks_path("p.2"),
                      Answer{.body =
                                 R"({"data":[{"id":"i.c","type":"library-songs","attributes":{}},)"
                                 R"({"id":"i.d","type":"library-songs","attributes":{}}]})"});
        const std::uint64_t id = lib.add_song("p.2", 1234);
        REQUIRE(id != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.id == id);
        CHECK(lib.state().add.status == SongAddStatus::Added);
        // The songs shown stay until the new ones are here.
        CHECK(lib.state().tracks_status == TracksStatus::Ready);
        CHECK(wakes.wait_for(lib, [](const LibraryState& s) {
            return s.tracks_status == TracksStatus::Ready && s.tracks &&
                   s.tracks->tracks.size() == 2;
        }));
        CHECK(server.requests() == 4); // playlists, songs, one POST, songs again
    }
    SECTION("added, but the songs can't be fetched again: the ones shown stay") {
        server.answer(add_path("p.2"), Answer{.status = 204});
        server.answer(tracks_path("p.2"), Answer{.status = 500});
        REQUIRE(lib.add_song("p.2", 1234) != 0);
        REQUIRE(server.wait_for_requests(4, 5s));
        std::this_thread::sleep_for(100ms); // the answer to the fourth
        CHECK(lib.state().add.status == SongAddStatus::Added);
        CHECK(lib.state().tracks_status == TracksStatus::Ready);
        REQUIRE(lib.state().tracks);
        CHECK(lib.state().tracks->tracks.size() == 1);
    }
    SECTION("added, and Apple says the playlist is empty: the songs shown stay") {
        server.answer(add_path("p.2"), Answer{.status = 204});
        server.answer(tracks_path("p.2"), Answer{.status = 404});
        REQUIRE(lib.add_song("p.2", 1234) != 0);
        REQUIRE(server.wait_for_requests(4, 5s));
        std::this_thread::sleep_for(100ms);
        CHECK(lib.state().tracks_status == TracksStatus::Ready);
        REQUIRE(lib.state().tracks);
        CHECK(lib.state().tracks->tracks.size() == 1);
    }
    SECTION("into another playlist: opened next, it isn't called empty") {
        server.answer(add_path("p.1"), Answer{.status = 204});
        server.answer(tracks_path("p.1"), Answer{.status = 404});
        REQUIRE(lib.add_song("p.1", 1234) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        lib.open_playlist("p.1");
        REQUIRE(wakes.wait_for(lib, tracks_done));
        CHECK(lib.state().tracks_status == TracksStatus::Failed);
    }
    SECTION("into another playlist: the open one isn't fetched again") {
        server.answer(add_path("p.1"), Answer{.status = 204});
        REQUIRE(lib.add_song("p.1", 1234) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        std::this_thread::sleep_for(100ms);
        CHECK(server.requests() == 3);
        CHECK(server.last_request().starts_with("POST " + add_path("p.1") + " HTTP/1.1\r\n"));
        CHECK(server.last_request().ends_with(R"({"data":[{"id":"1234","type":"songs"}]})"));
    }
}

TEST_CASE("add_song() reports a refusal or an unclear answer and never sends twice (#467)",
          "[library][add]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    struct Case {
        Answer answer;
        SongAddStatus status;
        std::string_view message;
    };
    const Case cases[] = {
        {{.status = 403}, SongAddStatus::NotAdded, "Apple didn't allow it (403)"},
        {{.status = 404},
         SongAddStatus::NotAdded,
         "Apple can't find the playlist or the song (404)"},
        {{.status = 429}, SongAddStatus::NotAdded, "too many requests (429), wait a moment"},
        {{.status = 500}, SongAddStatus::Unknown, ""},
        {{.hang_up = true}, SongAddStatus::Unknown, ""},
    };
    int sent = 0;
    for (const Case& c : cases) {
        INFO(c.answer.status);
        server.answer(add_path("p.1"), c.answer);
        const std::uint64_t id = lib.add_song("p.1", 1234);
        REQUIRE(id != 0);
        ++sent;
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.id == id);
        CHECK(lib.state().add.status == c.status);
        CHECK(lib.state().add.message == c.message);
        std::this_thread::sleep_for(50ms); // a retry would come at once
        CHECK(server.requests() == sent);
    }
    CHECK(keyring.reads() == 2); // again after the 403, as for a fetch
}

TEST_CASE("one add at a time, and signing out ends it (#467)", "[library][add]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(add_path("p.1"), Answer{.status = 204, .delay = 1s});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    CHECK(lib.add_song("", 1234) == 0);
    CHECK(lib.add_song("p.1", 0) == 0);

    SECTION("a second one is turned away") {
        REQUIRE(lib.add_song("p.1", 1234) != 0);
        CHECK(lib.add_song("p.1", 1234) == 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.status == SongAddStatus::Added);
        CHECK(server.requests() == 1);
    }
    SECTION("signing out once it's sent: it may still have happened") {
        REQUIRE(lib.add_song("p.1", 1234) != 0);
        REQUIRE(server.wait_for_requests(1, 5s));
        lib.clear();
        CHECK(lib.state().add.status == SongAddStatus::Unknown);
    }
    SECTION("quitting waits for it, but not for ever") {
        CHECK(lib.wait_for_add(0ms)); // nothing under way
        REQUIRE(lib.add_song("p.1", 1234) != 0);
        CHECK_FALSE(lib.wait_for_add(20ms));
        CHECK(lib.wait_for_add(5s));
        CHECK(lib.state().add.status == SongAddStatus::Added);
        CHECK(server.requests() == 1);
    }
    SECTION("no sign-in") {
        keyring.set_has_tokens(false);
        REQUIRE(lib.add_song("p.1", 1234) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.status == SongAddStatus::NotAdded);
        CHECK(lib.state().add.message == "Sign in with your Apple ID to view your library");
        CHECK(server.requests() == 0);
    }
}

// Where a new playlist is posted: the playlists' address, with no page limit.
static std::string create_path() { return "/v1/me/library/playlists"; }

constexpr std::string_view kMadeJson =
    R"({"data":[{"id":"p.new","type":"library-playlists","attributes":{"name":"Road"}}]})";

constexpr std::string_view kBothPlaylists =
    R"({"data":[{"id":"p.2","type":"library-playlists","attributes":{"name":"Second"}},)"
    R"({"id":"p.new","type":"library-playlists","attributes":{"name":"Road"}}]})";

static std::size_t playlist_count(const LibraryState& s) {
    return s.playlists ? s.playlists->playlists.size() : 0;
}

static constexpr std::array<std::uint64_t, 1> kOneSong{1234};

TEST_CASE("create_playlist() posts once and fetches the playlists again (#467)", "[library][add]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(playlists_path(), Answer{.body = std::string{kPlaylistsPage2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    REQUIRE(playlist_count(lib.state()) == 1);

    SECTION("made") {
        server.answer(create_path(), Answer{.status = 201, .body = std::string{kMadeJson}});
        server.answer(playlists_path(),
                      Answer{.body = std::string{kBothPlaylists}, .delay = 200ms});
        const std::uint64_t id = lib.create_playlist("Road", kOneSong);
        REQUIRE(id != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.id == id);
        CHECK(lib.state().add.status == SongAddStatus::Added);
        // The list shown stays until the new one is here.
        CHECK(lib.state().status == LibraryStatus::Ready);
        CHECK(playlist_count(lib.state()) == 1);
        CHECK(wakes.wait_for(lib, [](const LibraryState& s) { return playlist_count(s) == 2; }));
        CHECK(server.requests() == 3); // the list, one POST, the list again
    }
    SECTION("the body has the name and the song") {
        server.answer(create_path(), Answer{.status = 403});
        REQUIRE(lib.create_playlist("Road", kOneSong) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(server.last_request().starts_with("POST " + create_path() + " HTTP/1.1\r\n"));
        CHECK(server.last_request().ends_with(
            R"({"attributes":{"name":"Road"},"relationships":{"tracks":{"data":[)"
            R"({"id":"1234","type":"songs"}]}}})"));
    }
    SECTION("several songs go in one request, in their order (#725)") {
        server.answer(create_path(), Answer{.status = 201, .body = std::string{kMadeJson}});
        constexpr std::array<std::uint64_t, 3> kSongs{30, 10, 30};
        REQUIRE(lib.create_playlist("Road", kSongs) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.status == SongAddStatus::Added);
        CHECK(server.wait_for_requests(3, 5s)); // the list, one POST, the list again
    }
    SECTION("the body has all of them") {
        server.answer(create_path(), Answer{.status = 403});
        constexpr std::array<std::uint64_t, 3> kSongs{30, 10, 30};
        REQUIRE(lib.create_playlist("Road", kSongs) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(server.last_request().ends_with(
            R"("tracks":{"data":[{"id":"30","type":"songs"},{"id":"10","type":"songs"},)"
            R"({"id":"30","type":"songs"}]}}})"));
    }
    SECTION("Apple doesn't know one of several") {
        server.answer(create_path(), Answer{.status = 404});
        constexpr std::array<std::uint64_t, 2> kSongs{30, 10};
        REQUIRE(lib.create_playlist("Road", kSongs) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.message == "Apple can't find one of the songs (404)");
    }
    SECTION("made, but Apple doesn't show its songs yet: it isn't called empty") {
        server.answer(create_path(), Answer{.status = 201, .body = std::string{kMadeJson}});
        server.answer(tracks_path("p.new"), Answer{.status = 404});
        REQUIRE(lib.create_playlist("Road", kOneSong) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        lib.open_playlist("p.new");
        REQUIRE(wakes.wait_for(lib, tracks_done));
        CHECK(lib.state().tracks_status == TracksStatus::Failed);
    }
    SECTION("made, but the list can't be fetched again: the one shown stays") {
        server.answer(create_path(), Answer{.status = 201, .body = std::string{kMadeJson}});
        server.answer(playlists_path(), Answer{.status = 500});
        REQUIRE(lib.create_playlist("Road", kOneSong) != 0);
        REQUIRE(server.wait_for_requests(3, 5s));
        std::this_thread::sleep_for(100ms); // the answer to the third
        CHECK(lib.state().status == LibraryStatus::Ready);
        CHECK(playlist_count(lib.state()) == 1);
    }
}

TEST_CASE("create_playlist() reports a refusal or an unclear answer and never sends twice (#467)",
          "[library][add]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    struct Case {
        Answer answer;
        SongAddStatus status;
        std::string_view message;
    };
    const Case cases[] = {
        {{.status = 403}, SongAddStatus::NotAdded, "Apple didn't allow it (403)"},
        {{.status = 404}, SongAddStatus::NotAdded, "Apple can't find the song (404)"},
        {{.status = 429}, SongAddStatus::NotAdded, "too many requests (429), wait a moment"},
        {{.status = 500}, SongAddStatus::Unknown, "HTTP 500"},
        {{.hang_up = true}, SongAddStatus::Unknown, "network error"},
    };
    int sent = 0;
    for (const Case& c : cases) {
        INFO(c.answer.status);
        server.answer(create_path(), c.answer);
        REQUIRE(lib.create_playlist("Road", kOneSong) != 0);
        ++sent;
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.status == c.status);
        CHECK(lib.state().add.message == c.message);
        std::this_thread::sleep_for(50ms); // a retry would come at once
        // The list was never asked for, so there's none to fetch again.
        CHECK(server.requests() == sent);
    }
}

TEST_CASE("songs Apple no longer has are left out of a new playlist, and counted (#725)",
          "[library][add]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/v1/me/storefront",
                  Answer{.body = R"({"data":[{"id":"ca","type":"storefronts"}]})"});
    server.answer(create_path(), Answer{.status = 403}); // so the last request is that one
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    lib.load_storefront();
    REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) { return !s.storefront.empty(); }));

    const auto song = [](std::uint64_t id) {
        return R"({"id":")" + std::to_string(id) +
               R"(","type":"songs","attributes":{"name":"A","artistName":"B","albumName":"C",)"
               R"("durationInMillis":120000}})";
    };
    const auto check_path = [](std::span<const std::uint64_t> ids) {
        return am::net::catalog_songs_request("dev", "ca", ids, "").url;
    };
    const auto make = [&](std::span<const std::uint64_t> songs) {
        REQUIRE(lib.create_playlist("Road", songs) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
    };
    constexpr std::array<std::uint64_t, 5> kSongs{30, 10, 40, 30, 20};
    constexpr std::array<std::uint64_t, 4> kEachOnce{30, 10, 40, 20}; // what's asked about
    constexpr std::string_view kAll =
        R"("data":[{"id":"30","type":"songs"},{"id":"10","type":"songs"},)"
        R"({"id":"40","type":"songs"},{"id":"30","type":"songs"},{"id":"20","type":"songs"}]}}})";

    SECTION("the rest keep their order, and one that's in twice stays twice") {
        server.answer(check_path(kEachOnce),
                      Answer{.body = R"({"data":[)" + song(20) + "," + song(30) + "]}"});
        make(kSongs);
        CHECK(server.requests() == 3); // the store, the question, the playlist
        CHECK(server.last_request().ends_with(
            R"("data":[{"id":"30","type":"songs"},{"id":"30","type":"songs"},)"
            R"({"id":"20","type":"songs"}]}}})"));
        CHECK(lib.state().add.left_out == 2);
        make(kOneSong); // isn't asked about, and starts counting anew
        CHECK(server.requests() == 4);
        CHECK(lib.state().add.left_out == 0);
    }
    SECTION("no answer to that: all are sent") {
        server.answer(check_path(kEachOnce), Answer{.status = 500});
        make(kSongs);
        CHECK(server.last_request().ends_with(kAll));
        CHECK(lib.state().add.left_out == 0);
    }
    SECTION("an answer that can't be read: all are sent") {
        const std::string body =
            GENERATE(R"({})", R"({"errors":[{"status":"500"}]})", R"({"data":null})", "not JSON",
                     R"({"data":[{"id":"30","type":"songs"},{"id":"","type":"songs"}]})");
        INFO(body);
        server.answer(check_path(kEachOnce), Answer{.body = body});
        make(kSongs);
        CHECK(server.last_request().ends_with(kAll));
        CHECK(lib.state().add.left_out == 0);
    }
    SECTION("refused: no playlist is asked for, and the tokens are read again next time") {
        const int status = GENERATE(401, 403);
        INFO(status);
        server.answer(check_path(kEachOnce), Answer{.status = status});
        const int reads = keyring.reads();
        make(kSongs);
        CHECK(server.requests() == 2); // the store and the question
        CHECK(lib.state().add.status == SongAddStatus::NotAdded);
        CHECK(lib.state().add.message.contains(std::to_string(status)));
        make(kOneSong);
        CHECK(keyring.reads() == reads + 1);
    }
    SECTION("only ids in the answer, and as many as one question holds") {
        std::vector<std::uint64_t> many(am::net::kMaxSongIdsPerRequest);
        std::iota(many.begin(), many.end(), std::uint64_t{1'000'000'000});
        std::string body = R"({"data":[)";
        for (const std::uint64_t id : many) {
            body += R"({"id":")" + std::to_string(id) + R"("},)";
        }
        body.back() = ']';
        server.answer(check_path(many), Answer{.body = body + "}"});
        many.push_back(many.front()); // in twice, asked about once
        make(many);
        CHECK(server.requests() == 3);
        CHECK(lib.state().add.left_out == 0);
        CHECK_FALSE(lib.state().add.more_left_out);
    }
    SECTION("no answer for the second question: what's known to be gone is still left out") {
        std::vector<std::uint64_t> many(am::net::kMaxSongIdsPerRequest + 2);
        std::iota(many.begin(), many.end(), std::uint64_t{100});
        const std::span<const std::uint64_t> all{many};
        server.answer(check_path(all.first(many.size() - 2)),
                      Answer{.body = R"({"data":[)" + song(100) + "]}"});
        server.answer(check_path(all.last(2)), Answer{.status = 500});
        make(many);
        CHECK(server.requests() == 4);
        CHECK(lib.state().add.left_out == many.size() - 3);
        CHECK(lib.state().add.more_left_out);
    }
    SECTION("one song is left, and Apple can't find it") {
        server.answer(check_path(kEachOnce), Answer{.body = R"({"data":[)" + song(20) + "]}"});
        server.answer(create_path(), Answer{.status = 404});
        make(kSongs);
        CHECK(lib.state().add.message == "Apple can't find the song (404)");
    }
    SECTION("none of them: no playlist is made") {
        const bool not_found = GENERATE(true, false);
        INFO(not_found);
        server.answer(check_path(kEachOnce),
                      not_found ? Answer{.status = 404} : Answer{.body = R"({"data":[]})"});
        make(kSongs);
        CHECK(server.requests() == 2); // the store and the question
        CHECK(lib.state().add.status == SongAddStatus::NotAdded);
        CHECK(lib.state().add.message == "Apple Music no longer has any of the songs");
    }
    SECTION("none of the songs in the second question") {
        std::vector<std::uint64_t> many(am::net::kMaxSongIdsPerRequest + 2);
        std::iota(many.begin(), many.end(), std::uint64_t{100});
        const auto first = std::span<const std::uint64_t>{many}.first(many.size() - 2);
        std::string body = R"({"data":[)" + song(first.front());
        for (const std::uint64_t id : first.subspan(1)) {
            body += ',';
            body += song(id);
        }
        server.answer(check_path(first), Answer{.body = body + "]}"});
        server.answer(check_path(std::span<const std::uint64_t>{many}.last(2)),
                      Answer{.status = 404});
        make(many);
        CHECK(server.requests() == 4);
        CHECK(lib.state().add.left_out == 2);
        CHECK(server.last_request().ends_with(R"({"id":")" + std::to_string(first.back()) +
                                              R"(","type":"songs"}]}}})"));
    }
    SECTION("only the last song is left to ask about") {
        std::vector<std::uint64_t> many(am::net::kMaxSongIdsPerRequest + 1);
        std::iota(many.begin(), many.end(), std::uint64_t{100});
        const std::span<const std::uint64_t> all{many};
        server.answer(check_path(all.first(many.size() - 1)), Answer{.status = 404});
        SECTION("Apple has it") {
            server.answer(check_path(all.last(1)),
                          Answer{.body = R"({"data":[)" + song(many.back()) + "]}"});
            make(many);
            CHECK(server.requests() == 4);
            CHECK(lib.state().add.left_out == many.size() - 1);
            CHECK(server.last_request().ends_with(
                R"("data":[{"id":")" + std::to_string(many.back()) + R"(","type":"songs"}]}}})"));
        }
        SECTION("Apple doesn't") {
            server.answer(check_path(all.last(1)), Answer{.status = 404});
            make(many);
            CHECK(server.requests() == 3);
            CHECK(lib.state().add.message == "Apple Music no longer has any of the songs");
        }
    }
    SECTION("more than one question can hold") {
        std::vector<std::uint64_t> many(am::net::kMaxSongIdsPerRequest + 2);
        std::iota(many.begin(), many.end(), std::uint64_t{100});
        const auto first = std::span<const std::uint64_t>{many}.first(many.size() - 2);
        std::string body = R"({"data":[)";
        for (const std::uint64_t id : first.subspan(1)) { // all but the first
            body += song(id);
            body += ',';
        }
        body.back() = ']';
        server.answer(check_path(first), Answer{.body = body + "}"});
        server.answer(check_path(std::span<const std::uint64_t>{many}.last(2)),
                      Answer{.body = R"({"data":[)" + song(many.back()) + "]}"});
        make(many);
        CHECK(server.requests() == 4);
        CHECK(lib.state().add.left_out == 2);
        const std::string sent = server.last_request();
        CHECK(sent.contains(R"("data":[{"id":"101",)"));
        CHECK(sent.ends_with(R"({"id":")" + std::to_string(many.back() - 2) +
                             R"(","type":"songs"},{"id":")" + std::to_string(many.back()) +
                             R"(","type":"songs"}]}}})"));
    }
    SECTION("signing out before the answer: nothing was made") {
        server.answer(check_path(kEachOnce), Answer{.delay = 1s});
        REQUIRE(lib.create_playlist("Road", kSongs) != 0);
        REQUIRE(server.wait_for_requests(2, 5s));
        lib.clear();
        CHECK(lib.state().add.status == SongAddStatus::NotAdded);
        std::this_thread::sleep_for(50ms);
        CHECK(server.requests() == 2);
    }
}

TEST_CASE("a new playlist counts as the one add under way (#467)", "[library][add]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(create_path(), Answer{.status = 201, .delay = 1s});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    CHECK(lib.create_playlist("", kOneSong) == 0);
    CHECK(lib.create_playlist("   ", kOneSong) == 0);
    CHECK(lib.create_playlist("Road", {}) == 0);
    constexpr std::array<std::uint64_t, 2> kNotOne{1234, 0};
    CHECK(lib.create_playlist("Road", kNotOne) == 0);

    SECTION("nothing else goes meanwhile, and quitting waits for it") {
        REQUIRE(lib.create_playlist("Road", kOneSong) != 0);
        CHECK(lib.create_playlist("Road", kOneSong) == 0);
        CHECK(lib.add_song("p.1", 1234) == 0);
        CHECK_FALSE(lib.wait_for_add(20ms));
        CHECK(lib.wait_for_add(5s));
        CHECK(lib.state().add.status == SongAddStatus::Added);
        CHECK(server.requests() == 1);
    }
    SECTION("signing out once it's sent: it may still have happened") {
        REQUIRE(lib.create_playlist("Road", kOneSong) != 0);
        REQUIRE(server.wait_for_requests(1, 5s));
        lib.clear();
        CHECK(lib.state().add.status == SongAddStatus::Unknown);
    }
    SECTION("no sign-in") {
        keyring.set_has_tokens(false);
        REQUIRE(lib.create_playlist("Road", kOneSong) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.status == SongAddStatus::NotAdded);
        CHECK(server.requests() == 0);
    }
}

static std::string home_path() {
    return am::net::recommendations_request(kDevToken, kUserToken, "").url;
}

static std::string recent_path() {
    return am::net::recently_played_request(kDevToken, kUserToken, "").url;
}

constexpr std::string_view kRecentJson =
    R"({"data":[{"id":"l.r","type":"library-albums","href":"/v1/me/library/albums/l.r",)"
    R"("attributes":{"name":"Last Played"}}]})";

constexpr std::string_view kHomeJson =
    R"({"data":[{"id":"6-a","attributes":{"title":{"stringForDisplay":"Made for Sample"}},)"
    R"("relationships":{"contents":{"data":[{"id":"pl.a","type":"playlists",)"
    R"("href":"/v1/catalog/ca/playlists/pl.a","attributes":{"name":"Sample Mix"}}]}}}]})";

TEST_CASE("the Home page loads once, and its items' songs on demand (#484)", "[library][home]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(home_path(), Answer{.body = std::string{kHomeJson}});
    server.answer("/v1/catalog/ca/playlists/pl.a/tracks?limit=100",
                  Answer{.body = std::string{kTracksP1Page2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    const auto home_done = [](const LibraryState& s) {
        // And what was played last, asked for with it: here there's none (#680).
        return (s.home.status == FetchStatus::Ready || s.home.status == FetchStatus::Failed) &&
               !s.home.recent_loading;
    };
    const auto songs_done = [](const LibraryState& s) {
        return s.item_songs.status == FetchStatus::Ready ||
               s.item_songs.status == FetchStatus::Failed;
    };

    CHECK(lib.state().home.status == FetchStatus::Idle);
    lib.load_home();
    lib.load_home();
    REQUIRE(wakes.wait_for(lib, home_done));
    lib.load_home();
    REQUIRE(lib.state().home.page);
    REQUIRE(lib.state().home.page->groups.size() == 1);
    const auto page = lib.state().home.page;
    CHECK(page->groups[0].title == "Made for Sample");
    CHECK(server.requests() == 2);

    const std::uint64_t id = lib.fetch_item_songs(page->groups[0].items[0].href);
    REQUIRE(wakes.wait_for(lib, songs_done));
    CHECK(lib.state().item_songs.id == id);
    REQUIRE(lib.state().item_songs.songs);
    REQUIRE(lib.state().item_songs.songs->tracks.size() == 1);
    CHECK(lib.state().item_songs.songs->tracks[0].catalog_id == 1002);
    CHECK(server.requests() == 3);
    CHECK(keyring.reads() == 1);
    // The playlists weren't asked for.
    CHECK(lib.state().status == LibraryStatus::Idle);

    SECTION("it's fetched again only when it's older than asked") {
        lib.refresh_home_older_than(1h);
        std::this_thread::sleep_for(50ms);
        CHECK(server.requests() == 3);
        // Slow, so the first refresh can't be done before the second (#741).
        server.answer(home_path(), Answer{.body = std::string{kHomeJson}, .delay = 1s});
        lib.refresh_home_older_than(0s);
        lib.refresh_home_older_than(0s); // one is under way
        CHECK(lib.state().home.page == page);
        REQUIRE(wakes.wait_for(lib, home_done));
        CHECK(lib.state().home.page != page);
        CHECK(server.requests() == 5);
        lib.clear();
        lib.refresh_home_older_than(0s); // signed out
        CHECK(lib.state().home.status == FetchStatus::Idle);
    }
    SECTION("songs for the queue don't call off songs to play, or the other way round (#466)") {
        const std::string_view href = page->groups[0].items[0].href;
        const std::uint64_t play = lib.fetch_item_songs(href);
        const std::uint64_t queued = lib.fetch_item_songs(href, am::client::ItemUse::Queue);
        REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) {
            return s.item_songs.status == FetchStatus::Ready &&
                   s.queued_songs.status == FetchStatus::Ready;
        }));
        CHECK(lib.state().item_songs.id == play);
        CHECK(lib.state().queued_songs.id == queued);
        lib.clear();
        CHECK(lib.state().queued_songs.status == FetchStatus::Idle);
        CHECK(lib.state().queued_songs.id == queued); // ids never come twice
    }
    SECTION("an address that isn't Apple's shape is never fetched") {
        const std::uint64_t next = lib.fetch_item_songs("//example.invalid/v1");
        CHECK(next != id);
        CHECK(lib.state().item_songs.status == FetchStatus::Failed);
        std::this_thread::sleep_for(50ms);
        CHECK(server.requests() == 3);
    }
    SECTION("a refresh that fails keeps the page and says why") {
        server.answer(home_path(), Answer{.status = 500});
        lib.refresh_home();
        CHECK(lib.state().home.page == page);
        REQUIRE(wakes.wait_for(lib, home_done));
        CHECK(lib.state().home.status == FetchStatus::Failed);
        CHECK(lib.state().home.message == "Apple answered HTTP 500");
        CHECK(lib.state().home.page == page);
    }
    SECTION("signing out empties it, with a request under way too") {
        server.answer(home_path(), Answer{.body = std::string{kHomeJson}, .delay = 200ms});
        lib.refresh_home();
        REQUIRE(server.wait_for_requests(5, 5s));
        lib.clear();
        std::this_thread::sleep_for(400ms);
        CHECK(lib.state().home.status == FetchStatus::Idle);
        CHECK_FALSE(lib.state().home.page);
        CHECK_FALSE(lib.state().item_songs.songs);
    }
}

TEST_CASE("what was played last comes with the Home page, and never holds it up (#680)",
          "[library][home]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(home_path(), Answer{.body = std::string{kHomeJson}});
    server.answer(recent_path(), Answer{.body = std::string{kRecentJson}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    const auto both_done = [](const LibraryState& s) {
        return s.home.status != FetchStatus::Loading && !s.home.recent_loading;
    };
    lib.load_home();
    REQUIRE(wakes.wait_for(lib, both_done));
    REQUIRE(lib.state().home.recent);
    REQUIRE(lib.state().home.recent->items.size() == 1);
    const auto recent = lib.state().home.recent;
    CHECK(recent->items[0].name == "Last Played");
    CHECK(server.requests() == 2);

    SECTION("a refresh of Home fetches it again, and the old one stays until then") {
        lib.refresh_home();
        CHECK(lib.state().home.recent == recent);
        REQUIRE(wakes.wait_for(lib, both_done));
        CHECK(lib.state().home.recent != recent);
        CHECK(server.requests() == 4);
    }
    SECTION("when it fails it's gone, and Home is as it would be") {
        server.answer(recent_path(), Answer{.status = GENERATE(403, 500)});
        lib.refresh_home();
        REQUIRE(wakes.wait_for(lib, both_done));
        CHECK(lib.state().home.status == FetchStatus::Ready);
        CHECK(lib.state().home.page);
        CHECK_FALSE(lib.state().home.recent);
        CHECK(keyring.reads() == 1); // Home's own answer says when the sign-in is bad
    }
    SECTION("an answer that can't be read is gone too") {
        server.answer(recent_path(), Answer{.body = "<html>"});
        lib.refresh_home();
        REQUIRE(wakes.wait_for(lib, both_done));
        CHECK(lib.state().home.status == FetchStatus::Ready);
        CHECK_FALSE(lib.state().home.recent);
    }
    SECTION("a slow one doesn't keep Home waiting, and signing out empties it") {
        server.answer(recent_path(), Answer{.body = std::string{kRecentJson}, .delay = 300ms});
        lib.refresh_home();
        REQUIRE(wakes.wait_for(
            lib, [](const LibraryState& s) { return s.home.status == FetchStatus::Ready; }));
        CHECK(lib.state().home.recent_loading);
        lib.clear();
        std::this_thread::sleep_for(500ms);
        CHECK_FALSE(lib.state().home.recent);
        CHECK_FALSE(lib.state().home.recent_loading);
    }
}

TEST_CASE("the Home page never loads with the last account's sign-in (#484)", "[library][home]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(home_path(), Answer{.body = std::string{kHomeJson}});
    // The keyring's first answer is slow, and by then someone else signed in.
    std::atomic<int> reads{0};
    std::atomic<bool> answer_first{false};
    const auto keyring = [&](const std::stop_token&) -> std::expected<LibraryTokens, std::string> {
        const bool first = reads.fetch_add(1) == 0;
        while (first && !answer_first) {
            std::this_thread::sleep_for(1ms);
        }
        return LibraryTokens{.developer_token = std::string{kDevToken},
                             .user_token = first ? "first-account" : "second-account"};
    };
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring, wakes.callback()};
    lib.load_home();
    while (reads == 0) {
        std::this_thread::sleep_for(1ms);
    }
    lib.clear(); // the first signs out, the second signs in
    SECTION("Home") { lib.load_home(); }
    SECTION("the songs of something on it") {
        server.answer("/v1/catalog/ca/playlists/pl.a/tracks?limit=100",
                      Answer{.body = std::string{kTracksP1Page2}});
        (void)lib.fetch_item_songs("/v1/catalog/ca/playlists/pl.a");
    }
    answer_first = true;
    REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) {
        return s.home.status == FetchStatus::Ready || s.item_songs.status == FetchStatus::Ready;
    }));
    CHECK(reads == 2);
    // Home asks for what was played last too, and both are the second account's.
    REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) { return !s.home.recent_loading; }));
    CHECK(server.requests() == (lib.state().home.page ? 2 : 1));
    CHECK(server.last_request().find("Music-User-Token: second-account") != std::string::npos);
}

TEST_CASE("the Home page says so when nobody is signed in (#484)", "[library][home]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    keyring.set_has_tokens(false);
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    lib.load_home();
    REQUIRE(wakes.wait_for(
        lib, [](const LibraryState& s) { return s.home.status == FetchStatus::Failed; }));
    CHECK(lib.state().home.message == "Sign in with your Apple ID to view your library");
    CHECK(server.requests() == 0);
}

TEST_CASE("the user's store is asked for once, and forgotten on sign-out (#199)", "[library]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    const auto has_store = [](const LibraryState& s) { return !s.storefront.empty(); };
    const Answer canada{.body = R"({"data":[{"id":"ca","type":"storefronts"}]})"};

    SECTION("once") {
        server.answer("/v1/me/storefront", canada);
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
        lib.load_storefront();
        lib.load_storefront();
        REQUIRE(wakes.wait_for(lib, has_store));
        lib.load_storefront();
        std::this_thread::sleep_for(50ms);
        CHECK(lib.state().storefront == "ca");
        CHECK(server.requests() == 1);

        lib.clear();
        CHECK(lib.state().storefront.empty());
        lib.load_storefront(); // someone else, perhaps
        REQUIRE(wakes.wait_for(lib, has_store));
        CHECK(server.requests() == 2);
    }
    SECTION("a failure isn't shown, nor asked again right away") {
        server.answer("/v1/me/storefront", Answer{.status = 500});
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
        lib.load_storefront();
        REQUIRE(server.wait_for_requests(1, 5s));
        std::this_thread::sleep_for(100ms);
        lib.load_storefront();
        std::this_thread::sleep_for(50ms);
        CHECK(server.requests() == 1);
        CHECK(lib.state().storefront.empty());
        CHECK(lib.state().status == LibraryStatus::Idle);
    }
    SECTION("signed out while it's under way") {
        Answer slow = canada;
        slow.delay = 200ms;
        server.answer("/v1/me/storefront", slow);
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
        lib.load_storefront();
        REQUIRE(server.wait_for_requests(1, 5s));
        lib.clear();
        std::this_thread::sleep_for(400ms);
        CHECK(lib.state().storefront.empty());
    }
}

TEST_CASE("a long mix comes with all its pages of songs (#501)", "[library][home]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::string first = "/v1/catalog/ca/playlists/pl.a/tracks?limit=100";
    const std::string second = "/v1/catalog/ca/playlists/pl.a/tracks?offset=100";
    const auto page = [](std::string_view id, std::string_view next) {
        return Answer{.body = R"({"data":[{"id":")" + std::string{id} +
                              R"(","type":"songs","attributes":{}}],"next":")" + std::string{next} +
                              R"("})"};
    };
    server.answer(first, page("1001", second));
    Keyring keyring;
    Wakes wakes;
    UserLibraryOptions options = options_for(server);
    const auto songs_done = [](const LibraryState& s) {
        return s.item_songs.status == FetchStatus::Ready ||
               s.item_songs.status == FetchStatus::Failed;
    };

    SECTION("both pages, in order") {
        server.answer(second + "&limit=100", Answer{.body = std::string{kTracksP1Page2}});
        UserLibrary lib{options, keyring.source(), wakes.callback()};
        (void)lib.fetch_item_songs("/v1/catalog/ca/playlists/pl.a");
        REQUIRE(wakes.wait_for(lib, songs_done));
        REQUIRE(lib.state().item_songs.songs);
        REQUIRE(lib.state().item_songs.songs->tracks.size() == 2);
        CHECK(lib.state().item_songs.songs->tracks[0].catalog_id == 1001);
        CHECK(lib.state().item_songs.songs->tracks[1].catalog_id == 1002);
        CHECK(server.requests() == 2);
    }
    SECTION("no more than max_pages") {
        options.max_pages = 1;
        UserLibrary lib{options, keyring.source(), wakes.callback()};
        (void)lib.fetch_item_songs("/v1/catalog/ca/playlists/pl.a");
        REQUIRE(wakes.wait_for(lib, songs_done));
        REQUIRE(lib.state().item_songs.songs);
        CHECK(lib.state().item_songs.songs->tracks.size() == 1);
        CHECK(server.requests() == 1);
    }
    SECTION("a link that leaves the playlist is never followed") {
        server.answer(first, page("1001", "/v1/me/library/songs?offset=100"));
        UserLibrary lib{options, keyring.source(), wakes.callback()};
        (void)lib.fetch_item_songs("/v1/catalog/ca/playlists/pl.a");
        REQUIRE(wakes.wait_for(lib, songs_done));
        CHECK(lib.state().item_songs.status == FetchStatus::Failed);
        CHECK(server.requests() == 1);
    }
    SECTION("signing out on the way ends it") {
        server.answer(second + "&limit=100",
                      Answer{.body = std::string{kTracksP1Page2}, .delay = 200ms});
        UserLibrary lib{options, keyring.source(), wakes.callback()};
        (void)lib.fetch_item_songs("/v1/catalog/ca/playlists/pl.a");
        REQUIRE(server.wait_for_requests(2, 5s));
        lib.clear();
        std::this_thread::sleep_for(400ms);
        CHECK(lib.state().item_songs.status == FetchStatus::Idle);
        CHECK_FALSE(lib.state().item_songs.songs);
    }
}

// The answers are read with a parser made for each one (#187): big ones still
// fit, and one over the parser's 4 MiB says so.
TEST_CASE("a big answer is read, and one too big to read says so (#187)", "[library][home]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    const auto padded = [](std::string_view json, std::size_t mib) {
        // Spaces after the document are still the same document.
        return Answer{.body = std::string{json} + std::string(mib * 1024 * 1024, ' ')};
    };
    constexpr std::string_view kTooLarge = "Can't read Apple's answer (the response is too large)";
    const auto home_done = [](const LibraryState& s) {
        return s.home.status == FetchStatus::Ready || s.home.status == FetchStatus::Failed;
    };

    SECTION("a Home page of a few MiB") {
        server.answer(home_path(), padded(kHomeJson, 3));
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
        lib.load_home();
        REQUIRE(wakes.wait_for(lib, home_done));
        REQUIRE(lib.state().home.page);
        CHECK(lib.state().home.page->groups.size() == 1);
    }
    SECTION("a Home page over the limit") {
        server.answer(home_path(), padded(kHomeJson, 4));
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
        lib.load_home();
        REQUIRE(wakes.wait_for(lib, home_done));
        CHECK(lib.state().home.status == FetchStatus::Failed);
        CHECK(lib.state().home.message == kTooLarge);
    }
    SECTION("playlists and songs over the limit") {
        server.answer(playlists_path(), padded(kPlaylistsPage2, 4));
        server.answer(tracks_path("p.1"), padded(kTracksP1Page2, 4));
        UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
        lib.load();
        REQUIRE(wakes.wait_for(lib, playlists_done));
        CHECK(lib.state().status == LibraryStatus::Failed);
        CHECK(lib.state().message == kTooLarge);
        lib.open_playlist("p.1");
        REQUIRE(wakes.wait_for(lib, tracks_done));
        CHECK(lib.state().tracks_status == TracksStatus::Failed);
        CHECK(lib.state().tracks_message == kTooLarge);
    }
}

namespace {

constexpr std::string_view kAlbumsPath = "/v1/me/library/albums?limit=100";
constexpr std::string_view kAlbumsPage1 =
    R"({"data":[{"id":"l.1","type":"library-albums","href":"/v1/me/library/albums/l.1",)"
    R"("attributes":{"name":"First","artistName":"Someone"}}],)"
    R"("next":"/v1/me/library/albums?offset=1"})";
constexpr std::string_view kAlbumsPage2 =
    R"({"data":[{"id":"l.2","type":"library-albums","attributes":{"name":"Second"}}]})";

bool albums_done(const LibraryState& s) {
    return s.albums.status == FetchStatus::Ready || s.albums.status == FetchStatus::Failed;
}

} // namespace

TEST_CASE("the library's albums come with all their pages, once (#607)", "[library][albums]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(std::string{kAlbumsPath}, Answer{.body = std::string{kAlbumsPage1}});
    server.answer("/v1/me/library/albums?offset=1&limit=100",
                  Answer{.body = std::string{kAlbumsPage2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    CHECK(lib.state().albums.status == FetchStatus::Idle);

    lib.load_albums();
    lib.load_albums(); // already on its way
    REQUIRE(wakes.wait_for(lib, albums_done));
    const LibraryState s = lib.state();
    REQUIRE(s.albums.status == FetchStatus::Ready);
    REQUIRE(s.albums.page);
    REQUIRE(s.albums.page->albums.size() == 2);
    CHECK(s.albums.page->albums[0].name == "First");
    CHECK(s.albums.page->albums[0].by == "Someone");
    CHECK(s.albums.page->albums[1].id == "l.2");
    CHECK(server.requests() == 2);
    CHECK(s.status == LibraryStatus::Idle); // the playlists weren't asked for

    lib.load_albums();
    CHECK(server.requests() == 2);

    // Asked for again, and refused: the ones shown stay.
    server.answer(std::string{kAlbumsPath}, Answer{.status = 429, .body = ""});
    lib.refresh_albums();
    CHECK(lib.state().albums.page);
    REQUIRE(wakes.wait_for(lib, albums_done));
    CHECK(lib.state().albums.status == FetchStatus::Failed);
    CHECK(lib.state().albums.message.find("429") != std::string::npos);
    CHECK(lib.state().albums.page);

    lib.clear();
    CHECK(lib.state().albums.status == FetchStatus::Idle);
    CHECK_FALSE(lib.state().albums.page);
}

TEST_CASE("albums that can't be had say why (#607)", "[library][albums]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    SECTION("nobody is signed in") {
        keyring.set_has_tokens(false);
        lib.load_albums();
        REQUIRE(wakes.wait_for(lib, albums_done));
        CHECK(lib.state().albums.status == FetchStatus::Failed);
        CHECK(lib.state().albums.message.find("Sign in") != std::string::npos);
        CHECK(server.requests() == 0);
    }
    SECTION("the sign-in was refused") {
        server.answer(std::string{kAlbumsPath}, Answer{.status = 403, .body = ""});
        lib.load_albums();
        REQUIRE(wakes.wait_for(lib, albums_done));
        CHECK(lib.state().albums.message.find("403") != std::string::npos);
        // The tokens are read again next time.
        server.answer(std::string{kAlbumsPath}, Answer{.body = R"({"data":[]})"});
        lib.refresh_albums();
        REQUIRE(wakes.wait_for(lib, albums_done));
        CHECK(lib.state().albums.status == FetchStatus::Ready);
        REQUIRE(lib.state().albums.page);
        CHECK(lib.state().albums.page->albums.empty());
        CHECK(keyring.reads() == 2);
    }
    SECTION("an answer that isn't one") {
        server.answer(std::string{kAlbumsPath}, Answer{.body = "{bad"});
        lib.load_albums();
        REQUIRE(wakes.wait_for(lib, albums_done));
        CHECK(lib.state().albums.message.starts_with("Can't read Apple's answer"));
    }
    SECTION("a next page somewhere else") {
        server.answer(std::string{kAlbumsPath},
                      Answer{.body = R"({"data":[],"next":"https://evil.example/x"})"});
        lib.load_albums();
        REQUIRE(wakes.wait_for(lib, albums_done));
        CHECK(lib.state().albums.message.find("next link") != std::string::npos);
        CHECK(server.requests() == 1);
    }
}

TEST_CASE("an album's songs can be shown while others play and are queued (#607)",
          "[library][albums]") {
    using am::client::ItemUse;
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/v1/me/library/albums/l.1/tracks?limit=100",
                  Answer{.body = std::string{kTracksP2}});
    server.answer("/v1/me/library/albums/l.2/tracks?limit=100",
                  Answer{.body = std::string{kTracksP1Page2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};

    const std::uint64_t shown = lib.fetch_item_songs("/v1/me/library/albums/l.1", ItemUse::Show);
    const std::uint64_t played = lib.fetch_item_songs("/v1/me/library/albums/l.2", ItemUse::Play);
    REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) {
        return s.shown_songs.status == FetchStatus::Ready &&
               s.item_songs.status == FetchStatus::Ready;
    }));
    const LibraryState s = lib.state();
    CHECK(s.shown_songs.id == shown);
    CHECK(s.item_songs.id == played);
    CHECK(s.queued_songs.status == FetchStatus::Idle);
    REQUIRE(s.shown_songs.songs);
    REQUIRE(s.shown_songs.songs->tracks.size() == 1);
    CHECK(s.shown_songs.songs->tracks[0].title == "Track C");
    REQUIRE(s.item_songs.songs);
    CHECK(s.item_songs.songs->tracks[0].title == "Track B");

    lib.clear();
    CHECK(lib.state().shown_songs.status == FetchStatus::Idle);
    CHECK(lib.fetch_item_songs("/v1/me/library/albums/l.1", ItemUse::Show) == shown + 1);
}

TEST_CASE("save() posts once, takes a 202 and never sends twice (#674)", "[library][save]") {
    using am::net::SaveTo;
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    const am::net::CatalogRef song{.kind = am::net::CatalogKind::Song, .id = "1234"};
    CHECK(lib.save(SaveTo::Library, {.kind = am::net::CatalogKind::Song, .id = "i.1"}) == 0);

    struct Case {
        SaveTo to;
        std::string path;
        Answer answer;
        SongAddStatus status;
        std::string_view message;
    };
    const std::string add = "/v1/me/library?ids[songs]=1234";
    const std::string favorite = "/v1/me/favorites?ids[songs]=1234";
    const Case cases[] = {
        {SaveTo::Library, add, {.status = 202}, SongAddStatus::Added, ""},
        {SaveTo::Favorites, favorite, {.status = 202}, SongAddStatus::Added, ""},
        {SaveTo::Library,
         add,
         {.status = 401},
         SongAddStatus::NotAdded,
         "Apple refused the developer token (401)"},
        {SaveTo::Library,
         add,
         {.status = 403},
         SongAddStatus::NotAdded,
         "Apple didn't allow it (403)"},
        {SaveTo::Favorites,
         favorite,
         {.status = 404},
         SongAddStatus::NotAdded,
         "Apple can't find it (404)"},
        {SaveTo::Favorites,
         favorite,
         {.status = 429},
         SongAddStatus::NotAdded,
         "too many requests (429), wait a moment"},
        {SaveTo::Library, add, {.status = 500}, SongAddStatus::Unknown, ""},
        {SaveTo::Favorites, favorite, {.hang_up = true}, SongAddStatus::Unknown, ""},
    };
    int sent = 0;
    for (const Case& c : cases) {
        INFO(c.path << ' ' << c.answer.status);
        server.answer(c.path, c.answer);
        const std::uint64_t id = lib.save(c.to, song);
        REQUIRE(id != 0);
        ++sent;
        REQUIRE(wakes.wait_for(lib, add_done));
        CHECK(lib.state().add.id == id);
        CHECK(lib.state().add.status == c.status);
        CHECK(lib.state().add.message == c.message);
        CHECK(server.last_request().starts_with("POST " + c.path + " HTTP/1.1\r\n"));
        CHECK(server.last_request().ends_with("\r\n\r\n")); // no body
        std::this_thread::sleep_for(50ms);                  // a retry would come at once
        CHECK(server.requests() == sent);                   // and no list is asked for
    }
    CHECK(keyring.reads() == 3); // again after the 401 and after the 403
}

TEST_CASE("one save or add at a time (#674)", "[library][save]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/v1/me/favorites?ids[albums]=55", Answer{.status = 202, .delay = 200ms});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    const am::net::CatalogRef album{.kind = am::net::CatalogKind::Album, .id = "55"};
    REQUIRE(lib.save(am::net::SaveTo::Favorites, album) != 0);
    CHECK(lib.save(am::net::SaveTo::Library, album) == 0);
    CHECK(lib.add_song("p.1", 1234) == 0);
    REQUIRE(wakes.wait_for(lib, add_done));
    CHECK(lib.state().add.status == SongAddStatus::Added);
    CHECK(server.requests() == 1);
}

TEST_CASE("an album or a playlist added to the library has its list fetched again (#674)",
          "[library][save]") {
    using am::net::CatalogKind;
    using am::net::SaveTo;
    TestServer server;
    REQUIRE(server.ok());
    server.answer(playlists_path(), Answer{.body = std::string{kPlaylistsPage2}});
    server.answer(std::string{kAlbumsPath}, Answer{.body = std::string{kAlbumsPage2}});
    Keyring keyring;
    Wakes wakes;
    UserLibrary lib{options_for(server), keyring.source(), wakes.callback()};
    lib.load();
    REQUIRE(wakes.wait_for(lib, playlists_done));
    lib.load_albums();
    REQUIRE(wakes.wait_for(lib, albums_done));

    SECTION("an album") {
        server.answer("/v1/me/library?ids[albums]=55", Answer{.status = 202});
        server.answer(std::string{kAlbumsPath}, Answer{.body = R"({"data":[]})"});
        REQUIRE(lib.save(SaveTo::Library, {.kind = CatalogKind::Album, .id = "55"}) != 0);
        REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) {
            return s.albums.page && s.albums.page->albums.empty();
        }));
        CHECK(server.requests() == 4);
    }
    SECTION("a playlist") {
        server.answer("/v1/me/library?ids[playlists]=pl.a", Answer{.status = 202});
        server.answer(playlists_path(), Answer{.body = std::string{kBothPlaylists}});
        REQUIRE(lib.save(SaveTo::Library, {.kind = CatalogKind::Playlist, .id = "pl.a"}) != 0);
        REQUIRE(wakes.wait_for(lib, [](const LibraryState& s) { return playlist_count(s) == 2; }));
        CHECK(server.requests() == 4);
    }
    SECTION("a favorite changes neither") {
        server.answer("/v1/me/favorites?ids[albums]=55", Answer{.status = 202});
        REQUIRE(lib.save(SaveTo::Favorites, {.kind = CatalogKind::Album, .id = "55"}) != 0);
        REQUIRE(wakes.wait_for(lib, add_done));
        std::this_thread::sleep_for(100ms);
        CHECK(server.requests() == 3);
    }
}
