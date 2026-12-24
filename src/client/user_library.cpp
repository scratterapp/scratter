#include "client/user_library.hpp"

#include "client/catalog_search.hpp"
#include "credential_vault.hpp"
#include "net/developer_token.hpp"
#include "net/http_client.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>

namespace am::client {

namespace {

// Room for one API page: sized to the response body (usually well under 64 KiB)
// up to these caps, so a tiny playlist doesn't pin half a megabyte in cache.
constexpr std::size_t kMinPageArenaBytes = std::size_t{8} * 1024;
constexpr std::size_t kMaxPlaylistPageArenaBytes = std::size_t{256} * 1024;
constexpr std::size_t kMaxTrackPageArenaBytes = std::size_t{512} * 1024;
constexpr std::size_t kMaxHomeArenaBytes = std::size_t{1024} * 1024;
constexpr std::size_t kMaxCachedPlaylists = 32;

std::size_t arena_bytes_for(std::size_t body_bytes, std::size_t max_bytes) noexcept {
    // Parsed structs + copied strings are smaller than the JSON text except for
    // tiny payloads with many structs; 2x body clamped to [8 KiB, max_bytes] fits
    // on the first try in practice, and ArenaFull falls back to max_bytes.
    const std::size_t doubled = body_bytes > max_bytes / 2 ? max_bytes : body_bytes * 2;
    return std::clamp(doubled, kMinPageArenaBytes, max_bytes);
}

constexpr std::string_view kImportHint = "amapi token import <file> (docs/SETUP.md)";

void wipe_tokens(LibraryTokens& tokens) noexcept {
    net::wipe_secret(tokens.developer_token);
    net::wipe_secret(tokens.user_token);
}

bool has_tokens(const LibraryTokens& tokens) noexcept {
    return !tokens.developer_token.empty() && !tokens.user_token.empty();
}

enum class FetchKind : std::uint8_t { Playlists, Tracks };

struct Failure {
    LibraryStatus status = LibraryStatus::Failed;
    bool wipe_cached_tokens = false;
    std::string message;
};

// Checks HTTP transport / status before parsing. Returns nullopt on HTTP 200.
std::optional<Failure> check_http_status(const net::HttpResponse& response) {
    if (response.error != net::HttpError::None) {
        return Failure{.message = "No answer from Apple (" +
                                  std::string{net::to_string(response.error)} + ")"};
    }
    if (response.status == 401) {
        return Failure{.status = LibraryStatus::NoToken,
                       .wipe_cached_tokens = true,
                       .message = "Apple refused the developer token (401): it's expired, "
                                  "revoked, or wasn't signed by a MusicKit key. Save a new one "
                                  "with " +
                                  std::string{kImportHint}};
    }
    if (response.status == 403) {
        return Failure{.status = LibraryStatus::NoToken,
                       .wipe_cached_tokens = true,
                       .message = "Apple refused the sign-in token (403). Sign out and sign in "
                                  "again with an Apple Music subscription"};
    }
    if (response.status == 429) {
        return Failure{.message = "Apple says too many requests (429). Wait a moment and "
                                  "try again"};
    }
    if (response.status != 200) {
        return Failure{.message = "Apple answered HTTP " + std::to_string(response.status)};
    }
    return std::nullopt;
}

// One in-flight paginated fetch. Owned either in Impl::pending_fetches (under
// Impl::mutex) or locally on the HTTP thread inside on_response().
struct PendingFetch {
    FetchKind kind = FetchKind::Playlists;
    std::uint64_t generation = 0;
    std::string playlist_id; // Tracks only
    std::size_t pages_fetched = 0;
    std::shared_ptr<PlaylistListPage> playlists_acc;
    std::shared_ptr<PlaylistTracksPage> tracks_acc;
};

} // namespace

std::expected<LibraryTokens, std::string> library_tokens_from_keyring() {
    auto vault = pal::CredentialVault::open();
    if (!vault) {
        return std::unexpected("Can't open the keyring: " + vault.error().message());
    }
    auto dev = developer_token_from_vault(*vault);
    if (!dev) {
        return std::unexpected(std::move(dev.error()));
    }
    auto user = vault->load(pal::kMusicUserTokenSecret);
    if (!user) {
        net::wipe_secret(*dev);
        return std::unexpected("Can't read the keyring: " + user.error().message());
    }
    if (!*user || (*user)->empty()) {
        net::wipe_secret(*dev);
        return std::unexpected("Sign in with your Apple ID to view your library");
    }
    return LibraryTokens{.developer_token = std::move(*dev), .user_token = std::move(**user)};
}

bool has_item_songs(const net::HomeItem& item) noexcept {
    return item.kind != net::HomeItemKind::Station && net::valid_item_href(item.href);
}

struct UserLibrary::Impl {
    Impl(UserLibraryOptions o, LibraryTokenSource t, WakeCallback w)
        : options(std::move(o)), token_source(std::move(t)), on_change(std::move(w)) {}
    ~Impl() { wipe_tokens(tokens); }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    const UserLibraryOptions options;
    LibraryTokenSource token_source; // called on the worker thread only
    const WakeCallback on_change;

    // Guards everything below it, apart from what's marked otherwise.
    mutable std::mutex mutex;
    std::condition_variable work_changed;
    LibraryState state;
    bool stopping = false;
    bool reading_tokens = false;
    LibraryTokens tokens;

    // Work queued for the worker thread.
    bool want_playlists = false;
    std::optional<std::string> want_tracks;
    bool want_home = false;
    std::optional<std::string> want_item; // an address, for state.item_songs

    // Goes up with every clear(): a token read that began before it may bring
    // the previous account's.
    std::uint64_t sign_in = 0;

    // Monotonic generations to drop stale responses after refresh/clear/switch.
    std::uint64_t playlists_gen = 0;
    std::uint64_t tracks_gen = 0;
    net::RequestId playlists_request = 0;
    net::RequestId tracks_request = 0;
    // An answer counts only for these; there's one of each at a time.
    net::RequestId home_request = 0;
    std::chrono::steady_clock::time_point home_asked_at; // by the last refresh_home()
    net::RequestId item_request = 0;
    net::RequestId storefront_request = 0;
    // When load_storefront() may ask (again); nothing while it needn't.
    std::optional<std::chrono::steady_clock::time_point> storefront_due{
        std::chrono::steady_clock::time_point{}};
    bool want_storefront = false;
    // The songs item_request adds to, and how many pages of them have come.
    std::shared_ptr<PlaylistTracksPage> item_songs;
    std::size_t item_pages = 0;
    std::unordered_map<net::RequestId, PendingFetch> pending_fetches;
    std::unordered_map<std::string, std::shared_ptr<const PlaylistTracksPage>> tracks_cache;

    // Created on the worker thread before the first request; then `parser` is
    // used only on the HTTP thread inside on_response().
    std::optional<net::CatalogParser> parser;
    std::unique_ptr<net::HttpClient> http;
    std::thread thread;

    static inline std::atomic<int> token_reads{0};

    void wake() const {
        if (on_change) {
            on_change();
        }
    }

    // Must be called under `mutex`.
    void cancel_request(net::RequestId& id) {
        if (id != 0) {
            pending_fetches.erase(id);
            if (http) {
                http->cancel(id);
            }
            id = 0;
        }
    }

    // Must be called under `mutex`.
    void ensure_thread_locked(const std::shared_ptr<Impl>& self) {
        if (!thread.joinable()) {
            thread = std::thread([owner = self] mutable {
                const bool mid_read = owner->run();
                owner.reset();
                if (mid_read) {
                    token_reads.fetch_sub(1, std::memory_order_release);
                }
            });
        }
    }

    // Worker thread: reads tokens if needed, starts HttpClient, and dispatches
    // queued playlist / track fetches. Returns true if exiting mid token read.
    bool run() {
        std::unique_lock lock(mutex);
        for (;;) {
            work_changed.wait(lock, [&] {
                return stopping || want_playlists || want_tracks.has_value() || want_home ||
                       want_item.has_value() || want_storefront;
            });
            if (stopping) {
                return false;
            }
            const bool do_playlists = want_playlists;
            const std::optional<std::string> do_tracks = want_tracks;
            const std::uint64_t pl_gen = playlists_gen;
            const std::uint64_t tr_gen = tracks_gen;
            want_playlists = false;
            want_tracks.reset();

            if (!has_tokens(tokens)) {
                const std::uint64_t reading_for = sign_in;
                reading_tokens = true;
                token_reads.fetch_add(1, std::memory_order_relaxed);
                lock.unlock();
                auto read = token_source();
                lock.lock();
                reading_tokens = false;
                if (stopping) {
                    if (read) {
                        wipe_tokens(*read);
                    }
                    return true;
                }
                token_reads.fetch_sub(1, std::memory_order_release);
                if (sign_in != reading_for) {
                    // What was wanted before clear() is gone with it; what's
                    // wanted since is still up, and reads the tokens again.
                    if (read) {
                        wipe_tokens(*read);
                    }
                    continue;
                }
                const bool pl_stale = !do_playlists || playlists_gen != pl_gen;
                const bool tr_stale = !do_tracks || tracks_gen != tr_gen;
                // want_home and want_item stay up until they're sent, so clear() and
                // a newer fetch_item_songs() are seen here too.
                if (pl_stale && tr_stale && !want_home && !want_item && !want_storefront) {
                    if (read) {
                        wipe_tokens(*read);
                    }
                    continue;
                }
                if (!read || !has_tokens(*read)) {
                    std::string err =
                        read ? std::string{"Missing Apple Music token"} : std::move(read.error());
                    if (read) {
                        wipe_tokens(*read);
                    }
                    if (!pl_stale) {
                        state.status = LibraryStatus::NoToken;
                        state.message = err;
                        state.playlists.reset();
                    }
                    fail_wanted_home(err);
                    if (!tr_stale) {
                        state.tracks_status = TracksStatus::Failed;
                        state.tracks_message = std::move(err);
                        state.tracks.reset();
                    }
                    lock.unlock();
                    wake();
                    lock.lock();
                    continue;
                }
                wipe_tokens(tokens);
                tokens = std::move(*read);
            }

            if (!http) {
                lock.unlock();
                const std::optional<Failure> started = start_http();
                lock.lock();
                if (stopping) {
                    return false;
                }
                if (started) {
                    const bool pl_active = do_playlists && playlists_gen == pl_gen;
                    const bool tr_active = do_tracks && tracks_gen == tr_gen;
                    if (pl_active) {
                        state.status = LibraryStatus::Failed;
                        state.message = started->message;
                        state.playlists.reset();
                    }
                    if (tr_active) {
                        state.tracks_status = TracksStatus::Failed;
                        state.tracks_message = started->message;
                        state.tracks.reset();
                    }
                    const bool home_active = fail_wanted_home(started->message);
                    if (pl_active || tr_active || home_active) {
                        lock.unlock();
                        wake();
                        lock.lock();
                    }
                    continue;
                }
            }

            send_wanted_home();
            if (do_playlists && playlists_gen == pl_gen && has_tokens(tokens)) {
                cancel_request(playlists_request);
                PendingFetch fetch;
                fetch.kind = FetchKind::Playlists;
                fetch.generation = pl_gen;
                fetch.playlists_acc = std::make_shared<PlaylistListPage>();
                playlists_request = http->get(net::library_playlists_request(
                    tokens.developer_token, tokens.user_token, options.page_limit, options.origin));
                pending_fetches.emplace(playlists_request, std::move(fetch));
            }
            if (do_tracks && tracks_gen == tr_gen && has_tokens(tokens)) {
                cancel_request(tracks_request);
                auto req = net::library_playlist_tracks_request(tokens.developer_token,
                                                                tokens.user_token, *do_tracks,
                                                                options.page_limit, options.origin);
                if (!req) {
                    state.tracks_status = TracksStatus::Failed;
                    state.tracks_message = "Invalid playlist id";
                    state.tracks.reset();
                    lock.unlock();
                    wake();
                    lock.lock();
                } else {
                    PendingFetch fetch;
                    fetch.kind = FetchKind::Tracks;
                    fetch.generation = tr_gen;
                    fetch.playlist_id = *do_tracks;
                    fetch.tracks_acc = std::make_shared<PlaylistTracksPage>();
                    fetch.tracks_acc->playlist_id = *do_tracks;
                    tracks_request = http->get(std::move(*req));
                    pending_fetches.emplace(tracks_request, std::move(fetch));
                }
            }
        }
    }

    // Must be called under `mutex`. What the Home page wants can't be sent;
    // true when it wanted something.
    bool fail_wanted_home(const std::string& why) {
        const bool wanted = want_home || want_item;
        if (std::exchange(want_storefront, false)) {
            retry_storefront();
        }
        if (std::exchange(want_home, false)) {
            state.home.status = FetchStatus::Failed;
            state.home.message = why;
        }
        if (std::exchange(want_item, std::nullopt)) {
            state.item_songs.status = FetchStatus::Failed;
            state.item_songs.message = why;
        }
        return wanted;
    }

    // Must be called under `mutex`, with `http` there.
    void send_wanted_home() {
        if (!has_tokens(tokens)) {
            return;
        }
        if (std::exchange(want_storefront, false)) {
            storefront_request = http->get(
                net::storefront_request(tokens.developer_token, tokens.user_token, options.origin));
        }
        if (std::exchange(want_home, false)) {
            home_request = http->get(net::recommendations_request(
                tokens.developer_token, tokens.user_token, options.origin));
        }
        if (const auto href = std::exchange(want_item, std::nullopt)) {
            // fetch_item_songs() checked the address.
            if (auto request = net::item_tracks_request(tokens.developer_token, tokens.user_token,
                                                        *href, options.origin)) {
                item_request = http->get(std::move(*request));
                item_songs = std::make_shared<PlaylistTracksPage>();
                item_pages = 0;
            }
        }
    }

    // On the HTTP thread. True when `response` was for the Home page.
    bool on_home_response(const net::HttpResponse& response) {
        bool is_home = false;
        std::shared_ptr<PlaylistTracksPage> songs;
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id == 0 ||
                (response.id != home_request && response.id != item_request)) {
                return false;
            }
            is_home = response.id == home_request;
            if (!is_home) {
                songs = std::move(item_songs);
            }
        }

        std::optional<Failure> failure = check_http_status(response);
        auto page = std::make_shared<HomePage>();
        std::string next;
        if (!failure) {
            auto parsed = is_home ? parse_home(response.body, *page)
                                  : append_tracks_page(response.body, *songs);
            if (!parsed) {
                failure = parsed.error();
            } else {
                next = std::move(*parsed); // always empty for the Home page
            }
        }

        {
            const std::scoped_lock lock(mutex);
            // Cleared or replaced while it was being read.
            if (stopping || response.id != (is_home ? home_request : item_request)) {
                return true;
            }
            (is_home ? home_request : item_request) = 0;
            if (!failure && !next.empty() && ++item_pages < options.max_pages) {
                auto request = net::item_next_request(tokens.developer_token, tokens.user_token,
                                                      next, options.origin);
                if (request && has_tokens(tokens)) {
                    item_request = http->get(std::move(*request));
                    item_songs = std::move(songs);
                    return true;
                }
                failure =
                    Failure{.message = request ? "The sign-in token was cleared; try again"
                                               : "Can't read Apple's answer (invalid next link)"};
            }
            if (failure && failure->wipe_cached_tokens) {
                wipe_tokens(tokens);
            }
            FetchStatus& status = is_home ? state.home.status : state.item_songs.status;
            std::string& message = is_home ? state.home.message : state.item_songs.message;
            status = failure ? FetchStatus::Failed : FetchStatus::Ready;
            message = failure ? std::move(failure->message) : std::string{};
            if (!failure && is_home) {
                state.home.page = std::move(page);
            } else if (!failure) {
                state.item_songs.songs = std::move(songs);
            }
        }
        wake();
        return true;
    }

    std::expected<std::string, Failure> parse_home(std::span<const std::byte> body,
                                                   HomePage& page) {
        std::size_t size = arena_bytes_for(body.size(), kMaxHomeArenaBytes);
        for (;;) {
            auto arena = common::LinearArena::create(size);
            if (!arena) {
                return std::unexpected(Failure{.message = "Out of memory for the Home page"});
            }
            const auto parsed = parser->parse_recommendations(body, *arena);
            if (!parsed) {
                if (parsed.error() == net::ParseError::ArenaFull && size < kMaxHomeArenaBytes) {
                    size = kMaxHomeArenaBytes;
                    continue;
                }
                return std::unexpected(
                    Failure{.message = "Can't read Apple's answer (" +
                                       std::string{net::to_string(parsed.error())} + ")"});
            }
            page.groups = *parsed;
            page.arenas.push_back(std::move(*arena));
            return std::string{};
        }
    }

    std::optional<Failure> start_http() {
        auto made = net::CatalogParser::create();
        if (!made) {
            return Failure{.message = "Out of memory for the library"};
        }
        parser.emplace(std::move(*made));
        auto client = net::HttpClient::create(
            [this](const net::HttpResponse& response) { on_response(response); });
        if (!client) {
            return Failure{.message = "Can't start HTTP: " + client.error().message()};
        }
        const std::scoped_lock lock(mutex);
        http = std::move(*client);
        return std::nullopt;
    }

    // Must be called under `mutex`.
    void retry_storefront() {
        storefront_due = std::chrono::steady_clock::now() + kStorefrontRetry;
    }

    // On the HTTP thread. True when `response` is the storefront's.
    bool on_storefront_response(const net::HttpResponse& response) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id == 0 || response.id != storefront_request) {
                return false;
            }
        }
        std::string found;
        if (!check_http_status(response)) {
            if (auto arena = common::LinearArena::create(
                    arena_bytes_for(response.body.size(), kMaxHomeArenaBytes))) {
                found = parser->parse_storefront(response.body, *arena).value_or("");
            }
        }
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != storefront_request) {
                return true; // signed out while it was being read
            }
            storefront_request = 0;
            if (found.empty()) {
                // Only the search's store depends on it, so nothing is shown.
                retry_storefront();
                return true;
            }
            state.storefront = std::move(found);
        }
        wake();
        return true;
    }

    // On the HTTP thread.
    void on_response(const net::HttpResponse& response) {
        if (on_storefront_response(response) || on_home_response(response)) {
            return;
        }
        PendingFetch fetch;
        {
            const std::scoped_lock lock(mutex);
            if (stopping) {
                return;
            }
            const auto it = pending_fetches.find(response.id);
            if (it == pending_fetches.end()) {
                return;
            }
            fetch = std::move(it->second);
            pending_fetches.erase(it);
            if (fetch.kind == FetchKind::Playlists) {
                if (playlists_request == response.id) {
                    playlists_request = 0;
                }
                if (fetch.generation != playlists_gen) {
                    return;
                }
            } else {
                if (tracks_request == response.id) {
                    tracks_request = 0;
                }
                if (fetch.generation != tracks_gen) {
                    return;
                }
            }
        }

        // Apple returns HTTP 404 for an empty library playlist's /tracks
        // endpoint on the first page; treat that as an empty track list.
        if (fetch.kind == FetchKind::Tracks && fetch.pages_fetched == 0 &&
            response.error == net::HttpError::None && response.status == 404) {
            publish_tracks(fetch);
            return;
        }

        if (const std::optional<Failure> http_problem = check_http_status(response)) {
            publish_failure(fetch, *http_problem);
            return;
        }

        std::string next_path;
        if (fetch.kind == FetchKind::Playlists) {
            auto parsed = append_playlists_page(response.body, *fetch.playlists_acc);
            if (!parsed) {
                publish_failure(fetch, std::move(parsed.error()));
                return;
            }
            next_path = std::move(*parsed);
        } else {
            auto parsed = append_tracks_page(response.body, *fetch.tracks_acc);
            if (!parsed) {
                publish_failure(fetch, std::move(parsed.error()));
                return;
            }
            next_path = std::move(*parsed);
        }
        ++fetch.pages_fetched;

        if (!next_path.empty() && fetch.pages_fetched < options.max_pages) {
            if (!net::valid_library_next(next_path)) {
                publish_failure(
                    fetch, Failure{.message = "Can't read Apple's answer (invalid next link)"});
                return;
            }
            {
                const std::scoped_lock lock(mutex);
                if (stopping || !http) {
                    return;
                }
                const bool stale = fetch.kind == FetchKind::Playlists
                                       ? fetch.generation != playlists_gen
                                       : fetch.generation != tracks_gen;
                if (stale) {
                    return;
                }
                if (has_tokens(tokens)) {
                    auto req =
                        net::library_next_request(tokens.developer_token, tokens.user_token,
                                                  next_path, options.page_limit, options.origin);
                    if (!req) {
                        // valid_library_next() above already passed.
                        return;
                    }
                    const net::RequestId next_id = http->get(std::move(*req));
                    if (fetch.kind == FetchKind::Playlists) {
                        playlists_request = next_id;
                    } else {
                        tracks_request = next_id;
                    }
                    pending_fetches.emplace(next_id, std::move(fetch));
                    return;
                }
            }
            publish_failure(fetch, Failure{.status = LibraryStatus::NoToken,
                                           .wipe_cached_tokens = false,
                                           .message = "The sign-in token was cleared; try again"});
            return;
        }

        if (fetch.kind == FetchKind::Playlists) {
            publish_playlists(fetch);
        } else {
            publish_tracks(fetch);
        }
    }

    std::expected<std::string, Failure> append_playlists_page(std::span<const std::byte> body,
                                                              PlaylistListPage& page) {
        std::size_t size = arena_bytes_for(body.size(), kMaxPlaylistPageArenaBytes);
        for (;;) {
            auto arena = common::LinearArena::create(size);
            if (!arena) {
                return std::unexpected(Failure{.message = "Out of memory for the playlists"});
            }
            const auto parsed = parser->parse_playlist_list(body, *arena);
            if (!parsed) {
                if (parsed.error() == net::ParseError::ArenaFull &&
                    size < kMaxPlaylistPageArenaBytes) {
                    size = kMaxPlaylistPageArenaBytes;
                    continue;
                }
                return std::unexpected(
                    Failure{.message = "Can't read Apple's answer (" +
                                       std::string{net::to_string(parsed.error())} + ")"});
            }
            std::string next{parsed->next};
            page.arenas.push_back(std::move(*arena));
            page.playlists.insert(page.playlists.end(), parsed->playlists.begin(),
                                  parsed->playlists.end());
            return next;
        }
    }

    std::expected<std::string, Failure> append_tracks_page(std::span<const std::byte> body,
                                                           PlaylistTracksPage& page) {
        std::size_t size = arena_bytes_for(body.size(), kMaxTrackPageArenaBytes);
        for (;;) {
            auto arena = common::LinearArena::create(size);
            if (!arena) {
                return std::unexpected(Failure{.message = "Out of memory for the songs"});
            }
            const auto parsed = parser->parse_song_list(body, *arena);
            if (!parsed) {
                if (parsed.error() == net::ParseError::ArenaFull &&
                    size < kMaxTrackPageArenaBytes) {
                    size = kMaxTrackPageArenaBytes;
                    continue;
                }
                return std::unexpected(
                    Failure{.message = "Can't read Apple's answer (" +
                                       std::string{net::to_string(parsed.error())} + ")"});
            }
            std::string next{parsed->next};
            page.arenas.push_back(std::move(*arena));
            page.tracks.insert(page.tracks.end(), parsed->songs.begin(), parsed->songs.end());
            return next;
        }
    }

    void publish_playlists(PendingFetch& fetch) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping || fetch.generation != playlists_gen) {
                return;
            }
            state.status = LibraryStatus::Ready;
            state.message.clear();
            state.playlists = std::move(fetch.playlists_acc);
        }
        wake();
    }

    void publish_tracks(PendingFetch& fetch) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping || fetch.generation != tracks_gen) {
                return;
            }
            std::shared_ptr<const PlaylistTracksPage> ready = std::move(fetch.tracks_acc);
            if (tracks_cache.size() >= kMaxCachedPlaylists &&
                !tracks_cache.contains(fetch.playlist_id)) {
                tracks_cache.clear();
            }
            tracks_cache.insert_or_assign(fetch.playlist_id, ready);
            state.tracks_status = TracksStatus::Ready;
            state.tracks_message.clear();
            state.tracks = std::move(ready);
        }
        wake();
    }

    void publish_failure(const PendingFetch& fetch, Failure failure) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping) {
                return;
            }
            const bool stale = fetch.kind == FetchKind::Playlists
                                   ? fetch.generation != playlists_gen
                                   : fetch.generation != tracks_gen;
            if (stale) {
                return;
            }
            if (failure.wipe_cached_tokens) {
                wipe_tokens(tokens);
            }
            if (fetch.kind == FetchKind::Playlists) {
                state.status = failure.status;
                state.message = std::move(failure.message);
                state.playlists.reset();
            } else {
                state.tracks_status = TracksStatus::Failed;
                state.tracks_message = std::move(failure.message);
                state.tracks.reset();
            }
        }
        wake();
    }
};

UserLibrary::UserLibrary(UserLibraryOptions options, LibraryTokenSource tokens,
                         WakeCallback on_change)
    : impl_(std::make_shared<Impl>(std::move(options), std::move(tokens), std::move(on_change))) {}

UserLibrary::~UserLibrary() {
    bool reading = false;
    {
        const std::scoped_lock lock(impl_->mutex);
        impl_->stopping = true;
        reading = impl_->reading_tokens;
    }
    impl_->work_changed.notify_all();
    if (impl_->thread.joinable()) {
        if (reading) {
            impl_->thread.detach();
        } else {
            impl_->thread.join();
        }
    }
    std::unique_ptr<net::HttpClient> http;
    {
        const std::scoped_lock lock(impl_->mutex);
        http = std::move(impl_->http);
        impl_->pending_fetches.clear();
    }
    http.reset();
}

bool UserLibrary::token_reads_under_way() noexcept {
    return Impl::token_reads.load(std::memory_order_acquire) != 0;
}

void UserLibrary::load() {
    {
        const std::scoped_lock lock(impl_->mutex);
        if (impl_->state.status != LibraryStatus::Idle) {
            return;
        }
        ++impl_->playlists_gen;
        impl_->cancel_request(impl_->playlists_request);
        impl_->state.status = LibraryStatus::Loading;
        impl_->state.message.clear();
        impl_->want_playlists = true;
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
}

void UserLibrary::refresh() {
    {
        const std::scoped_lock lock(impl_->mutex);
        ++impl_->playlists_gen;
        ++impl_->tracks_gen;
        impl_->cancel_request(impl_->playlists_request);
        impl_->cancel_request(impl_->tracks_request);
        impl_->tracks_cache.clear();
        impl_->want_tracks.reset();
        impl_->state.status = LibraryStatus::Loading;
        impl_->state.message.clear();
        impl_->state.playlists.reset();
        impl_->state.tracks_status = TracksStatus::Idle;
        impl_->state.tracks_message.clear();
        impl_->state.tracks.reset();
        impl_->want_playlists = true;
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
}

void UserLibrary::open_playlist(std::string_view playlist_id) {
    if (playlist_id.empty()) {
        return;
    }
    bool notify = false;
    {
        const std::scoped_lock lock(impl_->mutex);
        if (impl_->state.open_playlist_id == playlist_id &&
            (impl_->state.tracks_status == TracksStatus::Loading ||
             impl_->state.tracks_status == TracksStatus::Ready)) {
            return;
        }
        ++impl_->tracks_gen;
        impl_->cancel_request(impl_->tracks_request);
        impl_->state.open_playlist_id = std::string{playlist_id};
        if (const auto cached = impl_->tracks_cache.find(impl_->state.open_playlist_id);
            cached != impl_->tracks_cache.end()) {
            impl_->want_tracks.reset();
            impl_->state.tracks_status = TracksStatus::Ready;
            impl_->state.tracks_message.clear();
            impl_->state.tracks = cached->second;
            return;
        }
        impl_->state.tracks_status = TracksStatus::Loading;
        impl_->state.tracks_message.clear();
        impl_->state.tracks.reset();
        impl_->want_tracks = impl_->state.open_playlist_id;
        impl_->ensure_thread_locked(impl_);
        notify = true;
    }
    if (notify) {
        impl_->work_changed.notify_one();
    }
}

void UserLibrary::load_storefront() {
    {
        const std::scoped_lock lock(impl_->mutex);
        if (!impl_->storefront_due || std::chrono::steady_clock::now() < *impl_->storefront_due) {
            return;
        }
        impl_->storefront_due.reset();
        impl_->want_storefront = true;
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
}

void UserLibrary::load_home() {
    {
        const std::scoped_lock lock(impl_->mutex);
        if (impl_->state.home.status != FetchStatus::Idle) {
            return;
        }
    }
    refresh_home();
}

void UserLibrary::refresh_home() {
    {
        const std::scoped_lock lock(impl_->mutex);
        impl_->cancel_request(impl_->home_request);
        impl_->state.home.status = FetchStatus::Loading;
        impl_->state.home.message.clear();
        impl_->want_home = true;
        impl_->home_asked_at = std::chrono::steady_clock::now();
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
}

void UserLibrary::refresh_home_older_than(std::chrono::steady_clock::duration age) {
    {
        const std::scoped_lock lock(impl_->mutex);
        const FetchStatus status = impl_->state.home.status;
        if (status == FetchStatus::Idle || status == FetchStatus::Loading ||
            std::chrono::steady_clock::now() - impl_->home_asked_at < age) {
            return;
        }
    }
    refresh_home();
}

std::uint64_t UserLibrary::fetch_item_songs(std::string_view href) {
    std::uint64_t id = 0;
    {
        const std::scoped_lock lock(impl_->mutex);
        impl_->cancel_request(impl_->item_request);
        impl_->want_item.reset();
        id = impl_->state.item_songs.id + 1;
        impl_->state.item_songs = {
            .id = id, .status = FetchStatus::Loading, .message = {}, .songs = {}};
        if (!net::valid_item_href(href)) {
            impl_->state.item_songs.status = FetchStatus::Failed;
            impl_->state.item_songs.message = "Apple didn't say where its songs are";
            return id;
        }
        impl_->want_item = std::string{href};
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
    return id;
}

void UserLibrary::clear() {
    bool changed = false;
    {
        const std::scoped_lock lock(impl_->mutex);
        ++impl_->sign_in;
        ++impl_->playlists_gen;
        ++impl_->tracks_gen;
        impl_->cancel_request(impl_->playlists_request);
        impl_->cancel_request(impl_->tracks_request);
        impl_->cancel_request(impl_->home_request);
        impl_->cancel_request(impl_->item_request);
        impl_->want_playlists = false;
        impl_->want_tracks.reset();
        impl_->want_home = false;
        impl_->want_item.reset();
        impl_->cancel_request(impl_->storefront_request);
        impl_->want_storefront = false;
        impl_->storefront_due.emplace();
        impl_->tracks_cache.clear();
        wipe_tokens(impl_->tokens);
        changed =
            impl_->state.status != LibraryStatus::Idle ||
            impl_->state.tracks_status != TracksStatus::Idle || impl_->state.playlists != nullptr ||
            impl_->state.tracks != nullptr || !impl_->state.open_playlist_id.empty() ||
            !impl_->state.message.empty() || !impl_->state.tracks_message.empty() ||
            impl_->state.home.status != FetchStatus::Idle || !impl_->state.storefront.empty() ||
            impl_->state.item_songs.status != FetchStatus::Idle;
        const std::uint64_t item_id = impl_->state.item_songs.id;
        impl_->state = LibraryState{};
        impl_->state.item_songs.id = item_id; // ids never come twice
    }
    if (changed) {
        impl_->wake();
    }
}

LibraryState UserLibrary::state() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->state;
}

} // namespace am::client
