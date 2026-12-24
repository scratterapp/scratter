// Tests for am-ui's catalog search (src/client/catalog_search.hpp, issue #128),
// against the local HTTP server in http_test_server.hpp answering with the
// saved responses in tests/data/catalog/. The token comes from a stand-in for
// the keyring, so nothing here needs one.

#include "client/catalog_search.hpp"
#include "net/music_api.hpp"

#include "catalog_samples.hpp"
#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <expected>
#include <functional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::client::CatalogSearch;
using am::client::CatalogSearchOptions;
using am::client::search_status_line;
using am::client::SearchState;
using am::client::SearchStatus;
using am::test::Answer;
using am::test::read_sample;
using am::test::TestServer;

constexpr std::string_view kToken = "test-developer-token";

// The path (with its query) a search for `term` asks the server for.
std::string path_for(std::string_view term) {
    return am::net::catalog_search_request(kToken, "us", term, 25, "").url;
}

// A stand-in keyring: counts its reads, and has a token or not.
class Keyring {
  public:
    am::client::TokenSource source() {
        return [this] {
            using Read = std::expected<std::string, std::string>;
            ++reads_;
            return has_token_ ? Read{std::string{kToken}}
                              : Read{std::unexpect, "No developer token saved"};
        };
    }
    void set_has_token(bool has) { has_token_ = has; }
    [[nodiscard]] int reads() const { return reads_; }

  private:
    std::atomic<int> reads_{0};
    std::atomic<bool> has_token_{true};
};

// Counts the wake calls, and waits for the state to come to something.
class Wakes {
  public:
    CatalogSearch::WakeCallback callback() {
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
    // Waits, a wake at a time, until `done` holds for the search's state.
    [[nodiscard]] bool wait_for(const CatalogSearch& search,
                                const std::function<bool(const SearchState&)>& done,
                                std::chrono::milliseconds timeout = 5s) {
        const auto until = std::chrono::steady_clock::now() + timeout;
        std::unique_lock lock(mutex_);
        for (;;) {
            const int seen = count_;
            lock.unlock();
            if (done(search.state())) {
                return true;
            }
            lock.lock();
            if (!changed_.wait_until(lock, until, [&] { return count_ != seen; })) {
                lock.unlock();
                return done(search.state());
            }
        }
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    int count_ = 0;
};

bool finished(const SearchState& s) {
    return s.status != SearchStatus::Idle && s.status != SearchStatus::Searching;
}

CatalogSearchOptions options_for(const TestServer& server) {
    return CatalogSearchOptions{
        .storefront = "us", .limit = 25, .origin = server.url(""), .now = {}};
}

TEST_CASE("a search shows what the catalog found, and wakes the window", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("hallway light"), Answer{.body = read_sample("search.json")});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    search.search("  hallway light \n");
    const SearchState asked = search.state();
    CHECK(asked.searches == 1);
    CHECK(asked.term == "hallway light"); // spaces dropped
    CHECK(asked.status == SearchStatus::Searching);
    CHECK(search_status_line(asked) ==
          "Searching for \xE2\x80\x9Challway light\xE2\x80\x9D\xE2\x80\xA6");

    REQUIRE(wakes.wait_for(search, finished));
    const SearchState s = search.state();
    REQUIRE(s.status == SearchStatus::Done);
    REQUIRE(s.page);
    CHECK(s.page->search == 1);
    CHECK(s.page->term == "hallway light");
    REQUIRE(s.page->results.songs.size() == 1);
    CHECK(s.page->results.songs[0].title == "Hallway Light");
    CHECK(s.page->results.songs[0].catalog_id != 0);
    CHECK(s.page->results.albums.size() == 2);
    CHECK(search_status_line(s).empty());
    CHECK(wakes.count() >= 1);
    CHECK(server.last_request().find("Authorization: Bearer test-developer-token") !=
          std::string::npos);

    SECTION("the next search reuses the token") {
        search.search("hallway light");
        REQUIRE(wakes.wait_for(
            search, [](const SearchState& n) { return n.searches == 2 && finished(n); }));
        CHECK(search.state().status == SearchStatus::Done);
        CHECK(server.requests() == 2);
        CHECK(keyring.reads() == 1);
    }
}

TEST_CASE("a search with nothing in it is ignored", "[search]") {
    Keyring keyring;
    CatalogSearch search{{}, keyring.source(), {}};
    search.search("");
    search.search(" \t ");
    const SearchState s = search.state();
    CHECK(s.searches == 0);
    CHECK(s.status == SearchStatus::Idle);
    CHECK(search_status_line(s).empty());
    CHECK(keyring.reads() == 0);
}

TEST_CASE("a search that finds nothing says so", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("zzzz"), Answer{.body = read_sample("search-empty.json")});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    search.search("zzzz");
    REQUIRE(wakes.wait_for(search, finished));
    const SearchState s = search.state();
    CHECK(s.status == SearchStatus::Done);
    CHECK(search_status_line(s) == "Nothing found for \xE2\x80\x9Czzzz\xE2\x80\x9D");
}

TEST_CASE("without a token the search says how to save one, and asks again next time", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("rooms"), Answer{.body = read_sample("search.json")});
    Keyring keyring;
    keyring.set_has_token(false);
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    search.search("rooms");
    REQUIRE(wakes.wait_for(search, finished));
    SearchState s = search.state();
    CHECK(s.status == SearchStatus::NoToken);
    CHECK(search_status_line(s) == "No developer token saved");
    CHECK_FALSE(s.page);
    CHECK(server.requests() == 0); // nothing went out without one

    keyring.set_has_token(true); // as after `amapi token import`
    search.search("rooms");
    REQUIRE(wakes.wait_for(search,
                           [](const SearchState& n) { return n.searches == 2 && finished(n); }));
    s = search.state();
    CHECK(s.status == SearchStatus::Done);
    CHECK(keyring.reads() == 2);
}

TEST_CASE("a token Apple refuses is read from the keyring again", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("rooms"), Answer{.status = 401, .body = ""});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    search.search("rooms");
    REQUIRE(wakes.wait_for(search, finished));
    const SearchState s = search.state();
    CHECK(s.status == SearchStatus::NoToken);
    CHECK(s.message.find("401") != std::string::npos);

    server.answer(path_for("rooms"), Answer{.body = read_sample("search.json")});
    search.search("rooms");
    REQUIRE(wakes.wait_for(search,
                           [](const SearchState& n) { return n.searches == 2 && finished(n); }));
    CHECK(search.state().status == SearchStatus::Done);
    CHECK(keyring.reads() == 2);
}

TEST_CASE("a search fails with a line that says why", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    SECTION("an answer that isn't a search response") {
        server.answer(path_for("rooms"), Answer{.body = "{\"data\": ["});
        search.search("rooms");
        REQUIRE(wakes.wait_for(search, finished));
        CHECK(search.state().status == SearchStatus::Failed);
        CHECK(search.state().message.starts_with("Can't read Apple's answer"));
    }
    SECTION("too many searches") {
        server.answer(path_for("rooms"), Answer{.status = 429, .body = ""});
        search.search("rooms");
        REQUIRE(wakes.wait_for(search, finished));
        CHECK(search.state().status == SearchStatus::Failed);
        CHECK(search.state().message.find("429") != std::string::npos);
    }
    SECTION("another HTTP status") {
        search.search("not answered"); // the server says 404
        REQUIRE(wakes.wait_for(search, finished));
        CHECK(search.state().status == SearchStatus::Failed);
        CHECK(search.state().message == "Apple answered HTTP 404");
    }
    CHECK_FALSE(search.state().page);
}

TEST_CASE("an answer too big for the search's parser fails cleanly", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    // Good JSON, just over 1 MiB of it.
    std::string huge = read_sample("search.json");
    huge.append(std::size_t{1024} * 1024, ' ');
    server.answer(path_for("rooms"), Answer{.body = huge});
    server.answer(path_for("hallway light"), Answer{.body = read_sample("search.json")});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    search.search("rooms");
    REQUIRE(wakes.wait_for(search, finished));
    const SearchState s = search.state();
    CHECK(s.status == SearchStatus::Failed);
    CHECK(s.message == "Can't read Apple's answer (the response is too large)");
    CHECK_FALSE(s.page);

    // The next search works as before.
    search.search("hallway light");
    REQUIRE(wakes.wait_for(search,
                           [](const SearchState& n) { return n.searches == 2 && finished(n); }));
    CHECK(search.state().status == SearchStatus::Done);
}

TEST_CASE("a search with no server to answer it fails", "[search]") {
    std::string origin;
    {
        const TestServer gone;
        REQUIRE(gone.ok());
        origin = gone.url("");
    } // closed: nothing listens there now
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{{.storefront = "us", .limit = 25, .origin = origin, .now = {}},
                         keyring.source(),
                         wakes.callback()};
    search.search("rooms");
    REQUIRE(wakes.wait_for(search, finished));
    CHECK(search.state().status == SearchStatus::Failed);
    CHECK(search.state().message.starts_with("No answer from Apple"));
}

TEST_CASE("a newer search wins over a slow one before it", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("slow"),
                  Answer{.body = read_sample("search-empty.json"), .delay = 400ms});
    server.answer(path_for("fast"), Answer{.body = read_sample("search.json")});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    search.search("slow");
    REQUIRE(server.wait_for_requests(1, 5s));
    search.search("fast");
    REQUIRE(wakes.wait_for(search,
                           [](const SearchState& n) { return n.searches == 2 && finished(n); }));
    // Past the slow one's answer: it must not replace the newer page.
    std::this_thread::sleep_for(600ms);
    const SearchState s = search.state();
    CHECK(s.term == "fast");
    CHECK(s.status == SearchStatus::Done);
    REQUIRE(s.page);
    CHECK(s.page->search == 2);
    CHECK(s.page->term == "fast");
    CHECK(s.page->results.songs.size() == 1);
}

TEST_CASE("a page outlives the search that made it", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("rooms"), Answer{.body = read_sample("search.json")});
    Keyring keyring;
    Wakes wakes;
    std::shared_ptr<const am::client::SearchPage> page;
    {
        CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
        search.search("rooms");
        REQUIRE(wakes.wait_for(search, finished));
        page = search.state().page;
    }
    REQUIRE(page);
    CHECK(page->results.songs[0].title == "Hallway Light");
}

TEST_CASE("closing with a search out doesn't wait for its answer", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("rooms"), Answer{.body = read_sample("search.json"), .delay = 3s});
    Keyring keyring;
    Wakes wakes;
    const auto start = std::chrono::steady_clock::now();
    {
        CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
        search.search("rooms");
        REQUIRE(server.wait_for_requests(1, 5s));
    }
    CHECK(std::chrono::steady_clock::now() - start < 2s);
}

// ---- Song-name lookups for the queue (#379) ---------------------------------

std::string songs_path(std::span<const std::uint64_t> ids) {
    return am::net::catalog_songs_request(kToken, "us", ids, "").url;
}

// A /songs?ids= answer naming each of `ids` "Song <id>".
std::string songs_body(std::span<const std::uint64_t> ids) {
    std::string body = "{\"data\":[";
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::string id = std::to_string(ids[i]);
        body += (i == 0 ? "" : ",");
        body.append("{\"id\":\"").append(id).append("\",\"type\":\"songs\",");
        body.append("\"attributes\":{\"name\":\"Song ").append(id);
        body.append("\",\"artistName\":\"Band\",\"durationInMillis\":1000}}");
    }
    return body + "]}";
}

std::vector<std::uint64_t> ids_from(std::uint64_t first, std::size_t count) {
    std::vector<std::uint64_t> ids(count);
    for (std::size_t i = 0; i < count; ++i) {
        ids[i] = first + i;
    }
    return ids;
}

// Collects lookups as they arrive, until `count` ids have answered.
std::vector<am::client::LookedUpSong> wait_for_lookups(CatalogSearch& search, std::size_t count) {
    std::vector<am::client::LookedUpSong> got;
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (got.size() < count && std::chrono::steady_clock::now() < until) {
        for (auto& one : search.take_lookups()) {
            got.push_back(std::move(one));
        }
        std::this_thread::sleep_for(5ms);
    }
    return got;
}

TEST_CASE("350 unknown ids are looked up in two requests, each id once", "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids = ids_from(1'000'000, 350);
    const std::span<const std::uint64_t> all{ids};
    server.answer(songs_path(all.first(300)), Answer{.body = songs_body(all.first(300))});
    server.answer(songs_path(all.subspan(300)), Answer{.body = songs_body(all.subspan(300))});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    search.lookup_songs(ids);
    search.lookup_songs(ids); // the same ids again: nothing new to ask
    const auto got = wait_for_lookups(search, 350);
    REQUIRE(got.size() == 350);
    CHECK(server.requests() == 2);
    for (const auto& song : got) {
        CHECK(song.found);
        CHECK(song.title == "Song " + std::to_string(song.catalog_id));
        CHECK(song.artist == "Band");
        CHECK(song.duration_micros == 1'000'000);
    }
    CHECK(wakes.count() >= 1);

    // Answered ids are never asked again.
    search.lookup_songs(all.first(10));
    std::this_thread::sleep_for(100ms);
    CHECK(server.requests() == 2);
    CHECK(search.take_lookups().empty());
    CHECK(keyring.reads() == 1);
}

TEST_CASE("a song one store doesn't have is asked for again in the next (#199)",
          "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids = ids_from(1'000'000, 2);
    const std::span<const std::uint64_t> all{ids};
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    const auto in_canada = [](std::span<const std::uint64_t> wanted) {
        return am::net::catalog_songs_request(kToken, "ca", wanted, "").url;
    };

    SECTION("answered before the store changed") {
        server.answer(songs_path(all), Answer{.body = songs_body(all.first(1))});
        server.answer(in_canada(all.subspan(1)), Answer{.body = songs_body(all.subspan(1))});
        search.lookup_songs(ids);
        REQUIRE(wait_for_lookups(search, 2).size() == 2);

        search.set_storefront("us"); // the one asked already: nothing changes
        CHECK(search.store_changes() == 0);
        search.lookup_songs(ids);
        std::this_thread::sleep_for(50ms);
        CHECK(server.requests() == 1);

        search.set_storefront("ca");
        CHECK(search.store_changes() == 1);
        search.lookup_songs(ids); // only the one not found goes out
        const auto got = wait_for_lookups(search, 1);
        REQUIRE(got.size() == 1);
        CHECK(got[0].catalog_id == ids[1]);
        CHECK(got[0].found);
    }
    SECTION("answered, but not taken yet") {
        server.answer(songs_path(all), Answer{.body = songs_body(all.first(1))});
        search.lookup_songs(ids);
        REQUIRE(wakes.wait_for(search, [&](const auto&) { return wakes.count() > 0; }));
        search.set_storefront("ca");
        const auto got = search.take_lookups();
        REQUIRE(got.size() == 1); // the one with a name
        CHECK(got[0].catalog_id == ids[0]);
    }
    SECTION("answered after the store changed") {
        server.answer(songs_path(all), Answer{.body = songs_body(all.first(1)), .delay = 200ms});
        server.answer(in_canada(all.subspan(1)), Answer{.body = songs_body(all.subspan(1))});
        search.lookup_songs(ids);
        REQUIRE(server.wait_for_requests(1, 5s));
        search.set_storefront("ca");
        // As the queue does each frame while a name is missing.
        std::vector<am::client::LookedUpSong> got;
        for (int i = 0; i < 500 && got.size() < 2; ++i) {
            search.lookup_songs(ids);
            for (auto& one : search.take_lookups()) {
                got.push_back(std::move(one));
            }
            std::this_thread::sleep_for(10ms);
        }
        REQUIRE(got.size() == 2);
        CHECK(got[0].found);
        CHECK(got[1].found);
        CHECK(got[1].catalog_id == ids[1]);
        CHECK(server.requests() == 2);
    }
}

TEST_CASE("the biggest lookup's answer fits the parser", "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids = ids_from(1'000'000, 300);
    // 3 KB of attributes nobody reads on each song: about 930 KB in all.
    std::string body = songs_body(ids);
    const std::string extra = ",\"unread\":\"" + std::string(3000, 'x') + "\"}}";
    for (std::size_t at = body.find("}}"); at != std::string::npos;
         at = body.find("}}", at + extra.size())) {
        body.replace(at, 2, extra);
    }
    REQUIRE(body.size() > std::size_t{900} * 1000);
    REQUIRE(body.size() < std::size_t{1024} * 1024);
    server.answer(songs_path(ids), Answer{.body = body});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    search.lookup_songs(ids);
    const auto got = wait_for_lookups(search, 300);
    REQUIRE(got.size() == 300);
    for (const auto& song : got) {
        CHECK(song.found);
    }
}

TEST_CASE("ids the catalog doesn't return come back not found", "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids{11, 22, 33};
    const std::vector<std::uint64_t> returned{22};
    server.answer(songs_path(ids), Answer{.body = songs_body(returned)});
    Keyring keyring;
    CatalogSearch search{options_for(server), keyring.source(), {}};

    search.lookup_songs(ids);
    const auto got = wait_for_lookups(search, 3);
    REQUIRE(got.size() == 3);
    for (const auto& song : got) {
        CHECK(song.found == (song.catalog_id == 22));
    }
}

// A clock the tests move by hand, so the retries' waits cost no time.
class TestClock {
  public:
    am::client::CatalogSearchOptions options(const TestServer& server) {
        auto options = options_for(server);
        options.now = [this] {
            return std::chrono::steady_clock::time_point{} + std::chrono::seconds{seconds_.load()};
        };
        return options;
    }
    void advance(std::chrono::seconds by) { seconds_ += by.count(); }

  private:
    std::atomic<std::int64_t> seconds_{1000};
};

// Waits for the server to have had `count` requests.
bool wait_for_requests(const TestServer& server, int count) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (server.requests() < count && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(5ms);
    }
    if (server.requests() != count) {
        return false;
    }
    // The server counts a request before the client has the answer and notes
    // when to retry: give it a moment, so a clock moved next is moved after.
    std::this_thread::sleep_for(100ms);
    return server.requests() == count;
}

TEST_CASE("a lookup that failed for a lasting reason isn't retried and counts as not found",
          "[search][lookup]") {
    for (const int status : {400, 403, 404}) {
        CAPTURE(status);
        TestServer server;
        REQUIRE(server.ok());
        const std::vector<std::uint64_t> ids{5, 6};
        server.answer(songs_path(ids), Answer{.status = status, .body = ""});
        Keyring keyring;
        TestClock clock;
        CatalogSearch search{clock.options(server), keyring.source(), {}};

        for (int frame = 0; frame < 5; ++frame) {
            search.lookup_songs(ids);
        }
        const auto got = wait_for_lookups(search, 2);
        REQUIRE(got.size() == 2);
        CHECK_FALSE(got[0].found);
        CHECK_FALSE(got[1].found);
        clock.advance(10min);
        for (int frame = 0; frame < 5; ++frame) {
            search.lookup_songs(ids);
            std::this_thread::sleep_for(10ms);
        }
        CHECK(server.requests() == 1);
        CHECK(search.take_lookups().empty());
    }
}

TEST_CASE("a lookup that failed for a reason that may pass is asked again after a wait",
          "[search][lookup]") {
    // 429 and 5xx: Apple's side; 401: the token, read again before the retry.
    for (const int status : {429, 500, 503, 401}) {
        CAPTURE(status);
        TestServer server;
        REQUIRE(server.ok());
        const std::vector<std::uint64_t> ids{5, 6};
        server.answer(songs_path(ids), Answer{.status = status, .body = ""});
        Keyring keyring;
        TestClock clock;
        CatalogSearch search{clock.options(server), keyring.source(), {}};

        search.lookup_songs(ids);
        REQUIRE(wait_for_requests(server, 1));
        // Nothing is answered while it waits, and asking again changes nothing.
        clock.advance(1s);
        for (int frame = 0; frame < 5; ++frame) {
            search.lookup_songs(ids);
            std::this_thread::sleep_for(30ms);
        }
        CHECK(server.requests() == 1);
        CHECK(search.take_lookups().empty());

        server.answer(songs_path(ids), Answer{.body = songs_body(ids)});
        clock.advance(1s); // two seconds since the failure
        const auto got = wait_for_lookups(search, 2);
        REQUIRE(got.size() == 2);
        CHECK(got[0].found);
        CHECK(got[1].found);
        CHECK(server.requests() == 2);
        CHECK(keyring.reads() == (status == 401 ? 2 : 1));
    }
}

TEST_CASE("the wait doubles from 2 s to a cap of 60 s, and the retries go on", "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids{5};
    server.answer(songs_path(ids), Answer{.status = 503, .body = ""});
    Keyring keyring;
    TestClock clock;
    CatalogSearch search{clock.options(server), keyring.source(), {}};
    search.lookup_songs(ids);
    REQUIRE(wait_for_requests(server, 1));

    int requests = 1;
    for (const int wait : {2, 4, 8, 16, 32, 60, 60, 60}) {
        CAPTURE(wait);
        clock.advance(std::chrono::seconds{wait - 1});
        std::this_thread::sleep_for(250ms);
        CHECK(server.requests() == requests); // not yet
        clock.advance(1s);
        ++requests;
        REQUIRE(wait_for_requests(server, requests));
    }
    CHECK(search.take_lookups().empty());
}

TEST_CASE("with no answer at all a lookup waits and reports nothing", "[search][lookup]") {
    std::string origin;
    {
        const TestServer gone;
        REQUIRE(gone.ok());
        origin = gone.url("");
    }
    Keyring keyring;
    auto options =
        CatalogSearchOptions{.storefront = "us", .limit = 25, .origin = origin, .now = {}};
    options.now = [] { return std::chrono::steady_clock::time_point{} + std::chrono::hours{1}; };
    CatalogSearch search{options, keyring.source(), {}};
    const std::vector<std::uint64_t> ids{5, 6};
    search.lookup_songs(ids);
    std::this_thread::sleep_for(300ms);
    CHECK(search.take_lookups().empty());
    search.lookup_songs(ids);
    CHECK(search.take_lookups().empty());
}

TEST_CASE("only the ids of a failed request wait; the rest are answered", "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids = ids_from(7'000'000, 350);
    const std::span<const std::uint64_t> all{ids};
    server.answer(songs_path(all.first(300)), Answer{.status = 500, .body = ""});
    server.answer(songs_path(all.subspan(300)), Answer{.body = songs_body(all.subspan(300))});
    Keyring keyring;
    TestClock clock;
    CatalogSearch search{clock.options(server), keyring.source(), {}};
    search.lookup_songs(ids);
    const auto got = wait_for_lookups(search, 50);
    REQUIRE(got.size() == 50);
    for (const auto& song : got) {
        CHECK(song.found);
    }
    CHECK(server.requests() == 2);
    std::this_thread::sleep_for(100ms); // the failed batch's retry is noted by now
    server.answer(songs_path(all.first(300)), Answer{.body = songs_body(all.first(300))});
    clock.advance(2s);
    CHECK(wait_for_lookups(search, 300).size() == 300);
}

TEST_CASE("with no token every lookup comes back not found, once", "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    keyring.set_has_token(false);
    CatalogSearch search{options_for(server), keyring.source(), {}};
    const std::vector<std::uint64_t> ids{1, 2, 3};
    search.lookup_songs(ids);
    const auto got = wait_for_lookups(search, 3);
    REQUIRE(got.size() == 3);
    CHECK_FALSE(got[0].found);
    CHECK(server.requests() == 0);
}

TEST_CASE("the newest call's ids are sent first", "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids = ids_from(5'000'000, 600);
    const std::span<const std::uint64_t> all{ids};
    // The rows on screen are the last ones; they're asked for last, so first.
    std::vector<std::uint64_t> screen(all.end() - 3, all.end());
    std::vector<std::uint64_t> first_batch = screen;
    for (std::size_t i = 0; first_batch.size() < 300; ++i) {
        first_batch.push_back(ids[i]);
    }
    // The other batch gets a 404, and gets it first: the answers' order doesn't matter.
    server.answer(songs_path(first_batch),
                  Answer{.body = songs_body(first_batch), .delay = std::chrono::milliseconds{100}});
    // Hold the keyring so both calls land before the first batch is taken.
    std::mutex gate;
    gate.lock();
    CatalogSearch search{options_for(server),
                         [&] -> std::expected<std::string, std::string> {
                             const std::scoped_lock wait(gate);
                             return std::string{kToken};
                         },
                         {}};
    search.lookup_songs(ids);
    search.lookup_songs(screen);
    gate.unlock();
    const auto got = wait_for_lookups(search, 600);
    REQUIRE(got.size() == 600);
    std::set<std::uint64_t> found;
    for (const auto& song : got) {
        if (song.found) {
            found.insert(song.catalog_id);
        }
    }
    CHECK(found.size() == 300);
    for (const std::uint64_t id : screen) {
        CHECK(found.contains(id));
    }
}

// A locked keyring's unlock prompt can wait as long as the person takes.
// Closing the window meanwhile mustn't freeze it: the search thread is let
// go, ends once the keyring answers, and calls nothing back.
TEST_CASE("closing during a keyring read doesn't wait for the keyring", "[search]") {
    struct Prompt {
        std::mutex mutex;
        std::condition_variable cv;
        bool reading = false;
        bool answered = false;
    };
    auto prompt = std::make_shared<Prompt>();
    auto source = [prompt] -> std::expected<std::string, std::string> {
        std::unique_lock lock(prompt->mutex);
        prompt->reading = true;
        prompt->cv.notify_all();
        prompt->cv.wait(lock, [&] { return prompt->answered; });
        return std::string{kToken};
    };
    Wakes wakes;
    const auto start = std::chrono::steady_clock::now();
    {
        CatalogSearch search{{}, source, wakes.callback()};
        search.search("rooms");
        std::unique_lock lock(prompt->mutex);
        REQUIRE(prompt->cv.wait_for(lock, 5s, [&] { return prompt->reading; }));
        CHECK(CatalogSearch::token_reads_under_way());
    }
    CHECK(std::chrono::steady_clock::now() - start < 2s);
    const int wakes_before = wakes.count();

    // The keyring answers after the window has gone: the thread ends by
    // itself, without a wake, and the count goes back to none.
    {
        const std::scoped_lock lock(prompt->mutex);
        prompt->answered = true;
    }
    prompt->cv.notify_all();
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (CatalogSearch::token_reads_under_way() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK_FALSE(CatalogSearch::token_reads_under_way());
    CHECK(wakes.count() == wakes_before);
}

} // namespace

TEST_CASE("a search goes to the store named, and to the usual one without it (#199)", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    const auto store_after = [&](std::string_view storefront) {
        search.set_storefront(storefront);
        search.search("hallway light");
        CHECK(wakes.wait_for(search, finished));
        const std::string request = server.last_request();
        constexpr std::string_view kBefore = "GET /v1/catalog/";
        return request.starts_with(kBefore) ? request.substr(kBefore.size(), 3) : request;
    };
    CHECK(store_after("ca") == "ca/");
    CHECK(store_after("") == "us/");
    CHECK(store_after("gb") == "gb/");
    CHECK(store_after("../") == "us/");

    // Song names too.
    search.set_storefront("ca");
    const int before = server.requests();
    search.lookup_songs(std::array<std::uint64_t, 1>{1234});
    REQUIRE(server.wait_for_requests(before + 1, 5s));
    CHECK(server.last_request().starts_with("GET /v1/catalog/ca/songs?ids=1234 "));
}
