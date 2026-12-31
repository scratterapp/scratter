#include "client/user_library.hpp"

#include "client/access_text.hpp"

#include "client/catalog_search.hpp"
#include "net/developer_token.hpp"
#include "net/http_client.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace am::client {

namespace {

// Room for one API page: sized to the response body (usually well under 64 KiB)
// up to these caps, so a tiny playlist doesn't pin half a megabyte in cache.
constexpr std::size_t kMinPageArenaBytes = std::size_t{8} * 1024;
constexpr std::size_t kMaxPlaylistPageArenaBytes = std::size_t{256} * 1024;
constexpr std::size_t kMaxTrackPageArenaBytes = std::size_t{512} * 1024;
constexpr std::size_t kMaxAlbumPageArenaBytes = std::size_t{256} * 1024;
constexpr std::size_t kMaxHomeArenaBytes = std::size_t{1024} * 1024;
constexpr std::size_t kMaxCachedPlaylists = 32;

std::size_t arena_bytes_for(std::size_t body_bytes, std::size_t max_bytes) noexcept {
    // Parsed structs + copied strings are smaller than the JSON text except for
    // tiny payloads with many structs; 2x body clamped to [8 KiB, max_bytes] fits
    // on the first try in practice, and ArenaFull falls back to max_bytes.
    const std::size_t doubled = body_bytes > max_bytes / 2 ? max_bytes : body_bytes * 2;
    return std::clamp(doubled, kMinPageArenaBytes, max_bytes);
}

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
                       .message = std::string{access_refused_text()}};
    }
    if (response.status == 403) {
        return Failure{.status = LibraryStatus::NoToken,
                       .wipe_cached_tokens = true,
                       .message = "Apple refused the sign-in (403). Sign out and sign in "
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

// Why Apple's answer to an add means it didn't happen, in a few words.
std::string not_added_reason(const net::HttpResponse& response, std::string_view not_found) {
    if (response.error != net::HttpError::None) {
        return "couldn't reach Apple (" + std::string{net::to_string(response.error)} + ")";
    }
    switch (response.status) {
    case 401:
        return downloads_token() ? "Couldn't get access to Apple Music"
                                 : "Apple refused the developer token (401)";
    case 403:
        return "Apple didn't allow it (403)";
    case 404:
        return "Apple can't find " + std::string{not_found} + " (404)";
    case 429:
        return "too many requests (429), wait a moment";
    default:
        return "Apple answered HTTP " + std::to_string(response.status);
    }
}

// What came instead of an answer that says whether it happened.
std::string unclear_reason(const net::HttpResponse& response) {
    return response.error != net::HttpError::None ? std::string{net::to_string(response.error)}
                                                  : "HTTP " + std::to_string(response.status);
}

// Apple takes longer over a playlist with many songs than over one song.
constexpr std::chrono::seconds kManySongsTimeout{60};

// What save() was asked for.
struct WantedSave {
    net::SaveTo to = net::SaveTo::Library;
    net::CatalogKind kind = net::CatalogKind::Song;
    std::string catalog_id;
};

// A song waiting for the worker thread to add it, to a playlist or to a new one,
// or something to save.
struct WantedAdd {
    std::uint64_t id = 0;
    std::string playlist_id; // empty: a new playlist
    std::string new_name{};  // the new one's name
    std::vector<std::uint64_t> songs{};
    std::vector<std::uint64_t> to_ask{}; // which of `songs` Apple may not have, each once
    std::size_t asked = 0;               // how many of those, from the first, have an answer
    std::optional<WantedSave> save{};    // then none of the above but `id`
};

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

std::expected<LibraryTokens, std::string>
library_tokens_from_keyring(std::string_view user_service, std::string_view developer_service,
                            std::stop_token stop) {
    auto developer_vault = pal::CredentialVault::open(developer_service);
    if (!developer_vault) {
        return std::unexpected("Can't open the keyring: " + developer_vault.error().message());
    }
    auto vault = pal::CredentialVault::open(user_service);
    if (!vault) {
        return std::unexpected("Can't open the keyring: " + vault.error().message());
    }
    // First, so someone signed out isn't kept waiting for a token still being downloaded.
    auto user = vault->load(pal::kMusicUserTokenSecret);
    if (!user) {
        return std::unexpected("Can't read the keyring: " + user.error().message());
    }
    if (!*user || (*user)->empty()) {
        return std::unexpected("Sign in with your Apple ID to view your library");
    }
    auto dev = developer_token_from_vault(*developer_vault, {.stop = std::move(stop)});
    if (!dev) {
        net::wipe_secret(**user);
        return std::unexpected(std::move(dev.error()));
    }
    return LibraryTokens{.developer_token = std::move(*dev), .user_token = std::move(**user)};
}

LibraryTokenSource keyring_token_source(std::string user_service, std::string developer_service) {
    return [user = std::move(user_service),
            developer = std::move(developer_service)](std::stop_token stop) {
        return library_tokens_from_keyring(user, developer, std::move(stop));
    };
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
    std::condition_variable add_done; // state.add isn't Adding any more
    LibraryState state;
    bool stopping = false;
    std::stop_source stop; // for token_source()
    bool reading_tokens = false;
    LibraryTokens tokens;

    // Work queued for the worker thread.
    bool want_playlists = false;
    std::optional<std::string> want_tracks;
    std::optional<WantedAdd> want_add;

    // The add under way (state.add.status is Adding): where it goes (empty for
    // a new playlist), and its request once it's sent.
    std::string add_playlist_id;
    bool add_many = false;              // a new playlist with more than one song
    std::optional<WantedSave> add_save; // it's a save(), not one of those
    net::RequestId add_request = 0;
    // Before that, the question which of a new playlist's songs Apple has, and the add it's for.
    net::RequestId check_request = 0;
    std::optional<WantedAdd> add_checked;

    bool want_home = false;

    // One fetch of a playlist's or album's songs, for each ItemUse.
    struct ItemFetch {
        std::optional<std::string> want; // its address, until it's sent
        net::RequestId request = 0;
        std::shared_ptr<PlaylistTracksPage> songs; // what `request` adds to
        std::size_t pages = 0;                     // how many pages of them have come
    };
    std::array<ItemFetch, 3> items;

    // Must be called under `mutex`.
    ItemSongs& item_state(std::size_t use) {
        switch (static_cast<ItemUse>(use)) {
        case ItemUse::Play:
            break;
        case ItemUse::Queue:
            return state.queued_songs;
        case ItemUse::Show:
            return state.shown_songs;
        }
        return state.item_songs;
    }
    bool wants_item() const {
        return std::ranges::any_of(items, [](const ItemFetch& f) { return f.want.has_value(); });
    }

    // The fetch of the library's albums.
    bool want_albums = false;
    net::RequestId albums_request = 0;
    std::shared_ptr<AlbumListPage> albums_so_far; // what albums_request adds to
    std::size_t albums_pages = 0;                 // how many pages have come

    // Must be called under `mutex`.
    bool wants_home() const { return want_home || want_albums || wants_item(); }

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
    net::RequestId recent_request = 0;
    net::RequestId storefront_request = 0;
    // When load_storefront() may ask (again); nothing while it needn't.
    std::optional<std::chrono::steady_clock::time_point> storefront_due{
        std::chrono::steady_clock::time_point{}};
    bool want_storefront = false;
    std::unordered_map<net::RequestId, PendingFetch> pending_fetches;
    std::unordered_map<std::string, std::shared_ptr<const PlaylistTracksPage>> tracks_cache;
    // Playlists a song was added to that have at least one: a 404 for their
    // songs doesn't mean they're empty.
    std::unordered_set<std::string> not_empty;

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
    [[nodiscard]] bool adding(const std::optional<WantedAdd>& add) const {
        return add && state.add.id == add->id && state.add.status == SongAddStatus::Adding;
    }

    // Must be called under `mutex`.
    void finish_add(SongAddStatus status, std::string message = {}) {
        state.add.status = status;
        state.add.message = std::move(message);
        add_request = 0;
        cancel_request(check_request);
        add_checked.reset();
        add_playlist_id.clear();
        add_save.reset();
        add_many = false;
        want_add.reset();
        add_done.notify_all();
    }

    // Must be called under `mutex`. Fetches the playlists again, if they were
    // asked for; the ones shown stay until the new ones are here.
    void reload_playlists() {
        if (state.status == LibraryStatus::Idle) {
            return;
        }
        ++playlists_gen;
        cancel_request(playlists_request);
        if (state.status != LibraryStatus::Ready) {
            state.status = LibraryStatus::Loading;
            state.message.clear();
        }
        want_playlists = true;
    }

    // Must be called under `mutex`. The ones shown stay until the new ones are
    // here.
    void reload_albums() {
        cancel_request(albums_request);
        state.albums.status = FetchStatus::Loading;
        state.albums.message.clear();
        want_albums = true;
    }

    // Must be called under `mutex`. Songs already shown (a playlist fetched
    // again after an add) stay when the new ones can't be had.
    void fail_tracks(std::string message) {
        if (state.tracks_status == TracksStatus::Ready) {
            return;
        }
        state.tracks_status = TracksStatus::Failed;
        state.tracks_message = std::move(message);
        state.tracks.reset();
    }

    // Must be called under `mutex`. Forgets the songs of `playlist_id`, and
    // fetches them again when it's the open one.
    void reload_tracks(const std::string& playlist_id) {
        if (state.add.status == SongAddStatus::Added ||
            (state.open_playlist_id == playlist_id && state.tracks &&
             !state.tracks->tracks.empty())) {
            not_empty.insert(playlist_id);
        }
        tracks_cache.erase(playlist_id);
        if (state.open_playlist_id != playlist_id || state.tracks_status == TracksStatus::Idle) {
            return;
        }
        ++tracks_gen;
        cancel_request(tracks_request);
        if (state.tracks_status != TracksStatus::Ready) {
            state.tracks_status = TracksStatus::Loading;
            state.tracks_message.clear();
        }
        want_tracks = playlist_id;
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
    // queued playlist / track fetches and adds. Returns true if exiting mid token read.
    bool run() {
        std::unique_lock lock(mutex);
        for (;;) {
            work_changed.wait(lock, [&] {
                return stopping || want_playlists || want_tracks.has_value() ||
                       want_add.has_value() || wants_home() || want_storefront;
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
            const std::optional<WantedAdd> do_add = std::exchange(want_add, std::nullopt);

            if (!has_tokens(tokens)) {
                const std::uint64_t reading_for = sign_in;
                reading_tokens = true;
                token_reads.fetch_add(1, std::memory_order_relaxed);
                lock.unlock();
                auto read = token_source(stop.get_token());
                lock.lock();
                reading_tokens = false;
                if (stopping) {
                    work_changed.notify_all();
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
                // want_home, want_albums and the items wanted stay up until they're sent, so
                // clear() and a newer fetch_item_songs() are seen here too.
                if (pl_stale && tr_stale && !adding(do_add) && !wants_home() && !want_storefront) {
                    if (read) {
                        wipe_tokens(*read);
                    }
                    continue;
                }
                if (!read || !has_tokens(*read)) {
                    std::string err =
                        read ? std::string{"Sign in with your Apple ID to view your library"}
                             : std::move(read.error());
                    if (read) {
                        wipe_tokens(*read);
                    }
                    if (!pl_stale) {
                        state.status = LibraryStatus::NoToken;
                        state.message = err;
                        state.playlists.reset();
                    }
                    if (adding(do_add)) {
                        finish_add(SongAddStatus::NotAdded, err);
                    }
                    fail_wanted_home(err);
                    if (!tr_stale) {
                        fail_tracks(std::move(err));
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
                    const bool add_active = adding(do_add);
                    if (pl_active) {
                        state.status = LibraryStatus::Failed;
                        state.message = started->message;
                        state.playlists.reset();
                    }
                    if (tr_active) {
                        fail_tracks(started->message);
                    }
                    if (add_active) {
                        finish_add(SongAddStatus::NotAdded, started->message);
                    }
                    const bool home_active = fail_wanted_home(started->message);
                    if (pl_active || tr_active || add_active || home_active) {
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
            if (adding(do_add) && ask_which_exist(*do_add)) {
                // sent once Apple has said which songs it has
            } else if (adding(do_add) && !do_add->save && do_add->songs.empty()) {
                finish_add(SongAddStatus::NotAdded, "Apple Music no longer has any of the songs");
                lock.unlock();
                wake();
                lock.lock();
            } else if (adding(do_add)) {
                std::vector<std::string> ids; // what `tracks` points into
                std::vector<net::TrackRef> tracks;
                ids.reserve(do_add->songs.size());
                tracks.reserve(do_add->songs.size());
                for (const std::uint64_t song : do_add->songs) {
                    ids.push_back(std::to_string(song));
                    tracks.push_back({.id = ids.back(), .kind = net::TrackKind::CatalogSong});
                }
                std::expected<net::HttpRequest, net::HttpError> req =
                    std::unexpected(net::HttpError::BadRequest);
                if (has_tokens(tokens) && do_add->save) {
                    req = net::save_request(
                        tokens.developer_token, tokens.user_token, do_add->save->to,
                        {.kind = do_add->save->kind, .id = do_add->save->catalog_id},
                        options.origin);
                } else if (has_tokens(tokens)) {
                    req = do_add->playlist_id.empty()
                              ? net::create_playlist_request(tokens.developer_token,
                                                             tokens.user_token, do_add->new_name,
                                                             tracks, options.origin)
                              : net::add_playlist_tracks_request(
                                    tokens.developer_token, tokens.user_token, do_add->playlist_id,
                                    tracks, options.origin);
                }
                if (req && tracks.size() > 1) {
                    req->timeout = kManySongsTimeout;
                }
                if (req) {
                    add_request = http->post(std::move(*req));
                } else {
                    finish_add(SongAddStatus::NotAdded, "the request couldn't be made");
                    lock.unlock();
                    wake();
                    lock.lock();
                }
            }
            if (do_tracks && tracks_gen == tr_gen && has_tokens(tokens)) {
                cancel_request(tracks_request);
                auto req = *do_tracks == kLibrarySongsId
                               ? std::expected<net::HttpRequest,
                                               net::HttpError>{net::library_songs_request(
                                     tokens.developer_token, tokens.user_token, options.page_limit,
                                     options.origin)}
                               : net::library_playlist_tracks_request(
                                     tokens.developer_token, tokens.user_token, *do_tracks,
                                     options.page_limit, options.origin);
                if (!req) {
                    fail_tracks("Invalid playlist id");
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

    // Must be called under `mutex`. What the Home page and the albums want
    // can't be sent; true when they wanted something.
    bool fail_wanted_home(const std::string& why) {
        const bool wanted = wants_home();
        if (std::exchange(want_storefront, false)) {
            retry_storefront();
        }
        if (std::exchange(want_home, false)) {
            state.home.status = FetchStatus::Failed;
            state.home.message = why;
            state.home.recent_loading = false;
            state.home.recent.reset();
        }
        if (std::exchange(want_albums, false)) {
            state.albums.status = FetchStatus::Failed;
            state.albums.message = why;
        }
        for (std::size_t use = 0; use < items.size(); ++use) {
            if (std::exchange(items[use].want, std::nullopt)) {
                item_state(use).status = FetchStatus::Failed;
                item_state(use).message = why;
            }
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
            recent_request = http->get(net::recently_played_request(
                tokens.developer_token, tokens.user_token, options.origin));
        }
        if (std::exchange(want_albums, false)) {
            albums_request = http->get(net::library_albums_request(
                tokens.developer_token, tokens.user_token, options.page_limit, options.origin));
            albums_so_far = std::make_shared<AlbumListPage>();
            albums_pages = 0;
        }
        for (ItemFetch& item : items) {
            if (const auto href = std::exchange(item.want, std::nullopt)) {
                // fetch_item_songs() checked the address.
                if (auto request = net::item_tracks_request(
                        tokens.developer_token, tokens.user_token, *href, options.origin)) {
                    item.request = http->get(std::move(*request));
                    item.songs = std::make_shared<PlaylistTracksPage>();
                    item.pages = 0;
                }
            }
        }
    }

    // On the HTTP thread. True when `response` was for the Home page.
    bool on_home_response(const net::HttpResponse& response) {
        bool is_home = false;
        std::size_t use = 0; // which of `items`, when not the Home page
        std::shared_ptr<PlaylistTracksPage> songs;
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id == 0) {
                return false;
            }
            is_home = response.id == home_request;
            if (!is_home) {
                while (use < items.size() && items[use].request != response.id) {
                    ++use;
                }
                if (use == items.size()) {
                    return false;
                }
                songs = std::move(items[use].songs);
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
            net::RequestId& current = is_home ? home_request : items[use].request;
            if (stopping || response.id != current) {
                return true;
            }
            current = 0;
            if (!failure && !next.empty() && ++items[use].pages < options.max_pages) {
                auto request = net::item_next_request(tokens.developer_token, tokens.user_token,
                                                      next, options.origin);
                if (request && has_tokens(tokens)) {
                    items[use].request = http->get(std::move(*request));
                    items[use].songs = std::move(songs);
                    return true;
                }
                failure =
                    Failure{.message = request ? "The sign-in was cleared; try again"
                                               : "Can't read Apple's answer (invalid next link)"};
            }
            if (failure && failure->wipe_cached_tokens) {
                wipe_tokens(tokens);
            }
            FetchStatus& status = is_home ? state.home.status : item_state(use).status;
            std::string& message = is_home ? state.home.message : item_state(use).message;
            status = failure ? FetchStatus::Failed : FetchStatus::Ready;
            message = failure ? std::move(failure->message) : std::string{};
            if (!failure && is_home) {
                state.home.page = std::move(page);
            } else if (!failure) {
                item_state(use).songs = std::move(songs);
            }
        }
        wake();
        return true;
    }

    // On the HTTP thread. True when `response` is what was played last. A
    // failure only leaves it out; the tokens are for the Home page's own answer
    // to judge.
    bool on_recent_response(const net::HttpResponse& response) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id == 0 || response.id != recent_request) {
                return false;
            }
        }
        std::shared_ptr<const RecentPage> page;
        if (!check_http_status(response)) {
            page = parse_recent(response.body);
        }
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != recent_request) {
                return true; // cleared or asked for again while it was being read
            }
            recent_request = 0;
            state.home.recent = std::move(page);
            state.home.recent_loading = false;
        }
        wake();
        return true;
    }

    // Nothing when it can't be read.
    static std::shared_ptr<const RecentPage> parse_recent(std::span<const std::byte> body) {
        auto parser = net::CatalogParser::create_for(body.size());
        auto arena = common::LinearArena::create(arena_bytes_for(body.size(), kMaxHomeArenaBytes));
        if (!parser || !arena) {
            return nullptr;
        }
        const auto parsed = parser->parse_recently_played(body, *arena);
        if (!parsed) {
            return nullptr;
        }
        auto page = std::make_shared<RecentPage>();
        page->items = *parsed;
        page->arenas.push_back(std::move(*arena));
        return page;
    }

    // On the HTTP thread. True when `response` was for the library's albums.
    bool on_albums_response(const net::HttpResponse& response) {
        std::shared_ptr<AlbumListPage> page;
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id == 0 || response.id != albums_request) {
                return false;
            }
            page = std::move(albums_so_far);
        }
        std::optional<Failure> failure = check_http_status(response);
        std::string next;
        if (!failure) {
            auto parsed = append_albums_page(response.body, *page);
            if (parsed) {
                next = std::move(*parsed);
            } else {
                failure = std::move(parsed.error());
            }
        }
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != albums_request) {
                return true; // cleared or asked for again while it was being read
            }
            albums_request = 0;
            if (!failure && !next.empty() && ++albums_pages < options.max_pages) {
                auto request = net::library_next_request(tokens.developer_token, tokens.user_token,
                                                         next, options.page_limit, options.origin);
                if (request && has_tokens(tokens)) {
                    albums_request = http->get(std::move(*request));
                    albums_so_far = std::move(page);
                    return true;
                }
                failure =
                    Failure{.message = request ? "The sign-in was cleared; try again"
                                               : "Can't read Apple's answer (invalid next link)"};
            }
            if (failure) {
                if (failure->wipe_cached_tokens) {
                    wipe_tokens(tokens);
                }
                state.albums.status = FetchStatus::Failed;
                state.albums.message = std::move(failure->message);
            } else {
                state.albums.status = FetchStatus::Ready;
                state.albums.message.clear();
                state.albums.page = std::move(page);
            }
        }
        wake();
        return true;
    }

    std::expected<std::string, Failure> append_albums_page(std::span<const std::byte> body,
                                                           AlbumListPage& page) {
        std::size_t size = arena_bytes_for(body.size(), kMaxAlbumPageArenaBytes);
        auto parser = net::CatalogParser::create_for(body.size());
        if (!parser) {
            return std::unexpected(Failure{.message = "Out of memory for the albums"});
        }
        for (;;) {
            auto arena = common::LinearArena::create(size);
            if (!arena) {
                return std::unexpected(Failure{.message = "Out of memory for the albums"});
            }
            const auto parsed = parser->parse_album_list(body, *arena);
            if (!parsed) {
                if (parsed.error() == net::ParseError::ArenaFull &&
                    size < kMaxAlbumPageArenaBytes) {
                    size = kMaxAlbumPageArenaBytes;
                    continue;
                }
                return std::unexpected(
                    Failure{.message = "Can't read Apple's answer (" +
                                       std::string{net::to_string(parsed.error())} + ")"});
            }
            std::string next{parsed->next};
            page.arenas.push_back(std::move(*arena));
            page.albums.insert(page.albums.end(), parsed->albums.begin(), parsed->albums.end());
            return next;
        }
    }

    std::expected<std::string, Failure> parse_home(std::span<const std::byte> body,
                                                   HomePage& page) {
        std::size_t size = arena_bytes_for(body.size(), kMaxHomeArenaBytes);
        auto parser = net::CatalogParser::create_for(body.size());
        if (!parser) {
            return std::unexpected(Failure{.message = "Out of memory for the Home page"});
        }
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
            auto parser = net::CatalogParser::create_for(response.body.size());
            auto arena = common::LinearArena::create(
                arena_bytes_for(response.body.size(), kMaxHomeArenaBytes));
            if (parser && arena) {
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

    // Must be called under `mutex`, with `http` there. True when it asked, about the next of a
    // new playlist's songs.
    bool ask_which_exist(const WantedAdd& add) {
        if (add.asked >= add.to_ask.size() || state.storefront.empty() || !has_tokens(tokens)) {
            return false;
        }
        check_request = http->get(net::catalog_songs_request(
            tokens.developer_token, state.storefront, next_to_ask(add), options.origin));
        add_checked = add;
        return true;
    }

    static std::span<const std::uint64_t> next_to_ask(const WantedAdd& add) {
        const auto left = std::span{add.to_ask}.subspan(add.asked);
        return left.first(std::min(left.size(), net::kMaxSongIdsPerRequest));
    }

    // The songs in Apple's answer, or nothing when it can't be read.
    static std::optional<std::vector<std::uint64_t>>
    songs_found(const net::HttpResponse& response) {
        if (response.error == net::HttpError::None && response.status == 404) {
            return std::vector<std::uint64_t>{}; // Apple's answer when it has none of them
        }
        if (check_http_status(response)) {
            return std::nullopt;
        }
        auto parser = net::CatalogParser::create_for(response.body.size());
        auto arena = common::LinearArena::create(kMinPageArenaBytes); // ids only
        static_assert(kMinPageArenaBytes >= 2 * net::kMaxSongIdsPerRequest * sizeof(std::uint64_t));
        if (!parser || !arena) {
            return std::nullopt;
        }
        const auto ids = parser->parse_song_ids(response.body, *arena);
        if (!ids) {
            return std::nullopt;
        }
        return std::vector<std::uint64_t>{ids->begin(), ids->end()};
    }

    // On the HTTP thread. True when `response` says which of a new playlist's songs Apple has.
    bool on_check_response(const net::HttpResponse& response) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping || check_request == 0 || response.id != check_request) {
                return false;
            }
        }
        const std::optional<std::vector<std::uint64_t>> found = songs_found(response);
        bool refused = false;
        {
            const std::scoped_lock lock(mutex);
            if (stopping || response.id != check_request || !add_checked) {
                return true; // signed out while it was being read
            }
            check_request = 0;
            WantedAdd add = std::move(*add_checked);
            add_checked.reset();
            refused = response.status == 401 || response.status == 403;
            if (refused) {
                // It would refuse the playlist too.
                wipe_tokens(tokens);
                finish_add(SongAddStatus::NotAdded, not_added_reason(response, {}));
            } else if (!found) {
                add.to_ask.clear(); // Apple decides, as for one song
                state.add.more_left_out = true;
                want_add = std::move(add);
            } else {
                const std::span<const std::uint64_t> asked = next_to_ask(add);
                state.add.left_out += std::erase_if(add.songs, [&](std::uint64_t song) {
                    return std::ranges::contains(asked, song) &&
                           !std::ranges::contains(*found, song);
                });
                add.asked += asked.size();
                add_many = add.songs.size() > 1;
                want_add = std::move(add);
            }
        }
        work_changed.notify_one();
        if (refused) {
            wake();
        }
        return true;
    }

    // On the HTTP thread. True when `response` answers the add under way.
    bool on_add_response(const net::HttpResponse& response) {
        {
            const std::scoped_lock lock(mutex);
            if (stopping || add_request == 0 || response.id != add_request) {
                return false;
            }
            if (response.status == 401 || response.status == 403) {
                wipe_tokens(tokens); // read again next time, as for a fetch
            }
            const std::string playlist_id = add_playlist_id;
            const std::optional<WantedSave> saved = add_save;
            const bool new_playlist = !saved && playlist_id.empty();
            const std::string_view not_found = saved           ? "it"
                                               : !new_playlist ? "the playlist or the song"
                                               : add_many      ? "one of the songs"
                                                               : "the song";
            const net::AddTracksResult result = net::add_tracks_result(response);
            switch (result) {
            case net::AddTracksResult::Added:
                finish_add(SongAddStatus::Added);
                break;
            case net::AddTracksResult::NotAdded:
                finish_add(SongAddStatus::NotAdded, not_added_reason(response, not_found));
                break;
            case net::AddTracksResult::Unknown:
                finish_add(SongAddStatus::Unknown,
                           new_playlist ? unclear_reason(response) : std::string{});
                break;
            }
            if (result != net::AddTracksResult::NotAdded) {
                if (saved) {
                    note_saved(*saved);
                } else if (new_playlist) {
                    note_new_playlist(response);
                    reload_playlists();
                } else {
                    reload_tracks(playlist_id);
                }
            }
        }
        work_changed.notify_one();
        wake();
        return true;
    }

    // On the HTTP thread, under `mutex`. What's in the library now, or may be,
    // is in one of its lists. Favorites have none here.
    void note_saved(const WantedSave& saved) {
        if (saved.to != net::SaveTo::Library) {
            return;
        }
        if (saved.kind == net::CatalogKind::Playlist) {
            reload_playlists();
        } else if (saved.kind == net::CatalogKind::Album &&
                   state.albums.status != FetchStatus::Idle) {
            reload_albums();
        }
    }

    // On the HTTP thread, under `mutex`. The playlist just made has a song:
    // Apple may not show it for a moment, and that isn't an empty playlist.
    void note_new_playlist(const net::HttpResponse& response) {
        PlaylistListPage made;
        if (response.status == 201 && append_playlists_page(response.body, made) &&
            !made.playlists.empty()) {
            not_empty.insert(std::string{made.playlists.front().id});
        }
    }

    // On the HTTP thread.
    void on_response(const net::HttpResponse& response) {
        if (on_add_response(response) || on_check_response(response) ||
            on_storefront_response(response) || on_home_response(response) ||
            on_recent_response(response) || on_albums_response(response)) {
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
        // endpoint on the first page; treat that as an empty track list,
        // unless a song was just added to it.
        if (fetch.kind == FetchKind::Tracks && fetch.pages_fetched == 0 &&
            response.error == net::HttpError::None && response.status == 404) {
            bool has_songs = false;
            {
                const std::scoped_lock lock(mutex);
                has_songs = not_empty.contains(fetch.playlist_id);
            }
            if (has_songs) {
                publish_failure(fetch, {.message = "Apple doesn't show its songs yet. Try again "
                                                   "in a moment"});
            } else {
                publish_tracks(fetch);
            }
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
                                           .message = "The sign-in was cleared; try again"});
            return;
        }

        if (fetch.kind == FetchKind::Playlists) {
            publish_playlists(fetch);
        } else {
            fetch.tracks_acc->cut_short = !next_path.empty();
            publish_tracks(fetch);
        }
    }

    std::expected<std::string, Failure> append_playlists_page(std::span<const std::byte> body,
                                                              PlaylistListPage& page) {
        std::size_t size = arena_bytes_for(body.size(), kMaxPlaylistPageArenaBytes);
        auto parser = net::CatalogParser::create_for(body.size());
        if (!parser) {
            return std::unexpected(Failure{.message = "Out of memory for the playlists"});
        }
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
        auto parser = net::CatalogParser::create_for(body.size());
        if (!parser) {
            return std::unexpected(Failure{.message = "Out of memory for the songs"});
        }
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
                // Playlists already shown (fetched again after a new one was
                // made) stay when the new list can't be had, unless the
                // sign-in is what's wrong.
                if (state.status != LibraryStatus::Ready ||
                    failure.status != LibraryStatus::Failed) {
                    state.status = failure.status;
                    state.message = std::move(failure.message);
                    state.playlists.reset();
                }
            } else {
                fail_tracks(std::move(failure.message));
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
        std::unique_lock lock(impl_->mutex);
        impl_->stopping = true;
        impl_->stop.request_stop();
        impl_->work_changed.notify_all();
        // Long enough to stop waiting for a download, but not for a password prompt.
        reading = !impl_->work_changed.wait_for(lock, std::chrono::milliseconds{100},
                                                [&] { return !impl_->reading_tokens; });
    }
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

std::uint64_t UserLibrary::add_song(std::string_view playlist_id, std::uint64_t catalog_id) {
    std::uint64_t id = 0;
    {
        const std::scoped_lock lock(impl_->mutex);
        if (playlist_id.empty() || catalog_id == 0 ||
            impl_->state.add.status == SongAddStatus::Adding) {
            return 0;
        }
        id = impl_->state.add.id + 1;
        impl_->state.add = {.id = id, .status = SongAddStatus::Adding, .message = {}};
        impl_->add_playlist_id = std::string{playlist_id};
        impl_->want_add = WantedAdd{.id = id,
                                    .playlist_id = std::string{playlist_id},
                                    .new_name = {},
                                    .songs = {catalog_id}};
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
    return id;
}

std::uint64_t UserLibrary::create_playlist(std::string_view name,
                                           std::span<const std::uint64_t> songs) {
    std::uint64_t id = 0;
    {
        const std::scoped_lock lock(impl_->mutex);
        if (!net::valid_playlist_name(name) || songs.empty() || std::ranges::contains(songs, 0U) ||
            impl_->state.add.status == SongAddStatus::Adding) {
            return 0;
        }
        id = impl_->state.add.id + 1;
        impl_->state.add = {.id = id, .status = SongAddStatus::Adding, .message = {}};
        impl_->add_playlist_id.clear();
        impl_->add_many = songs.size() > 1;
        // Apple's answer to the add says it as well for one song.
        std::vector<std::uint64_t> to_ask;
        if (songs.size() > 1) {
            std::unordered_set<std::uint64_t> seen;
            for (const std::uint64_t song : songs) {
                if (seen.insert(song).second) {
                    to_ask.push_back(song);
                }
            }
        }
        impl_->want_add = WantedAdd{.id = id,
                                    .playlist_id = {},
                                    .new_name = std::string{name},
                                    .songs = {songs.begin(), songs.end()},
                                    .to_ask = std::move(to_ask)};
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
    return id;
}

std::uint64_t UserLibrary::save(net::SaveTo to, net::CatalogRef item) {
    std::uint64_t id = 0;
    {
        const std::scoped_lock lock(impl_->mutex);
        if (!net::valid_catalog_id(item.kind, item.id) ||
            impl_->state.add.status == SongAddStatus::Adding) {
            return 0;
        }
        id = impl_->state.add.id + 1;
        impl_->state.add = {.id = id, .status = SongAddStatus::Adding, .message = {}};
        impl_->add_playlist_id.clear();
        impl_->add_save =
            WantedSave{.to = to, .kind = item.kind, .catalog_id = std::string{item.id}};
        impl_->want_add = WantedAdd{
            .id = id, .playlist_id = {}, .new_name = {}, .songs = {}, .save = impl_->add_save};
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
    return id;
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
        impl_->cancel_request(impl_->recent_request);
        impl_->state.home.recent_loading = true;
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

void UserLibrary::load_albums() {
    {
        const std::scoped_lock lock(impl_->mutex);
        if (impl_->state.albums.status != FetchStatus::Idle) {
            return;
        }
    }
    refresh_albums();
}

void UserLibrary::refresh_albums() {
    {
        const std::scoped_lock lock(impl_->mutex);
        impl_->reload_albums();
        impl_->ensure_thread_locked(impl_);
    }
    impl_->work_changed.notify_one();
}

std::uint64_t UserLibrary::fetch_item_songs(std::string_view href, ItemUse use) {
    std::uint64_t id = 0;
    {
        const std::scoped_lock lock(impl_->mutex);
        const auto slot = static_cast<std::size_t>(use);
        Impl::ItemFetch& item = impl_->items[slot];
        impl_->cancel_request(item.request);
        item.want.reset();
        ItemSongs& songs = impl_->item_state(slot);
        id = songs.id + 1;
        songs = {.id = id, .status = FetchStatus::Loading, .message = {}, .songs = {}};
        if (!net::valid_item_href(href)) {
            songs.status = FetchStatus::Failed;
            songs.message = "Apple didn't say where its songs are";
            return id;
        }
        item.want = std::string{href};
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
        impl_->cancel_request(impl_->recent_request);
        impl_->cancel_request(impl_->albums_request);
        for (Impl::ItemFetch& item : impl_->items) {
            impl_->cancel_request(item.request);
            item.want.reset();
        }
        impl_->want_playlists = false;
        impl_->want_tracks.reset();
        impl_->want_home = false;
        impl_->want_albums = false;
        impl_->cancel_request(impl_->storefront_request);
        impl_->want_storefront = false;
        impl_->storefront_due.emplace();
        impl_->tracks_cache.clear();
        impl_->not_empty.clear();
        wipe_tokens(impl_->tokens);
        const bool was_adding = impl_->state.add.status == SongAddStatus::Adding;
        if (was_adding) {
            if (impl_->add_request != 0) {
                impl_->http->cancel(impl_->add_request);
                impl_->finish_add(SongAddStatus::Unknown);
            } else {
                impl_->finish_add(SongAddStatus::NotAdded,
                                  "the sign-in or the player went away first");
            }
        }
        changed = was_adding || !impl_->state.storefront.empty() ||
                  impl_->state.status != LibraryStatus::Idle ||
                  impl_->state.tracks_status != TracksStatus::Idle ||
                  impl_->state.playlists != nullptr || impl_->state.tracks != nullptr ||
                  !impl_->state.open_playlist_id.empty() || !impl_->state.message.empty() ||
                  !impl_->state.tracks_message.empty() ||
                  impl_->state.home.status != FetchStatus::Idle ||
                  impl_->state.item_songs.status != FetchStatus::Idle ||
                  impl_->state.queued_songs.status != FetchStatus::Idle ||
                  impl_->state.shown_songs.status != FetchStatus::Idle ||
                  impl_->state.albums.status != FetchStatus::Idle;
        const std::uint64_t item_id = impl_->state.item_songs.id;
        const std::uint64_t queued_id = impl_->state.queued_songs.id;
        const std::uint64_t shown_id = impl_->state.shown_songs.id;
        SongAdd add = std::move(impl_->state.add); // whoever asked still hears how it went
        impl_->state = LibraryState{};
        impl_->state.add = std::move(add);
        impl_->state.item_songs.id = item_id; // ids never come twice
        impl_->state.queued_songs.id = queued_id;
        impl_->state.shown_songs.id = shown_id;
    }
    if (changed) {
        impl_->wake();
    }
}

bool UserLibrary::wait_for_add(std::chrono::milliseconds most) const {
    std::unique_lock lock(impl_->mutex);
    return impl_->add_done.wait_for(
        lock, most, [&] { return impl_->state.add.status != SongAddStatus::Adding; });
}

LibraryState UserLibrary::state() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->state;
}

} // namespace am::client
