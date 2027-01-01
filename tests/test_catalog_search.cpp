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
#include <semaphore>
#include <stop_token>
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

std::string path_for(std::string_view term) {
    return am::net::catalog_search_request(kToken, "us", term, 25, "").url;
}

class Keyring {
  public:
    am::client::TokenSource source() {
        return [this](const std::stop_token&) {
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
    CHECK(asked.term == "hallway light");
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
    CHECK(server.requests() == 0);

    keyring.set_has_token(true);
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
        search.search("not answered");
        REQUIRE(wakes.wait_for(search, finished));
        CHECK(search.state().status == SearchStatus::Failed);
        CHECK(search.state().message == "Apple answered HTTP 404");
    }
    CHECK_FALSE(search.state().page);
}

TEST_CASE("an answer too big for the search's parser fails cleanly", "[search]") {
    TestServer server;
    REQUIRE(server.ok());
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
    }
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
    std::this_thread::sleep_for(600ms);
    const SearchState s = search.state();
    CHECK(s.term == "fast");
    CHECK(s.status == SearchStatus::Done);
    REQUIRE(s.page);
    CHECK(s.page->search == 2);
    CHECK(s.page->term == "fast");
    CHECK(s.page->results.songs.size() == 1);
}

namespace {

std::string artist_path(std::uint64_t id) {
    return am::net::catalog_artist_request(kToken, "us", id, "").url;
}

std::string artist_named(std::string_view name) {
    return R"({"data":[{"id":"5","type":"artists","attributes":{"name":")" + std::string{name} +
           R"("}}]})";
}

// Waits for the artist opened last to be done or to fail.
am::client::ArtistState wait_for_artist(Wakes& wakes, const CatalogSearch& search) {
    CHECK(wakes.wait_for(search, [&](const SearchState&) {
        return search.artist().status != SearchStatus::Searching;
    }));
    return search.artist();
}

} // namespace

TEST_CASE("an artist's page is fetched with the developer token", "[search][artist]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(artist_path(1000000001), Answer{.body = read_sample("artist.json")});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    CHECK(search.artist().status == SearchStatus::Idle);

    search.open_artist(1000000001, "The Sample");
    CHECK(search.artist().status == SearchStatus::Searching);
    CHECK(search.artist().name == "The Sample");
    const auto artist = wait_for_artist(wakes, search);
    REQUIRE(artist.status == SearchStatus::Done);
    REQUIRE(artist.page);
    CHECK(artist.page->page.artist.name == "The Sample Quartet");
    CHECK(artist.page->page.top_songs.size() == 2);
    CHECK(artist.page->page.albums.size() == 2);
    CHECK(search.state().status == SearchStatus::Idle); // the search isn't touched
    CHECK(server.last_request().find("Music-User-Token") == std::string::npos);
}

TEST_CASE("the artist opened last wins over a slow one before", "[search][artist]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(artist_path(1), Answer{.body = artist_named("Slow"), .delay = 400ms});
    server.answer(artist_path(2), Answer{.body = artist_named("Fast")});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    search.open_artist(1, "Slow");
    REQUIRE(server.wait_for_requests(1, 5s));
    search.open_artist(2, "Fast");
    REQUIRE(wait_for_artist(wakes, search).status == SearchStatus::Done);
    std::this_thread::sleep_for(600ms);
    const auto artist = search.artist();
    CHECK(artist.id == 2);
    REQUIRE(artist.page);
    CHECK(artist.page->page.artist.name == "Fast");
}

TEST_CASE("an artist and a search under way don't call each other off", "[search][artist]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("rooms"), Answer{.body = read_sample("search.json"), .delay = 200ms});
    server.answer(artist_path(5), Answer{.body = artist_named("Five"), .delay = 200ms});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    search.search("rooms");
    search.open_artist(5, "Five");
    CHECK(wait_for_artist(wakes, search).status == SearchStatus::Done);
    REQUIRE(wakes.wait_for(search, finished));
    CHECK(search.state().status == SearchStatus::Done);
}

TEST_CASE("an artist that can't be had says why, and can be asked for again", "[search][artist]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};

    SECTION("no token") {
        keyring.set_has_token(false);
        search.open_artist(5, "Five");
        const auto artist = wait_for_artist(wakes, search);
        CHECK(artist.status == SearchStatus::NoToken);
        CHECK(artist.message == "No developer token saved");
        CHECK(server.requests() == 0);
        keyring.set_has_token(true);
    }
    SECTION("a token Apple refuses") {
        server.answer(artist_path(5), Answer{.status = 401, .body = ""});
        search.open_artist(5, "Five");
        CHECK(wait_for_artist(wakes, search).status == SearchStatus::NoToken);
        CHECK(keyring.reads() == 1);
    }
    SECTION("not in this store") {
        search.open_artist(5, "Five");
        const auto artist = wait_for_artist(wakes, search);
        CHECK(artist.status == SearchStatus::Failed);
        CHECK(artist.message == "Apple answered HTTP 404");
    }
    SECTION("an answer that isn't an artist") {
        server.answer(artist_path(5), Answer{.body = R"({"data":[]})"});
        search.open_artist(5, "Five");
        const auto artist = wait_for_artist(wakes, search);
        CHECK(artist.status == SearchStatus::Failed);
        CHECK(artist.message.starts_with("Can't read Apple's answer"));
    }
    CHECK_FALSE(search.artist().page);
    server.answer(artist_path(5), Answer{.body = artist_named("Five")});
    search.open_artist(5, "Five");
    CHECK(wait_for_artist(wakes, search).status == SearchStatus::Done);
}

namespace {

std::string parent_path(std::uint64_t song, am::net::SongParent parent) {
    return am::net::catalog_song_parent_request(kToken, "us", song, parent, "").url;
}

std::optional<am::client::FoundParent> wait_for_parent(Wakes& wakes, CatalogSearch& search) {
    std::optional<am::client::FoundParent> found;
    CHECK(wakes.wait_for(search, [&](const SearchState&) {
        found = search.take_parent();
        return found.has_value();
    }));
    return found;
}

} // namespace

TEST_CASE("a song's artist and album can be looked up (#726)", "[search][parent]") {
    using am::net::SongParent;
    TestServer server;
    REQUIRE(server.ok());
    server.answer(parent_path(7, SongParent::Artist), Answer{.body = artist_named("Five")});
    server.answer(parent_path(7, SongParent::Album),
                  Answer{.body = R"({"data":[{"id":"55","type":"albums",)"
                                 R"("href":"/v1/catalog/us/albums/55","attributes":)"
                                 R"({"name":"Graph","artistName":"Five"}}]})"});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    CHECK_FALSE(search.take_parent());
    search.find_parent(0, SongParent::Artist); // no song: nothing to look up
    CHECK(server.requests() == 0);

    SECTION("the artist") {
        search.find_parent(7, SongParent::Artist);
        const auto found = wait_for_parent(wakes, search);
        REQUIRE(found);
        CHECK(found->problem.empty());
        CHECK(found->kind == SongParent::Artist);
        CHECK(found->artist_id == 5);
        CHECK(found->name == "Five");
        CHECK_FALSE(search.take_parent()); // told once
    }
    SECTION("the album") {
        search.find_parent(7, SongParent::Album);
        const auto found = wait_for_parent(wakes, search);
        REQUIRE(found);
        CHECK(found->problem.empty());
        CHECK(found->kind == SongParent::Album);
        CHECK(found->id == "55");
        CHECK(found->name == "Graph");
        CHECK(found->by == "Five");
        CHECK(found->href == "/v1/catalog/us/albums/55");
    }
    SECTION("only the one asked for last") {
        server.answer(parent_path(8, SongParent::Artist),
                      Answer{.body = artist_named("Slow"), .delay = 300ms});
        search.find_parent(8, SongParent::Artist);
        REQUIRE(server.wait_for_requests(1, 5s));
        search.find_parent(7, SongParent::Artist);
        const auto found = wait_for_parent(wakes, search);
        REQUIRE(found);
        CHECK(found->name == "Five");
        std::this_thread::sleep_for(500ms);
        CHECK_FALSE(search.take_parent());
    }
    SECTION("not once it's forgotten") {
        server.answer(parent_path(8, SongParent::Artist),
                      Answer{.body = artist_named("Slow"), .delay = 200ms});
        search.find_parent(8, SongParent::Artist);
        REQUIRE(server.wait_for_requests(1, 5s));
        search.forget_parent();
        std::this_thread::sleep_for(400ms);
        CHECK_FALSE(search.take_parent());
    }
}

TEST_CASE("a song's artist or album that can't be had says why (#726)", "[search][parent]") {
    using am::net::SongParent;
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    SECTION("no token") {
        keyring.set_has_token(false);
        search.find_parent(7, SongParent::Album);
        const auto found = wait_for_parent(wakes, search);
        REQUIRE(found);
        CHECK(found->kind == SongParent::Album);
        CHECK(found->problem == "No developer token saved");
        CHECK(server.requests() == 0);
    }
    SECTION("a token Apple refuses is read again the next time") {
        server.answer(parent_path(7, SongParent::Artist), Answer{.status = 401, .body = ""});
        search.find_parent(7, SongParent::Artist);
        const auto found = wait_for_parent(wakes, search);
        REQUIRE(found);
        CHECK_FALSE(found->problem.empty());
        CHECK(keyring.reads() == 1);
        search.find_parent(7, SongParent::Artist);
        CHECK(wait_for_parent(wakes, search));
        CHECK(keyring.reads() == 2);
    }
    SECTION("not in this store") {
        search.find_parent(7, SongParent::Artist);
        const auto found = wait_for_parent(wakes, search);
        REQUIRE(found);
        CHECK(found->problem == "Apple answered HTTP 404");
    }
    SECTION("an artist without a usable id") {
        for (const std::string_view id : {"0", "r.abc", "99999999999999999999999"}) {
            server.answer(parent_path(7, SongParent::Artist),
                          Answer{.body = R"({"data":[{"id":")" + std::string{id} +
                                         R"(","type":"artists","attributes":{"name":"Five"}}]})"});
            search.find_parent(7, SongParent::Artist);
            const auto found = wait_for_parent(wakes, search);
            REQUIRE(found);
            CHECK(found->problem.starts_with("Can't read Apple's answer")); // it reads no such id
        }
    }
    SECTION("an empty answer") {
        for (const SongParent parent : {SongParent::Artist, SongParent::Album}) {
            server.answer(parent_path(7, parent), Answer{.body = R"({"data":[]})"});
            search.find_parent(7, parent);
            const auto found = wait_for_parent(wakes, search);
            REQUIRE(found);
            CHECK(found->problem.starts_with("Can't read Apple's answer"));
        }
    }
}

TEST_CASE("a search that only finds artists found something", "[search][artist]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(path_for("five"),
                  Answer{.body = R"({"results":{"artists":{"data":[{"id":"5"}]}}})"});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    search.search("five");
    REQUIRE(wakes.wait_for(search, finished));
    CHECK(search_status_line(search.state()).empty());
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

std::string songs_path(std::span<const std::uint64_t> ids) {
    return am::net::catalog_songs_request(kToken, "us", ids, "").url;
}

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
    search.lookup_songs(ids);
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

        search.set_storefront("us");
        CHECK(search.store_changes() == 0);
        search.lookup_songs(ids);
        std::this_thread::sleep_for(50ms);
        CHECK(server.requests() == 1);

        search.set_storefront("ca");
        CHECK(search.store_changes() == 1);
        search.lookup_songs(ids);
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
        REQUIRE(got.size() == 1);
        CHECK(got[0].catalog_id == ids[0]);
    }
    SECTION("answered after the store changed") {
        server.answer(songs_path(all), Answer{.body = songs_body(all.first(1)), .delay = 200ms});
        server.answer(in_canada(all.subspan(1)), Answer{.body = songs_body(all.subspan(1))});
        search.lookup_songs(ids);
        REQUIRE(server.wait_for_requests(1, 5s));
        search.set_storefront("ca");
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

bool wait_for_requests(const TestServer& server, int count) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (server.requests() < count && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(5ms);
    }
    if (server.requests() != count) {
        return false;
    }
    // The server counts a request before the client has noted when to retry; wait, so the clock
    // moves after that.
    std::this_thread::sleep_for(100ms);
    return server.requests() == count;
}

// The charts once they're here or didn't come, or what there is after 5 s.
am::client::Charts wait_for_charts(const CatalogSearch& search) {
    for (int i = 0; i < 500; ++i) {
        const am::client::Charts charts = search.charts();
        if (charts.page || charts.failed) {
            return charts;
        }
        std::this_thread::sleep_for(10ms);
    }
    return search.charts();
}

std::string charts_path(std::string_view storefront) {
    return am::net::catalog_charts_request(kToken, storefront, 10, "").url;
}

TEST_CASE("the charts are fetched once, and again when they're old (#681)", "[search][charts]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(charts_path("us"), Answer{.body = read_sample("charts.json")});
    Keyring keyring;
    Wakes wakes;
    TestClock clock;
    CatalogSearch search{clock.options(server), keyring.source(), wakes.callback()};
    CHECK_FALSE(search.charts().page);

    search.load_charts();
    search.load_charts();
    const am::client::Charts charts = wait_for_charts(search);
    REQUIRE(charts.page);
    CHECK(charts.page->results.songs.size() == 2);
    CHECK(charts.page->results.albums.size() == 1);
    CHECK(charts.page->search == am::client::kFirstCharts);
    CHECK(search.state().status == SearchStatus::Idle); // nothing was searched for

    clock.advance(5h);
    search.load_charts();
    search.search("nothing"); // answered 404, after anything asked for before it
    REQUIRE(wakes.wait_for(search, finished));
    CHECK(server.requests() == 2);

    clock.advance(2h);
    search.load_charts();
    REQUIRE(server.wait_for_requests(3, 5s));
    CHECK(search.charts().page); // the old ones meanwhile
    for (int i = 0; i < 500 && search.charts().page == charts.page; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(search.charts().page != charts.page);
    CHECK(search.charts().page->search == am::client::kFirstCharts + 1);
}

TEST_CASE("charts that didn't come are asked for again after a minute", "[search][charts]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    Wakes wakes;
    TestClock clock;
    bool asks = true;
    SECTION("Apple's trouble") { server.answer(charts_path("us"), Answer{.status = 500}); }
    SECTION("a token it refuses") { server.answer(charts_path("us"), Answer{.status = 401}); }
    SECTION("not what was asked for") {
        server.answer(charts_path("us"), Answer{.body = R"({"data":[]})"});
    }
    SECTION("no token") {
        keyring.set_has_token(false);
        asks = false;
    }
    CatalogSearch search{clock.options(server), keyring.source(), wakes.callback()};
    search.load_charts();
    CHECK(wait_for_charts(search).failed);
    CHECK_FALSE(search.charts().page);
    CHECK(server.requests() == (asks ? 1 : 0));

    keyring.set_has_token(true);
    server.answer(charts_path("us"), Answer{.body = read_sample("charts.json")});
    clock.advance(59s);
    search.load_charts();
    CHECK(search.charts().failed);
    clock.advance(2s);
    search.load_charts();
    for (int i = 0; i < 500 && !search.charts().page; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(search.charts().page);
    CHECK_FALSE(search.charts().failed);
    CHECK(server.requests() == (asks ? 2 : 1));
}

TEST_CASE("another store has its own charts", "[search][charts]") {
    TestServer server;
    REQUIRE(server.ok());
    server.answer(charts_path("us"), Answer{.body = read_sample("charts.json")});
    server.answer(charts_path("ca"), Answer{.body = R"({"results":{}})"});
    Keyring keyring;
    Wakes wakes;
    CatalogSearch search{options_for(server), keyring.source(), wakes.callback()};
    search.load_charts();
    REQUIRE(wait_for_charts(search).page);
    search.set_storefront("us"); // the one it was
    CHECK(search.charts().page);
    search.set_storefront("ca");
    CHECK_FALSE(search.charts().page);
    search.load_charts();
    const am::client::Charts charts = wait_for_charts(search);
    REQUIRE(charts.page);
    CHECK(charts.page->results.songs.empty());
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
        clock.advance(1s);
        for (int frame = 0; frame < 5; ++frame) {
            search.lookup_songs(ids);
            std::this_thread::sleep_for(30ms);
        }
        CHECK(server.requests() == 1);
        CHECK(search.take_lookups().empty());

        server.answer(songs_path(ids), Answer{.body = songs_body(ids)});
        clock.advance(1s);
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
        CHECK(server.requests() == requests);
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
    // Let the client note the failed batch's retry before the clock moves.
    std::this_thread::sleep_for(100ms);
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

TEST_CASE("names missing for want of a token are looked up once there is one (#880)",
          "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids{1, 2};
    const std::vector<std::uint64_t> all{3, 1, 2};
    server.answer(songs_path(all), Answer{.body = songs_body(all)});
    Keyring keyring;
    keyring.set_has_token(false);
    CatalogSearch search{options_for(server), keyring.source(), {}};
    search.lookup_songs(ids);
    REQUIRE(wait_for_lookups(search, 2).size() == 2);
    std::this_thread::sleep_for(50ms);
    CHECK(keyring.reads() == 1); // it isn't read again just for them

    keyring.set_has_token(true);
    search.lookup_songs(std::array<std::uint64_t, 1>{3});
    const auto got = wait_for_lookups(search, 3);
    REQUIRE(got.size() == 3);
    std::set<std::uint64_t> found;
    for (const auto& song : got) {
        if (song.found) {
            found.insert(song.catalog_id);
        }
    }
    CHECK(found == std::set<std::uint64_t>{1, 2, 3});
    CHECK(server.requests() == 1);
    CHECK(keyring.reads() == 2);

    // They were found, so another store doesn't make them missing again.
    search.set_storefront("de");
    search.lookup_songs(all);
    std::this_thread::sleep_for(50ms);
    CHECK(server.requests() == 1);
}

TEST_CASE("a search that reads a new token also gets the missing names (#880)",
          "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids{1, 2};
    server.answer(songs_path(ids), Answer{.body = songs_body(ids)});
    Keyring keyring;
    keyring.set_has_token(false);
    CatalogSearch search{options_for(server), keyring.source(), {}};
    search.lookup_songs(ids);
    REQUIRE(wait_for_lookups(search, 2).size() == 2);

    keyring.set_has_token(true);
    search.search("hallway light");
    const auto got = wait_for_lookups(search, 2);
    REQUIRE(got.size() == 2);
    CHECK(std::ranges::all_of(got, [](const auto& song) { return song.found; }));
    CHECK(keyring.reads() == 2);
}

TEST_CASE("a queue of more than one request without a token reads the keyring once (#880)",
          "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    keyring.set_has_token(false);
    CatalogSearch search{options_for(server), keyring.source(), {}};
    search.lookup_songs(ids_from(5'000'000, 650));
    CHECK(wait_for_lookups(search, 650).size() == 650);
    std::this_thread::sleep_for(50ms);
    CHECK(keyring.reads() == 1);
    CHECK(server.requests() == 0);
}

TEST_CASE("names missing for want of a token are asked for again in another store (#880)",
          "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    Keyring keyring;
    keyring.set_has_token(false);
    CatalogSearch search{options_for(server), keyring.source(), {}};
    const std::vector<std::uint64_t> ids{1, 2};
    search.lookup_songs(ids);
    REQUIRE(wait_for_lookups(search, 2).size() == 2);
    search.set_storefront("de");
    search.lookup_songs(ids);
    CHECK(wait_for_lookups(search, 2).size() == 2);
    CHECK(keyring.reads() == 2);
}

TEST_CASE("a sign-in looks up the names missing for want of a token, once (#898)",
          "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids{1, 2};
    server.answer(songs_path(ids), Answer{.body = songs_body(ids)});
    Keyring keyring;
    keyring.set_has_token(false);
    CatalogSearch search{options_for(server), keyring.source(), {}};
    search.follow_sign_in(false);
    search.lookup_songs(ids);
    REQUIRE(wait_for_lookups(search, 2).size() == 2);

    search.follow_sign_in(true);
    REQUIRE(wait_for_lookups(search, 2).size() == 2); // still no token
    CHECK(keyring.reads() == 2);

    // The window calls this for each frame, and reading the keyring can ask for a password.
    keyring.set_has_token(true);
    search.follow_sign_in(true);
    std::this_thread::sleep_for(50ms);
    CHECK(keyring.reads() == 2);

    search.follow_sign_in(false);
    search.follow_sign_in(true); // the next sign-in
    const auto got = wait_for_lookups(search, 2);
    REQUIRE(got.size() == 2);
    CHECK(got[0].found);
    CHECK(got[1].found);
    CHECK(keyring.reads() == 3);
    CHECK(server.requests() == 1);
}

TEST_CASE("a sign-in with another store than the default looks up each name once (#898)",
          "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids{1, 2};
    Keyring keyring;
    keyring.set_has_token(false);
    CatalogSearch search{options_for(server), keyring.source(), {}};
    search.lookup_songs(ids);
    REQUIRE(wait_for_lookups(search, 2).size() == 2);
    keyring.set_has_token(true);

    // The queue view asks again when the store changes, so lookup_songs() stands for it here.
    SECTION("the store is known after the lookup") {
        server.answer(songs_path(ids), Answer{.body = songs_body(ids)});
        search.follow_sign_in(true);
        REQUIRE(wait_for_lookups(search, 2).size() == 2);
        search.set_storefront("de");
        search.lookup_songs(ids);
    }
    SECTION("the store is known at once") {
        server.answer(am::net::catalog_songs_request(kToken, "de", ids, "").url,
                      Answer{.body = songs_body(ids)});
        search.set_storefront("de");
        search.follow_sign_in(true);
        search.lookup_songs(ids);
        REQUIRE(wait_for_lookups(search, 2).size() == 2);
    }
    std::this_thread::sleep_for(50ms);
    CHECK(server.requests() == 1);
    CHECK(keyring.reads() == 2);
}

TEST_CASE("the newest call's ids are sent first", "[search][lookup]") {
    TestServer server;
    REQUIRE(server.ok());
    const std::vector<std::uint64_t> ids = ids_from(5'000'000, 600);
    const std::span<const std::uint64_t> all{ids};
    std::vector<std::uint64_t> screen(all.end() - 3, all.end());
    std::vector<std::uint64_t> first_batch = screen;
    for (std::size_t i = 0; first_batch.size() < 300; ++i) {
        first_batch.push_back(ids[i]);
    }
    server.answer(songs_path(first_batch),
                  Answer{.body = songs_body(first_batch), .delay = std::chrono::milliseconds{100}});
    // Hold the keyring so both calls land before the first batch is taken.
    std::mutex gate;
    gate.lock();
    CatalogSearch search{options_for(server),
                         [&](const std::stop_token&) -> std::expected<std::string, std::string> {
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

// An unlock prompt can wait indefinitely; closing the window meanwhile mustn't freeze.
TEST_CASE("closing during a keyring read doesn't wait for the keyring", "[search]") {
    struct Prompt {
        std::mutex mutex;
        std::condition_variable cv;
        bool reading = false;
        bool answered = false;
    };
    auto prompt = std::make_shared<Prompt>();
    auto source = [prompt](const std::stop_token&) -> std::expected<std::string, std::string> {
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

TEST_CASE("closing the window stops the wait for a download", "[search]") {
    Wakes wakes;
    std::binary_semaphore waiting{0};
    const auto start = std::chrono::steady_clock::now();
    {
        CatalogSearch search{
            {},
            [&](const std::stop_token& stop) -> std::expected<std::string, std::string> {
                std::binary_semaphore stopped{0};
                const std::stop_callback on_stop(stop, [&] { stopped.release(); });
                waiting.release();
                (void)stopped.try_acquire_for(10s);
                return std::unexpected("closed");
            },
            wakes.callback()};
        search.search("rooms");
        REQUIRE(waiting.try_acquire_for(5s));
    }
    CHECK_FALSE(CatalogSearch::token_reads_under_way());
    CHECK(std::chrono::steady_clock::now() - start < 5s);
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

    search.set_storefront("ca");
    const int before = server.requests();
    search.lookup_songs(std::array<std::uint64_t, 1>{1234});
    REQUIRE(server.wait_for_requests(before + 1, 5s));
    CHECK(server.last_request().starts_with("GET /v1/catalog/ca/songs?ids=1234 "));
}
