#pragma once

// am-ui's fetch of the signed-in user's Apple Music library playlists (issue
// #257): off the window's thread, mirroring catalog_search.hpp.
//
//   auto tokens = keyring_token_source(std::string{pal::kVaultService});
//   UserLibrary library{{}, tokens, [] { /* SDL_PushEvent(wake) */ }};
//   library.load();                             // returns at once
//   library.open_playlist(playlist.id);         // fetches tracks on demand, then caches
//   library.add_song(playlist.id, song.catalog_id); // to the end of it (#467)
//   library.create_playlist("Road trip", song_ids); // a new one, with them
//   LibraryState s = library.state();           // once per frame: a cheap copy
//
// Nothing starts until the first load(), open_playlist(), add_song(), create_playlist() or
// load_home(), so opening
// am-ui to Now Playing costs nothing (no keyring, no curl, no thread; #89). On first use it starts
// two threads:
//
//   - a worker thread that reads both tokens (developer token and
//     Music-User-Token, read-only) from the OS keyring and hands requests to
//     HttpClient. The daemon owns writing/removing Music-User-Token; this
//     never modifies the keyring.
//   - HttpClient's own thread (net/http_client.hpp). Its callback parses each
//     page into a LinearArena, follows valid `next` pagination links, publishes
//     immutable shared_ptr snapshots, and wakes the window.
//
// Opened playlist tracks are cached by playlist id until refresh() or clear()
// (on sign-out). Every token copy is wiped on clear(), on HTTP 401/403, and on
// destruction.

#include "common/arena_allocator.hpp"
#include "credential_vault.hpp"
#include "net/catalog_parser.hpp"
#include "net/music_api.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace am::client {

// Both tokens needed for /v1/me/library/* requests.
struct LibraryTokens {
    std::string developer_token;
    std::string user_token;
};

// Immutable snapshot of the user's playlists across all fetched pages.
// `arenas` is declared before `playlists` so every string_view in `playlists`
// stays valid until the page is destroyed.
struct PlaylistListPage {
    std::vector<common::LinearArena> arenas;
    std::vector<net::Playlist> playlists;
};

// What open_playlist() takes for all the songs in the library (#679), as if they
// were a playlist. Apple's own playlist ids start with "p.".
inline constexpr std::string_view kLibrarySongsId = "library-songs";

// Immutable snapshot of one playlist's tracks across all fetched pages.
// `arenas` is declared before `tracks` for the same lifetime guarantee.
struct PlaylistTracksPage {
    std::string playlist_id;
    std::vector<common::LinearArena> arenas;
    std::vector<net::Song> tracks;
    bool cut_short = false; // there are more than UserLibraryOptions::max_pages
};

enum class LibraryStatus : std::uint8_t {
    Idle,    // not loaded yet, or cleared after sign-out
    Loading, // reading tokens or fetching playlists
    Ready,   // `playlists` holds the user's playlists (may be empty)
    NoToken, // missing/expired developer token, or missing/refused user token
    Failed,  // network, HTTP, or parse error: `message` says why
};

enum class TracksStatus : std::uint8_t {
    Idle,    // no playlist opened yet
    Loading, // fetching tracks for `open_playlist_id`
    Ready,   // `tracks` holds the tracks for `open_playlist_id` (may be empty)
    Failed,  // fetching tracks failed: `tracks_message` says why
};

enum class SongAddStatus : std::uint8_t {
    None,     // nothing added yet
    Adding,   // on its way: one at a time
    Added,    // Apple has it
    NotAdded, // it didn't happen: `message` says why
    Unknown,  // sent, but no clear answer: it may be in the playlist
};

// The newest add_song(), create_playlist() or save().
struct SongAdd {
    std::uint64_t id = 0; // what it returned
    SongAddStatus status = SongAddStatus::None;
    std::string message; // for NotAdded, and Unknown when a new playlist was asked for: a few words
    std::size_t left_out =
        0; // songs a new playlist goes without, as Apple Music no longer has them
    bool more_left_out = false; // Apple didn't say it for every song, so there may be more
};

// Immutable snapshot of the user's Home page: groups of mixes, playlists and
// albums, as Apple orders them (#484).
struct HomePage {
    std::vector<common::LinearArena> arenas;
    std::span<const net::Recommendation> groups;
};

// Immutable snapshot of what the user played last, the latest first (#680).
struct RecentPage {
    std::vector<common::LinearArena> arenas;
    std::span<const net::HomeItem> items;
};

enum class FetchStatus : std::uint8_t {
    Idle,    // not asked for yet, or cleared after sign-out
    Loading, // on its way
    Ready,   // here
    Failed,  // `message` says why
};

struct HomeState {
    FetchStatus status = FetchStatus::Idle;
    std::string message; // for Failed: one line for the window
    std::shared_ptr<const HomePage> page;
    // Fetched along with the page, but on its own: nothing when it failed.
    std::shared_ptr<const RecentPage> recent;
    bool recent_loading = false;
};

// Immutable snapshot of the albums in the user's library (#607).
struct AlbumListPage {
    std::vector<common::LinearArena> arenas;
    std::vector<net::HomeItem> albums;
};

struct AlbumsState {
    FetchStatus status = FetchStatus::Idle;
    std::string message; // for Failed: one line for the window
    std::shared_ptr<const AlbumListPage> page;
};

// What a playlist's or an album's songs are fetched for: to play them, to add
// them to the queue, or to show them. Each use has its own fetch, so adding one
// to the queue and clicking another to play it don't call each other off.
enum class ItemUse : std::uint8_t { Play, Queue, Show };

// The songs of the playlist or album fetch_item_songs() asked for last, for one use.
struct ItemSongs {
    std::uint64_t id = 0; // what fetch_item_songs() returned
    FetchStatus status = FetchStatus::Idle;
    std::string message; // for Failed: one line for the window
    std::shared_ptr<const PlaylistTracksPage> songs;
};

// A copy of where the user's library stands. Cheap to copy: pages are shared.
struct LibraryState {
    LibraryStatus status = LibraryStatus::Idle;
    std::string message; // for NoToken and Failed: one line for the window
    std::shared_ptr<const PlaylistListPage> playlists;

    std::string open_playlist_id;
    TracksStatus tracks_status = TracksStatus::Idle;
    std::string tracks_message; // for Failed: one line for the window
    std::shared_ptr<const PlaylistTracksPage> tracks;

    SongAdd add;
    HomeState home;
    ItemSongs item_songs;   // ItemUse::Play
    ItemSongs queued_songs; // ItemUse::Queue
    ItemSongs shown_songs;  // ItemUse::Show
    AlbumsState albums;

    // The user's store ("ca"), once load_storefront() has it.
    std::string storefront;
};

struct UserLibraryOptions {
    std::uint32_t page_limit = net::kMaxLibraryLimit; // 1..100 per API page
    std::size_t max_pages = 50; // cap pagination (up to 5,000 items at limit 100)
    // Apple's, unless a test points it at a server on this machine.
    std::string origin{net::kMusicApiOrigin};
};

// Reads both tokens, or returns a one-line message for the window when either
// is unavailable. Called on the library worker thread only.
using LibraryTokenSource =
    std::function<std::expected<LibraryTokens, std::string>(std::stop_token)>;

// Reads the saved developer token (checked for expiry) and Music-User-Token
// from the OS keyring. Read-only. `user_service` is the entry the sign-in is
// kept under (scratterd's --vault); the developer token is always in the usual
// one, as for the daemon, unless a test says otherwise.
[[nodiscard]] std::expected<LibraryTokens, std::string>
library_tokens_from_keyring(std::string_view user_service = pal::kVaultService,
                            std::string_view developer_service = pal::kVaultService,
                            std::stop_token stop = {});

// library_tokens_from_keyring() with these entries, for UserLibrary to call.
[[nodiscard]] LibraryTokenSource keyring_token_source(std::string user_service,
                                                      std::string developer_service = std::string{
                                                          pal::kVaultService});

// Whether fetch_item_songs() can get this one's songs: a playlist or an album
// with an address from Apple. A station has none.
[[nodiscard]] bool has_item_songs(const net::HomeItem& item) noexcept;

class UserLibrary {
  public:
    // Called on the worker or HTTP thread when the state changed. Keep it
    // short and don't call back into UserLibrary from it.
    using WakeCallback = std::function<void()>;

    UserLibrary(UserLibraryOptions options, LibraryTokenSource tokens, WakeCallback on_change);
    // Stops both threads. Nothing calls back after this returns. A worker
    // still waiting on a keyring unlock prompt is detached and exits cleanly
    // once the keyring answers (see token_reads_under_way()).
    ~UserLibrary();
    UserLibrary(const UserLibrary&) = delete;
    UserLibrary& operator=(const UserLibrary&) = delete;
    UserLibrary(UserLibrary&&) = delete;
    UserLibrary& operator=(UserLibrary&&) = delete;

    // Fetches the user's playlists if Idle. No-op while Loading, Ready,
    // NoToken, or Failed (safe to call each frame; use refresh() to retry or
    // reload). Returns at once.
    void load();

    // Clears cached playlist tracks and re-fetches the user's playlists from
    // Apple. Re-reads tokens if they were cleared. Returns at once.
    void refresh();

    // Selects `playlist_id` and ensures its tracks are loaded: served at once
    // from cache when already fetched, otherwise fetched on demand (cancelling
    // any older track fetch). kLibrarySongsId is all the library's songs. Empty
    // id is ignored.
    void open_playlist(std::string_view playlist_id);

    // Asks Apple which country's store the user has, once. If that fails it's
    // asked again after kStorefrontRetry. Safe to call each frame.
    static constexpr std::chrono::seconds kStorefrontRetry{60};
    void load_storefront();

    // Adds a catalog song to the end of a playlist the user can edit
    // (net::Playlist::can_edit) and returns at once; state().add says how it
    // went. Sent at most once: a failure is reported, never retried. Once it's
    // added, or may have been, the playlist's songs are fetched again, and the
    // ones shown stay until the new ones are here. Returns the add's id, or 0
    // when nothing was started: an add is still under way, or an empty id.
    [[nodiscard]] std::uint64_t add_song(std::string_view playlist_id, std::uint64_t catalog_id);

    // Makes a new playlist called `name` with the catalog songs in it, in order, and
    // returns at once. As add_song() in every way (state().add, sent at most
    // once, one of either at a time); once it's made, or may have been, the
    // playlists are fetched again, and the ones shown stay until the new ones
    // are here. Returns 0 also for a name net::valid_playlist_name() refuses.
    // Apple leaves out songs it no longer has and doesn't say so (#725). So for several songs, once
    // load_storefront() has an answer, this asks which ones Apple has first, sends only those, and
    // counts the others in SongAdd::left_out. If there's no answer to that, it sends them all.
    [[nodiscard]] std::uint64_t create_playlist(std::string_view name,
                                                std::span<const std::uint64_t> songs);

    // Puts a catalog song, album or playlist into the user's library or
    // favorites. As add_song() in every way (state().add, sent at most once,
    // one add or save at a time). Once something is in the library, or may be,
    // the albums or the playlists are fetched again, if they had been, and the
    // ones shown stay until then. Returns 0 also for an id
    // net::valid_catalog_id() refuses.
    [[nodiscard]] std::uint64_t save(net::SaveTo to, net::CatalogRef item);

    // Waits until no add is under way, `most` at the longest; false when one
    // still is. For quitting, so a song just added isn't dropped on the way.
    [[nodiscard]] bool wait_for_add(std::chrono::milliseconds most) const;

    // Fetches the Home page if it's Idle. Safe to call each frame.
    void load_home();
    // Fetches the Home page again. The one shown stays until then.
    void refresh_home();
    // The same, if the last fetch was asked for at least `age` ago and is over.
    // Does nothing before the first load_home() or after clear().
    void refresh_home_older_than(std::chrono::steady_clock::duration age);

    // Fetches the albums in the user's library if they're Idle. Safe to call
    // each frame.
    void load_albums();
    // Fetches them again. The ones shown stay until then.
    void refresh_albums();

    // Fetches the songs (max_pages of them) of a playlist or an album on the
    // Home page or in the library, by its net::HomeItem::href. They come out
    // together, at the end. Returns at once, with the id state().item_songs
    // (queued_songs for ItemUse::Queue, shown_songs for ItemUse::Show) has for it. A newer one for
    // the same use replaces it.
    std::uint64_t fetch_item_songs(std::string_view href, ItemUse use = ItemUse::Play);

    // Drops cached playlists, tracks, the Home page, the albums, and in-memory tokens and cancels
    // any requests in flight (used when the user signs out). An add that was already sent may still
    // happen, and ends as Unknown.
    void clear();

    [[nodiscard]] LibraryState state() const;

    // Whether any worker thread, even one let go when its UserLibrary went, is
    // still reading the keyring. am-ui's main() leaves with std::_Exit() when
    // one is, so exit() doesn't tear libsecret down under it.
    [[nodiscard]] static bool token_reads_under_way() noexcept;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace am::client
