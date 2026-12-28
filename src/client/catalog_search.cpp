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

// Room for what a search copies out of Apple's answer: 25 songs, albums,
// playlists and artists come to about 40 KB of strings and structs.
constexpr std::size_t kPageArenaBytes = std::size_t{512} * 1024;

// The biggest answer the parser takes; simdjson holds about 5.7 times the
// answer while it's read. The biggest request asks for 300 songs' names
// (net::kMaxSongIdsPerRequest), which leaves about 3.4 KiB a song; a search
// (25 of each kind) needs far less. 512 KiB would leave a lookup only 1.7 KiB a
// song.
constexpr std::size_t kMaxAnswerBytes = std::size_t{1024} * 1024;

// A lookup that failed for a reason that may pass is asked again after 2 s,
// then 4 s, 8 s, ... never more than 60 s apart.
constexpr std::chrono::seconds kRetryFirst{2};
constexpr std::chrono::seconds kRetryMost{60};
// How many songs, albums and playlists of the charts are asked for.
constexpr std::uint32_t kChartsLimit = 10;
// When the charts are asked for again: Apple changes them daily, and a try that
// failed may do better soon.
constexpr std::chrono::hours kChartsFresh{6};
constexpr std::chrono::seconds kChartsRetry{60};
// How often the search thread looks at its retries while any wait.
constexpr std::chrono::milliseconds kRetryPoll{100};

// The wait after the `failures`th failure in a row (1 for the first).
std::chrono::seconds retry_delay(int failures) {
    std::chrono::seconds delay = kRetryFirst;
    for (int i = 1; i < failures && delay < kRetryMost; ++i) {
        delay *= 2;
    }
    return std::min(delay, kRetryMost);
}

// Whether a lookup that got this answer may do better later: no answer at
// all (offline, a timeout), Apple asking for less (429) or failing (5xx), or
// refusing the token (401), which is read again before the next try. Anything
// else, such as a 400 or 404, would come back the same.
bool may_pass(const net::HttpResponse& response) {
    if (response.error != net::HttpError::None) {
        return true;
    }
    return response.status == 401 || response.status == 429 ||
           (response.status >= 500 && response.status <= 599);
}

// "2027-05-28", in UTC.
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

// What a finished request comes to: a page, or the status and line to show.
struct Failure {
    SearchStatus status = SearchStatus::Failed;
    std::string message;
};

// False if told to stop meanwhile.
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
    std::stop_source stop; // for token_source()
    // The search thread is in token_source(), which can wait on the
    // keyring's unlock prompt for as long as the person takes. The window
    // doesn't wait for that when it closes (see ~CatalogSearch).
    bool reading_token = false;
    std::string token; // empty until read, and after a 401
    // The request out now, and the search and words it was sent for. Its
    // answer is shown only while that search is still the newest one.
    net::RequestId current_request = 0; // 0 for none
    std::uint64_t current_search = 0;
    std::string current_term;
    // The same for the artist opened last.
    ArtistState artist;
    std::uint64_t pending_artist = 0; // 0 for none
    net::RequestId artist_request = 0;
    std::uint64_t requested_artist = 0;
    // The song whose artist or album is wanted, and the request out for it. `number`
    // tells whether it's still the one asked for last.
    struct WantedParent {
        std::uint64_t song_id = 0;
        net::SongParent kind = net::SongParent::Artist;
        std::uint64_t number = 0;
    };
    std::uint64_t parents_asked = 0;
    std::optional<WantedParent> pending_parent;
    WantedParent requested_parent;
    net::RequestId parent_request = 0; // 0 for none
    std::optional<FoundParent> found_parent;
    // The charts, the request out for them, and when to ask again (nothing: at
    // once). `charts_wanted` waits for the search thread.
    Charts charts;
    bool charts_wanted = false;
    net::RequestId charts_request = 0; // 0 for none
    std::uint64_t charts_pages = 0;
    std::optional<std::chrono::steady_clock::time_point> charts_due;
    // Song-name lookups: the ids waiting to be sent (and the same as a set),
    // every id ever asked, the ones this store didn't have, the requests out,
    // and the answers the window hasn't taken yet.
    std::deque<std::uint64_t> lookup_wanted;
    std::unordered_set<std::uint64_t> lookup_waiting;
    std::unordered_set<std::uint64_t> lookup_seen;
    std::vector<std::uint64_t> lookup_not_found;
    struct Lookup {
        std::vector<std::uint64_t> ids;
        std::uint64_t store_changes = 0; // when it was sent
    };
    std::unordered_map<net::RequestId, Lookup> lookup_requests;
    std::vector<LookedUpSong> lookup_results;
    // Ids whose request failed in a way that may pass: when to send each
    // again, and how many failures in a row it has had.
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

    // Puts the retries that have come due back among the ids to send, ahead
    // of the rest. Under the lock.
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

    // Holds `ids` back to be asked again after the wait their failures call
    // for. Takes the lock itself.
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

    // Ends search number `search` with `failure`, unless a newer one started
    // or the window is closing.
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

    // The same for an artist, unless another one was opened since. 0 is none.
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

    // The same for a song's artist or album.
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

    // The charts didn't come, or can't be asked for.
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

    // The search thread: takes the newest words, makes sure there's a token
    // and an HTTP client, and sends the request. True when it ends in the
    // middle of a token read (still counted in token_reads).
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
                    // The window closed meanwhile and didn't wait: nobody
                    // wants the token, and nothing may be called back. The
                    // thread's lambda counts this read done once it has let
                    // go of everything.
                    if (read) {
                        net::wipe_secret(*read);
                    }
                    return true;
                }
                token_reads.fetch_sub(1, std::memory_order_release);
                if (!read) {
                    const Lookup dropped = take_lookup_batch();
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
            }
            if (!http) {
                lock.unlock();
                const std::optional<Failure> started = start_http();
                lock.lock();
                if (stopping) {
                    // The window closed while the HTTP client started; the
                    // destructor waits for this thread, then stops `http`.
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
            // Under the lock, so an answer can't be looked at before
            // current_request (or lookup_requests) says it's one wanted.
            // get() never calls back from inside itself.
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
            // A newer search that came while the keyring was read is sent on
            // the next pass, so this one isn't.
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

    // Up to one request's worth of waiting ids, in order. Under the lock.
    Lookup take_lookup_batch() {
        Lookup batch{.ids = {}, .store_changes = store_changes};
        while (!lookup_wanted.empty() && batch.ids.size() < net::kMaxSongIdsPerRequest) {
            batch.ids.push_back(lookup_wanted.front());
            lookup_waiting.erase(lookup_wanted.front());
            lookup_wanted.pop_front();
        }
        return batch;
    }

    // Records the answer for each id of `lookup`: the song in `found` with that
    // id, or not found. One the store before this one didn't have isn't
    // reported: it may be asked for again. Takes the lock itself.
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
                    lookup_not_found.push_back(id);
                }
                lookup_results.push_back(std::move(result));
            }
        }
        wake();
    }

    // Nothing when it worked.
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
            return; // an older search's, cancelled or overtaken
        }
        std::expected<std::shared_ptr<SearchPage>, Failure> outcome = read(response);
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != current_request) {
                return; // the window is closing, or a newer search took over
            }
            current_request = 0;
            if (current_search != state.searches) {
                return; // a newer search is on its way to the HTTP client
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

    // On the HTTP thread: the answer to a request for an artist's page.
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
                return; // another one is on its way to the HTTP client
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

    // On the HTTP thread: a song's artist or album.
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
                return; // the window is closing, or the store changed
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

    // On the HTTP thread: the answer to a request for the names of `lookup`. Any
    // trouble that may pass (may_pass) holds them back to be asked again; any
    // other leaves them all not found (and isn't asked again).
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

    // Why `response` isn't one to read; nothing when it is.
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
        // A thread waiting on the keyring's unlock prompt could keep the
        // window frozen on screen until someone answers it. So it's let go:
        // it holds the Impl, sees `stopping` once the keyring answers, and
        // ends without calling back. main() doesn't run exit() under it
        // (token_reads_under_way()).
        if (reading_token) {
            impl_->thread.detach();
        } else {
            impl_->thread.join();
        }
    }
    // Stops the HTTP thread before the parser and the state it writes go. A
    // let-go search thread never touches `http` again: it checks `stopping`
    // first.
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
    for (const std::uint64_t id : impl_->lookup_not_found) {
        impl_->lookup_seen.erase(id);
    }
    impl_->lookup_not_found.clear();
    std::erase_if(impl_->lookup_results, [](const LookedUpSong& song) { return !song.found; });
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
        // The thread holds the Impl too, so a thread let go while it
        // waits on the keyring (~CatalogSearch) still has it.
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
        // The ids to send first, in the order given: new ones, and ones still
        // waiting that this call moves up.
        std::vector<std::uint64_t> first;
        std::unordered_set<std::uint64_t> in_first;
        for (const std::uint64_t id : ids) {
            const bool waiting = impl_->lookup_waiting.contains(id);
            if (id == 0 || (!waiting && impl_->lookup_seen.contains(id)) ||
                !in_first.insert(id).second) {
                continue; // none, asked already, or twice in this call
            }
            first.push_back(id);
        }
        if (first.empty()) {
            return;
        }
        const bool at_front = first.size() <= impl_->lookup_wanted.size() &&
                              std::equal(first.begin(), first.end(), impl_->lookup_wanted.begin());
        if (at_front) {
            return; // the usual case each frame: they're next already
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
