#pragma once

// am-ui's fetch of the signed-in user's Apple Music library playlists (issue
// #257): off the window's thread, mirroring catalog_search.hpp.
//
//   auto tokens = keyring_token_source(std::string{pal::kVaultService});
//   UserLibrary library{{}, tokens, [] { /* SDL_PushEvent(wake) */ }};
//   library.load();                             // returns at once
//   library.open_playlist(playlist.id);         // fetches tracks on demand, then caches
//   LibraryState s = library.state();           // once per frame: a cheap copy
//
// Nothing starts until the first load() or open_playlist(), so opening am-ui
// to Now Playing costs nothing (no keyring, no curl, no thread; #89). On first
// use it starts two threads:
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

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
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

// Immutable snapshot of one playlist's tracks across all fetched pages.
// `arenas` is declared before `tracks` for the same lifetime guarantee.
struct PlaylistTracksPage {
    std::string playlist_id;
    std::vector<common::LinearArena> arenas;
    std::vector<net::Song> tracks;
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

// A copy of where the user's library stands. Cheap to copy: pages are shared.
struct LibraryState {
    LibraryStatus status = LibraryStatus::Idle;
    std::string message; // for NoToken and Failed: one line for the window
    std::shared_ptr<const PlaylistListPage> playlists;

    std::string open_playlist_id;
    TracksStatus tracks_status = TracksStatus::Idle;
    std::string tracks_message; // for Failed: one line for the window
    std::shared_ptr<const PlaylistTracksPage> tracks;
};

struct UserLibraryOptions {
    std::uint32_t page_limit = net::kMaxLibraryLimit; // 1..100 per API page
    std::size_t max_pages = 50; // cap pagination (up to 5,000 items at limit 100)
    // Apple's, unless a test points it at a server on this machine.
    std::string origin{net::kMusicApiOrigin};
};

// Reads both tokens, or returns a one-line message for the window when either
// is unavailable. Called on the library worker thread only.
using LibraryTokenSource = std::function<std::expected<LibraryTokens, std::string>()>;

// Reads the saved developer token (checked for expiry) and Music-User-Token
// from the OS keyring. Read-only. `user_service` is the entry the sign-in is
// kept under (scratterd's --vault); the developer token is always in the usual
// one, as for the daemon, unless a test says otherwise.
[[nodiscard]] std::expected<LibraryTokens, std::string>
library_tokens_from_keyring(std::string_view user_service = pal::kVaultService,
                            std::string_view developer_service = pal::kVaultService);

// library_tokens_from_keyring() with these entries, for UserLibrary to call.
[[nodiscard]] LibraryTokenSource keyring_token_source(std::string user_service,
                                                      std::string developer_service = std::string{
                                                          pal::kVaultService});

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
    // any older track fetch). Empty id is ignored.
    void open_playlist(std::string_view playlist_id);

    // Drops cached playlists, tracks, and in-memory tokens and cancels any
    // requests in flight (used when the user signs out).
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
