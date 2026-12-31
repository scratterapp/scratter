#include "client/catalog_search.hpp"

#include "client/access_text.hpp"

#include "credential_vault.hpp"
#include "net/developer_token.hpp"
#include "net/http_client.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <optional>
#include <deque>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace am::client {

namespace {

// ~40 KB for 25 songs/albums/playlists/artists.
constexpr std::size_t kPageArenaBytes = std::size_t{512} * 1024;

// simdjson uses ~5.7x the answer size; 1 MiB leaves ~3.4 KiB/song for 300-song lookups.
constexpr std::size_t kMaxAnswerBytes = std::size_t{1024} * 1024;

constexpr std::chrono::seconds kRetryFirst{2};
constexpr std::chrono::seconds kRetryMost{60};
constexpr std::uint32_t kChartsLimit = 10;
// Apple updates charts daily.
constexpr std::chrono::hours kChartsFresh{6};
constexpr std::chrono::seconds kChartsRetry{60};
constexpr std::chrono::milliseconds kRetryPoll{100};

std::chrono::seconds retry_delay(int failures) {
    std::chrono::seconds delay = kRetryFirst;
    for (int i = 1; i < failures && delay < kRetryMost; ++i) {
        delay *= 2;
    }
    return std::min(delay, kRetryMost);
}

// Transient errors, 429, 5xx, and 401 (triggers token re-read) are retried.
bool may_pass(const net::HttpResponse& response) {
    if (response.error != net::HttpError::None) {
        return true;
    }
    return response.status == 401 || response.status == 429 ||
           (response.status >= 500 && response.status <= 599);
}

std::string date_of(std::chrono::sys_seconds time) {
    const std::chrono::year_month_day day{std::chrono::floor<std::chrono::days>(time)};
    char text[16] = {};
    std::snprintf(text, sizeof text, "%04d-%02u-%02u", static_cast<int>(day.year()),
                  static_cast<unsigned>(day.month()), static_cast<unsigned>(day.day()));
    return text;
}

std::string_view trimmed(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

struct Failure {
    SearchStatus status = SearchStatus::Failed;
    std::string message;
};

[[nodiscard]] bool pause(const TokenWait& wait) {
    std::mutex mutex;
    std::condition_variable_any stopped;
    std::unique_lock lock(mutex);
    (void)stopped.wait_for(lock, wait.stop, wait.pause, [] { return false; });
    return !wait.stop.stop_requested();
}

} // namespace

std::expected<std::string, std::string> developer_token_from_vault(pal::CredentialVault& vault,
                                                                   const TokenWait& wait) {
    for (int tries = 1;; ++tries) {
        bool last = !wait.downloads || tries >= wait.tries;
        auto saved = vault.load(pal::kDeveloperTokenSecret);
        if (!saved) {
            return std::unexpected("Can't read the keyring: " + saved.error().message());
        }
        if (*saved) {
            auto token = net::read_developer_token(**saved);
            net::wipe_secret(**saved);
            const auto now =
                std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
            const bool good =
                token && net::freshness(token->expires_at, now) != net::Freshness::Expired;
            last = last || (token && tries >= wait.tries_with_old_one);
            // Only Apple can say for sure: this computer's clock may be wrong.
            if (good || (token && wait.downloads && last)) {
                return std::move(token->text);
            }
            if (!wait.downloads) {
                if (!token) {
                    return std::unexpected("The saved developer token is broken (" +
                                           std::string{net::to_string(token.error())} +
                                           "). Save it again with " + std::string{kImportHint});
                }
                net::wipe_secret(token->text);
                return std::unexpected(
                    "The developer token expired on " + date_of(token->expires_at) +
                    ". Sign a new one and save it with " + std::string{kImportHint});
            }
            if (token) {
                net::wipe_secret(token->text);
            }
        }
        if (last) {
            return std::unexpected(wait.downloads ? std::string{kNoAccessYet}
                                                  : "No developer token saved. Save one with " +
                                                        std::string{kImportHint});
        }
        if (!pause(wait)) {
            return std::unexpected(std::string{kNoAccessYet});
        }
    }
}

std::expected<std::string, std::string> developer_token_from_keyring(std::stop_token stop) {
    auto vault = pal::CredentialVault::open();
    if (!vault) {
        return std::unexpected("Can't open the keyring: " + vault.error().message());
    }
    return developer_token_from_vault(*vault, {.stop = std::move(stop)});
}

std::string search_status_line(const SearchState& state) {
    const std::string quoted = "\xE2\x80\x9C" + state.term + "\xE2\x80\x9D"; // “term”
    switch (state.status) {
    case SearchStatus::Idle:
        return {};
    case SearchStatus::Searching:
        return "Searching for " + quoted + "\xE2\x80\xA6"; // …
    case SearchStatus::Done:
        if (state.page && state.page->results.songs.empty() && state.page->results.albums.empty() &&
            state.page->results.playlists.empty() && state.page->results.artists.empty()) {
            return "Nothing found for " + quoted;
        }
        return {};
    case SearchStatus::NoToken:
    case SearchStatus::Failed:
        return state.message;
    }
    return {};
}

struct CatalogSearch::Impl {
    Impl(CatalogSearchOptions o, TokenSource t, WakeCallback w)
        : options(std::move(o)), token_source(std::move(t)), on_change(std::move(w)) {}
    ~Impl() { net::wipe_secret(token); }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    const CatalogSearchOptions options;
    TokenSource token_source; // called on the search thread only
    const WakeCallback on_change;

    // Guards everything below it, apart from what's marked otherwise.
    mutable std::mutex mutex;
    std::condition_variable work_changed;
    SearchState state;
    std::string storefront;             // the user's own; empty for the options' one
    std::uint64_t store_changes = 0;    // how often store() became another one
    std::optional<std::string> pending; // words waiting for the search thread
    bool stopping = false;
    std::stop_source stop;
    // True while blocked in token_source(); ~CatalogSearch won't wait on a keyring prompt.
    bool reading_token = false;
    std::string token; // empty until read, and after a 401
    net::RequestId current_request = 0;
    std::uint64_t current_search = 0;
    std::string current_term;
    ArtistState artist;
    std::uint64_t pending_artist = 0;
    net::RequestId artist_request = 0;
    std::uint64_t requested_artist = 0;
    struct WantedParent {
        std::uint64_t song_id = 0;
        net::SongParent kind = net::SongParent::Artist;
        std::uint64_t number = 0;
    };
    std::uint64_t parents_asked = 0;
    std::optional<WantedParent> pending_parent;
    WantedParent requested_parent;
    net::RequestId parent_request = 0;
    std::optional<FoundParent> found_parent;
    Charts charts;
    bool charts_wanted = false;
    net::RequestId charts_request = 0;
    std::uint64_t charts_pages = 0;
    std::optional<std::chrono::steady_clock::time_point> charts_due;
    std::deque<std::uint64_t> lookup_wanted;
    std::unordered_set<std::uint64_t> lookup_waiting;
    std::unordered_set<std::uint64_t> lookup_seen;
    std::vector<std::uint64_t> lookup_not_found;
    struct Lookup {
        std::vector<std::uint64_t> ids;
        std::uint64_t store_changes = 0;
        bool no_token = false;
    };
    std::unordered_map<net::RequestId, Lookup> lookup_requests;
    std::vector<LookedUpSong> lookup_results;
    // Said to be not found for want of a token. They aren't in lookup_not_found.
    std::vector<std::uint64_t> lookup_no_token;
    bool signed_in = false;
    struct Retry {
        std::uint64_t id = 0;
        std::chrono::steady_clock::time_point due;
    };
    std::vector<Retry> lookup_retries;
    std::unordered_map<std::uint64_t, int> lookup_failures;

    std::unique_ptr<net::HttpClient> http;
    std::thread thread;

    // Search threads, this one's or a let-go one's, still in token_source().
    static inline std::atomic<int> token_reads{0};

    [[nodiscard]] std::chrono::steady_clock::time_point now() const {
        return options.now ? options.now() : std::chrono::steady_clock::now();
    }

    // Re-queues due retries ahead of new ids. Under the lock.
    void promote_due_retries() {
        if (lookup_retries.empty()) {
            return;
        }
        const auto current = now();
        std::vector<std::uint64_t> due;
        std::erase_if(lookup_retries, [&](const Retry& retry) {
            if (retry.due > current) {
                return false;
            }
            due.push_back(retry.id);
            return true;
        });
        for (auto it = due.rbegin(); it != due.rend(); ++it) {
            lookup_wanted.push_front(*it);
            lookup_waiting.insert(*it);
        }
    }

    // Under the lock.
    void requeue_no_token() {
        for (const std::uint64_t id : std::exchange(lookup_no_token, {})) {
            lookup_wanted.push_back(id);
            lookup_waiting.insert(id);
        }
    }

    void retry_later(const std::vector<std::uint64_t>& ids) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping) {
                return;
            }
            const auto current = now();
            for (const std::uint64_t id : ids) {
                const int failures = ++lookup_failures[id];
                lookup_retries.push_back({id, current + retry_delay(failures)});
            }
        }
        work_changed.notify_one(); // the search thread, to start polling
    }

    void wake() const {
        if (on_change) {
            on_change();
        }
    }

    void fail(std::uint64_t search, Failure failure) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping || search != state.searches) {
                return;
            }
            state.status = failure.status;
            state.message = std::move(failure.message);
            state.page.reset();
        }
        wake();
    }

    void fail_artist(std::uint64_t id, Failure failure) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping || id == 0 || id != artist.id) {
                return;
            }
            artist.status = failure.status;
            artist.message = std::move(failure.message);
        }
        wake();
    }

    void fail_parent(const std::optional<WantedParent>& wanted, const std::string& problem) {
        if (!wanted) {
            return;
        }
        {
            const std::scoped_lock lock(mutex);
            if (stopping || wanted->number != parents_asked) {
                return;
            }
            found_parent = FoundParent{.kind = wanted->kind, .problem = problem};
        }
        wake();
    }

    void fail_charts() {
        {
            const std::scoped_lock lock(mutex);
            if (stopping) {
                return;
            }
            charts.failed = true;
            charts_due = now() + kChartsRetry;
        }
        wake();
    }

    // Returns true if exiting mid-token-read (still counted in token_reads).
    bool run() {
        std::unique_lock lock(mutex);
        for (;;) {
            for (;;) {
                promote_due_retries();
                if (stopping || pending.has_value() || pending_artist != 0 || pending_parent ||
                    charts_wanted || !lookup_wanted.empty()) {
                    break;
                }
                if (lookup_retries.empty()) {
                    work_changed.wait(lock);
                } else {
                    work_changed.wait_for(lock, kRetryPoll);
                }
            }
            if (stopping) {
                return false;
            }
            std::optional<std::string> term = std::move(pending);
            pending.reset();
            const std::uint64_t search = state.searches;
            const std::uint64_t artist_id = std::exchange(pending_artist, 0);
            const std::optional<WantedParent> parent = std::exchange(pending_parent, std::nullopt);
            const bool want_charts = std::exchange(charts_wanted, false);

            if (token.empty()) {
                reading_token = true;
                token_reads.fetch_add(1, std::memory_order_relaxed);
                lock.unlock();
                auto read = token_source(stop.get_token());
                lock.lock();
                reading_token = false;
                if (stopping) {
                    work_changed.notify_all();
                    // Closed during token read; thread lambda decrements token_reads after
                    // releasing Impl.
                    if (read) {
                        net::wipe_secret(*read);
                    }
                    return true;
                }
                token_reads.fetch_sub(1, std::memory_order_release);
                if (!read) {
                    // All of them: another round would read the keyring again.
                    const Lookup dropped{.ids = {lookup_wanted.begin(), lookup_wanted.end()},
                                         .store_changes = store_changes,
                                         .no_token = true};
                    lookup_wanted.clear();
                    lookup_waiting.clear();
                    lock.unlock();
                    if (term) {
                        fail(search, {SearchStatus::NoToken, read.error()});
                    }
                    fail_artist(artist_id, {SearchStatus::NoToken, read.error()});
                    fail_parent(parent, read.error());
                    if (want_charts) {
                        fail_charts();
                    }
                    finish_lookups(dropped, {});
                    lock.lock();
                    continue;
                }
                token = std::move(*read);
                requeue_no_token();
            }
            if (!http) {
                lock.unlock();
                const std::optional<Failure> started = start_http();
                lock.lock();
                if (stopping) {
                    return false;
                }
                if (started) {
                    const Lookup dropped = take_lookup_batch();
                    lock.unlock();
                    if (term) {
                        fail(search, *started);
                    }
                    fail_artist(artist_id, *started);
                    fail_parent(parent, started->message);
                    if (want_charts) {
                        fail_charts();
                    }
                    finish_lookups(dropped, {});
                    lock.lock();
                    continue;
                }
            }
            // Under lock so on_response sees request IDs before answering; get() never re-enters.
            Lookup batch = take_lookup_batch();
            if (!batch.ids.empty()) {
                const net::RequestId id = http->get(
                    net::catalog_songs_request(token, store(), batch.ids, options.origin));
                lookup_requests.emplace(id, std::move(batch));
            }
            if (want_charts) {
                charts_request = http->get(
                    net::catalog_charts_request(token, store(), kChartsLimit, options.origin));
            }
            if (term && search == state.searches) {
                if (current_request != 0) {
                    http->cancel(current_request);
                }
                current_request = http->get(net::catalog_search_request(
                    token, store(), *term, options.limit, options.origin));
                current_search = search;
                current_term = *term;
            }
            if (artist_id != 0 && artist_id == artist.id) {
                if (artist_request != 0) {
                    http->cancel(artist_request);
                }
                artist_request = http->get(
                    net::catalog_artist_request(token, store(), artist_id, options.origin));
                requested_artist = artist_id;
            }
            if (parent && parent->number == parents_asked) {
                if (parent_request != 0) {
                    http->cancel(parent_request);
                }
                parent_request = http->get(net::catalog_song_parent_request(
                    token, store(), parent->song_id, parent->kind, options.origin));
                requested_parent = *parent;
            }
        }
    }

    // Under the lock.
    [[nodiscard]] std::string_view store() const {
        return storefront.empty() ? options.storefront : storefront;
    }

    // Under the lock.
    Lookup take_lookup_batch() {
        Lookup batch{.ids = {}, .store_changes = store_changes, .no_token = false};
        while (!lookup_wanted.empty() && batch.ids.size() < net::kMaxSongIdsPerRequest) {
            batch.ids.push_back(lookup_wanted.front());
            lookup_waiting.erase(lookup_wanted.front());
            lookup_wanted.pop_front();
        }
        return batch;
    }

    // Drops not-found results from a stale storefront so they can be re-queried.
    void finish_lookups(const Lookup& lookup, std::span<const net::Song> found) {
        if (lookup.ids.empty()) {
            return;
        }
        {
            const std::scoped_lock lock(mutex);
            if (stopping) {
                return;
            }
            for (const std::uint64_t id : lookup.ids) {
                LookedUpSong result;
                result.catalog_id = id;
                for (const net::Song& song : found) {
                    if (song.catalog_id == id && !song.title.empty()) {
                        result.found = true;
                        result.title = std::string{song.title};
                        result.artist = std::string{song.artist};
                        result.duration_micros = song.duration_micros;
                        break;
                    }
                }
                if (!result.found) {
                    if (lookup.store_changes != store_changes) {
                        lookup_seen.erase(id);
                        continue;
                    }
                    (lookup.no_token ? lookup_no_token : lookup_not_found).push_back(id);
                }
                lookup_results.push_back(std::move(result));
            }
        }
        wake();
    }

    std::optional<Failure> start_http() {
        auto client = net::HttpClient::create(
            [this](const net::HttpResponse& response) { on_response(response); });
        if (!client) {
            return Failure{.message = "Can't start HTTP: " + client.error().message()};
        }
        const std::scoped_lock lock(mutex);
        http = std::move(*client);
        return std::nullopt;
    }

    [[nodiscard]] bool is_current(net::RequestId id) const {
        const std::scoped_lock lock(mutex);
        return !stopping && id == current_request;
    }

    [[nodiscard]] bool is_artist(net::RequestId id) const {
        const std::scoped_lock lock(mutex);
        return !stopping && id == artist_request;
    }

    // On the HTTP thread.
    void on_response(const net::HttpResponse& response) {
        Lookup lookup;
        bool for_charts = false;
        bool for_parent = false;
        {
            const std::scoped_lock lock(mutex);
            for_charts = charts_request != 0 && response.id == charts_request;
            for_parent = parent_request != 0 && response.id == parent_request;
            const auto asked = lookup_requests.find(response.id);
            if (asked != lookup_requests.end()) {
                lookup = std::move(asked->second);
                lookup_requests.erase(asked);
            }
        }
        if (!lookup.ids.empty()) {
            on_lookup_response(response, lookup);
            return;
        }
        if (is_artist(response.id)) {
            on_artist_response(response);
            return;
        }
        if (for_charts) {
            on_charts_response(response);
            return;
        }
        if (for_parent) {
            on_parent_response(response);
            return;
        }
        if (!is_current(response.id)) {
            return;
        }
        std::expected<std::shared_ptr<SearchPage>, Failure> outcome = read(response);
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != current_request) {
                return;
            }
            current_request = 0;
            if (current_search != state.searches) {
                return;
            }
            if (outcome) {
                state.status = SearchStatus::Done;
                state.message.clear();
                (*outcome)->search = current_search;
                (*outcome)->term = current_term;
                state.page = std::move(*outcome);
            } else {
                if (response.status == 401) {
                    net::wipe_secret(token); // read the keyring again next time
                }
                state.status = outcome.error().status;
                state.message = std::move(outcome.error().message);
                state.page.reset();
            }
        }
        wake();
    }

    // On the HTTP thread.
    void on_artist_response(const net::HttpResponse& response) {
        std::expected<std::shared_ptr<LoadedArtist>, Failure> outcome = read_artist(response);
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != artist_request) {
                return;
            }
            artist_request = 0;
            if (response.status == 401) {
                net::wipe_secret(token); // read the keyring again next time
            }
            if (requested_artist != artist.id) {
                return;
            }
            if (outcome) {
                artist.status = SearchStatus::Done;
                artist.message.clear();
                artist.page = std::move(*outcome);
            } else {
                artist.status = outcome.error().status;
                artist.message = std::move(outcome.error().message);
            }
        }
        wake();
    }

    // On the HTTP thread.
    void on_parent_response(const net::HttpResponse& response) {
        WantedParent wanted;
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != parent_request) {
                return;
            }
            parent_request = 0;
            wanted = requested_parent;
            if (response.status == 401) {
                net::wipe_secret(token); // read the keyring again next time
            }
        }
        std::expected<FoundParent, Failure> found = read_parent(response, wanted.kind);
        if (!found) {
            fail_parent(wanted, found.error().message);
            return;
        }
        {
            const std::scoped_lock lock(mutex);
            if (stopping || wanted.number != parents_asked) {
                return;
            }
            found_parent = std::move(*found);
        }
        wake();
    }

    // On the HTTP thread.
    void on_charts_response(const net::HttpResponse& response) {
        std::expected<std::shared_ptr<SearchPage>, Failure> outcome = read(response, true);
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != charts_request) {
                return;
            }
            charts_request = 0;
            charts.failed = !outcome;
            charts_due = now() + (outcome ? std::chrono::seconds{kChartsFresh} : kChartsRetry);
            if (outcome) {
                (*outcome)->search = kFirstCharts + charts_pages++;
                charts.page = std::move(*outcome);
            } else if (response.status == 401) {
                net::wipe_secret(token); // read the keyring again next time
            }
        }
        wake();
    }

    // On the HTTP thread. Transient errors retry; others mark ids not found.
    void on_lookup_response(const net::HttpResponse& response, const Lookup& lookup) {
        if (response.status == 401) {
            const std::scoped_lock lock(mutex);
            net::wipe_secret(token); // read the keyring again next time
        }
        if (response.error != net::HttpError::None || response.status != 200) {
            if (may_pass(response)) {
                retry_later(lookup.ids);
            } else {
                finish_lookups(lookup, {});
            }
            return;
        }
        auto parser = net::CatalogParser::create_for(response.body.size(), kMaxAnswerBytes);
        auto arena = common::LinearArena::create(kPageArenaBytes);
        if (!parser || !arena) {
            finish_lookups(lookup, {});
            return;
        }
        // No `data` at all is a good answer: none of the ids is a song.
        const auto songs = parser->parse_songs(response.body, *arena);
        finish_lookups(lookup, songs ? *songs : std::span<const net::Song>{});
    }

    static std::optional<Failure> refusal(const net::HttpResponse& response) {
        if (response.error != net::HttpError::None) {
            return Failure{.message = "No answer from Apple (" +
                                      std::string{to_string(response.error)} + ")"};
        }
        if (response.status == 401) {
            return Failure{SearchStatus::NoToken, std::string{access_refused_text()}};
        }
        if (response.status == 429) {
            return Failure{.message = "Apple says too many searches (429). Wait a moment and "
                                      "try again"};
        }
        if (response.status != 200) {
            return Failure{.message = "Apple answered HTTP " + std::to_string(response.status)};
        }
        return std::nullopt;
    }

    static std::expected<std::shared_ptr<LoadedArtist>, Failure>
    read_artist(const net::HttpResponse& response) {
        if (std::optional<Failure> refused = refusal(response)) {
            return std::unexpected(std::move(*refused));
        }
        auto parser = net::CatalogParser::create_for(response.body.size(), kMaxAnswerBytes);
        auto arena = common::LinearArena::create(kPageArenaBytes);
        if (!parser || !arena) {
            return std::unexpected(Failure{.message = "Out of memory for the artist"});
        }
        auto loaded =
            std::make_shared<LoadedArtist>(LoadedArtist{.arena = std::move(*arena), .page = {}});
        const auto page = parser->parse_artist(response.body, loaded->arena);
        if (!page) {
            return std::unexpected(Failure{.message = "Can't read Apple's answer (" +
                                                      std::string{to_string(page.error())} + ")"});
        }
        loaded->page = *page;
        return loaded;
    }

    static std::expected<FoundParent, Failure> read_parent(const net::HttpResponse& response,
                                                           net::SongParent kind) {
        if (std::optional<Failure> refused = refusal(response)) {
            return std::unexpected(std::move(*refused));
        }
        auto parser = net::CatalogParser::create_for(response.body.size(), kMaxAnswerBytes);
        auto arena = common::LinearArena::create(kPageArenaBytes);
        if (!parser || !arena) {
            return std::unexpected(Failure{.message = "Out of memory for Apple's answer"});
        }
        const auto unreadable = [](net::ParseError error) {
            return std::unexpected(Failure{.message = "Can't read Apple's answer (" +
                                                      std::string{to_string(error)} + ")"});
        };
        FoundParent found{.kind = kind};
        if (kind == net::SongParent::Artist) {
            const auto page = parser->parse_artist(response.body, *arena);
            if (!page) {
                return unreadable(page.error());
            }
            found.artist_id = page->artist.id;
            found.name = page->artist.name;
            return found;
        }
        const auto album = parser->parse_album(response.body, *arena);
        if (!album) {
            return unreadable(album.error());
        }
        found.id = album->id;
        found.name = album->title.empty() ? std::string_view{"Untitled album"} : album->title;
        found.by = album->artist;
        found.href = album->href;
        found.artwork_url = album->artwork.url_template;
        found.artwork_width = album->artwork.width;
        return found;
    }

    std::expected<std::shared_ptr<SearchPage>, Failure> read(const net::HttpResponse& response,
                                                             bool charts_page = false) {
        if (std::optional<Failure> refused = refusal(response)) {
            return std::unexpected(std::move(*refused));
        }
        auto parser = net::CatalogParser::create_for(response.body.size(), kMaxAnswerBytes);
        auto arena = common::LinearArena::create(kPageArenaBytes);
        if (!parser || !arena) {
            return std::unexpected(Failure{.message = "Out of memory for the results"});
        }
        auto page = std::make_shared<SearchPage>(
            SearchPage{.search = 0, .term = {}, .arena = std::move(*arena), .results = {}});
        const auto results = charts_page ? parser->parse_charts(response.body, page->arena)
                                         : parser->parse_search(response.body, page->arena);
        if (!results) {
            return std::unexpected(Failure{.message = "Can't read Apple's answer (" +
                                                      std::string{to_string(results.error())} +
                                                      ")"});
        }
        page->results = *results;
        return page;
    }
};

CatalogSearch::CatalogSearch(CatalogSearchOptions options, TokenSource token,
                             WakeCallback on_change)
    : impl_(std::make_shared<Impl>(std::move(options), std::move(token), std::move(on_change))) {}

CatalogSearch::~CatalogSearch() {
    bool reading_token = false;
    {
        std::unique_lock lock(impl_->mutex);
        impl_->stopping = true;
        impl_->stop.request_stop();
        impl_->work_changed.notify_all();
        // Long enough to stop waiting for a download, but not for a password prompt.
        reading_token = !impl_->work_changed.wait_for(lock, std::chrono::milliseconds{100},
                                                      [&] { return !impl_->reading_token; });
    }
    if (impl_->thread.joinable()) {
        // Detach if blocked on a keyring prompt so shutdown doesn't hang;
        // main() skips exit() via token_reads_under_way().
        if (reading_token) {
            impl_->thread.detach();
        } else {
            impl_->thread.join();
        }
    }
    // Destroy http before Impl; a detached search thread checks `stopping` first.
    std::unique_ptr<net::HttpClient> http;
    {
        const std::scoped_lock lock(impl_->mutex);
        http = std::move(impl_->http);
    }
    http.reset();
}

bool CatalogSearch::token_reads_under_way() noexcept {
    return Impl::token_reads.load(std::memory_order_acquire) != 0;
}

void CatalogSearch::set_storefront(std::string_view storefront) {
    const std::scoped_lock lock(impl_->mutex);
    const std::string before{impl_->store()};
    impl_->storefront = net::valid_storefront(storefront) ? storefront : std::string_view{};
    if (impl_->store() == before) {
        return;
    }
    // Another store's songs can't all be played here.
    if (impl_->charts_request != 0) {
        impl_->http->cancel(impl_->charts_request);
        impl_->charts_request = 0;
    }
    impl_->charts = {};
    impl_->charts_due.reset();
    // What the last store didn't have, this one may.
    ++impl_->store_changes;
    for (auto* missing : {&impl_->lookup_not_found, &impl_->lookup_no_token}) {
        for (const std::uint64_t id : *missing) {
            impl_->lookup_seen.erase(id);
        }
        missing->clear();
    }
    std::erase_if(impl_->lookup_results, [](const LookedUpSong& song) { return !song.found; });
}

void CatalogSearch::follow_sign_in(bool signed_in) {
    {
        const std::scoped_lock lock(impl_->mutex);
        if (std::exchange(impl_->signed_in, signed_in) || !signed_in) {
            return;
        }
        impl_->requeue_no_token();
    }
    impl_->work_changed.notify_one();
}

std::uint64_t CatalogSearch::store_changes() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->store_changes;
}

void CatalogSearch::search(std::string_view term) {
    const std::string_view words = trimmed(term);
    if (words.empty()) {
        return;
    }
    {
        const std::scoped_lock lock(impl_->mutex);
        ++impl_->state.searches;
        impl_->state.term = words;
        impl_->state.status = SearchStatus::Searching;
        impl_->state.message.clear();
        impl_->pending = std::string{words};
        start_thread();
    }
    impl_->work_changed.notify_one();
}

void CatalogSearch::open_artist(std::uint64_t id, std::string_view name) {
    if (id == 0) {
        return;
    }
    {
        const std::scoped_lock lock(impl_->mutex);
        impl_->artist = ArtistState{.id = id,
                                    .name = std::string{name},
                                    .status = SearchStatus::Searching,
                                    .message = {},
                                    .page = nullptr};
        impl_->pending_artist = id;
        start_thread();
    }
    impl_->work_changed.notify_one();
}

void CatalogSearch::find_parent(std::uint64_t song_id, net::SongParent kind) {
    if (song_id == 0) {
        return;
    }
    {
        const std::scoped_lock lock(impl_->mutex);
        impl_->found_parent.reset();
        impl_->pending_parent =
            Impl::WantedParent{.song_id = song_id, .kind = kind, .number = ++impl_->parents_asked};
        start_thread();
    }
    impl_->work_changed.notify_one();
}

std::optional<FoundParent> CatalogSearch::take_parent() {
    const std::scoped_lock lock(impl_->mutex);
    return std::exchange(impl_->found_parent, std::nullopt);
}

void CatalogSearch::forget_parent() {
    const std::scoped_lock lock(impl_->mutex);
    ++impl_->parents_asked;
    if (impl_->parent_request != 0) {
        impl_->http->cancel(impl_->parent_request);
        impl_->parent_request = 0;
    }
    impl_->pending_parent.reset();
    impl_->found_parent.reset();
}

void CatalogSearch::load_charts() {
    {
        const std::scoped_lock lock(impl_->mutex);
        if (impl_->charts_wanted || impl_->charts_request != 0 ||
            (impl_->charts_due && impl_->now() < *impl_->charts_due)) {
            return;
        }
        impl_->charts_wanted = true;
        // Not again while the search thread reads the keyring.
        impl_->charts_due = impl_->now() + kChartsRetry;
        start_thread();
    }
    impl_->work_changed.notify_one();
}

ArtistState CatalogSearch::artist() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->artist;
}

Charts CatalogSearch::charts() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->charts;
}

// With the lock held.
void CatalogSearch::start_thread() {
    if (!impl_->thread.joinable()) {
        // Self keeps Impl alive if ~CatalogSearch detaches this thread.
        impl_->thread = std::thread([self = impl_] mutable {
            const bool mid_read = self->run();
            self.reset(); // maybe the last owner: the Impl goes here
            if (mid_read) {
                Impl::token_reads.fetch_sub(1, std::memory_order_release);
            }
        });
    }
}

void CatalogSearch::lookup_songs(std::span<const std::uint64_t> ids) {
    {
        const std::scoped_lock lock(impl_->mutex);
        if (impl_->stopping) {
            return;
        }
        std::vector<std::uint64_t> first;
        std::unordered_set<std::uint64_t> in_first;
        for (const std::uint64_t id : ids) {
            const bool waiting = impl_->lookup_waiting.contains(id);
            if (id == 0 || (!waiting && impl_->lookup_seen.contains(id)) ||
                !in_first.insert(id).second) {
                continue;
            }
            first.push_back(id);
        }
        if (first.empty()) {
            return;
        }
        const bool at_front = first.size() <= impl_->lookup_wanted.size() &&
                              std::equal(first.begin(), first.end(), impl_->lookup_wanted.begin());
        if (at_front) {
            return;
        }
        std::deque<std::uint64_t> wanted(first.begin(), first.end());
        for (const std::uint64_t id : impl_->lookup_wanted) {
            if (!in_first.contains(id)) {
                wanted.push_back(id);
            }
        }
        impl_->lookup_wanted = std::move(wanted);
        for (const std::uint64_t id : first) {
            impl_->lookup_waiting.insert(id);
            impl_->lookup_seen.insert(id);
        }
        start_thread();
    }
    impl_->work_changed.notify_one();
}

std::vector<LookedUpSong> CatalogSearch::take_lookups() {
    const std::scoped_lock lock(impl_->mutex);
    return std::exchange(impl_->lookup_results, {});
}

SearchState CatalogSearch::state() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->state;
}

} // namespace am::client
