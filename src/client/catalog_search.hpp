#pragma once

// am-ui's search of the Apple Music catalog (issue #128): the same search
// `amapi search` runs, off the window's thread.
//
//   CatalogSearch search{{}, developer_token_from_keyring, [] { /* SDL_PushEvent(wake) */ }};
//   search.search("daft punk");          // returns at once
//   SearchState s = search.state();      // once per frame: a copy
//   for (const net::Song& song : s.page->results.songs) { ... }
//
// The same threads look up song names by id for the queue (lookup_songs()).
//
// Nothing starts until the first search() or lookup_songs(), so a window that never searches
// costs nothing more to open (the relaunch gate times am-ui's start-up, #89):
// no keyring, no curl, no thread. The first search starts two threads:
//
//   - the search thread, which reads the developer token (the keyring is a
//     D-Bus call that can wait on an unlock prompt, so never on the window's
//     thread) and hands the request to the HttpClient. Later searches reuse
//     the token; when there wasn't one, or Apple refused it (401), the next
//     search reads the keyring again, so an `amapi token import` in between
//     is picked up.
//   - the HttpClient's own thread (net/http_client.hpp). Its callback parses
//     the answer into a new SearchPage, then publishes it and calls the wake
//     callback, so the window can sleep in SDL_WaitEventTimeout while a search
//     is out.
//
// A page never changes once made, and the window holds a shared_ptr to the
// one it draws, so the HTTP thread never writes memory the window reads. A new
// search cancels the one before it; an answer that arrives late anyway is
// dropped.

#include "common/arena_allocator.hpp"
#include "net/catalog_parser.hpp"
#include "net/music_api.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::pal {
class CredentialVault;
}

namespace am::client {

// What one search found. `results` points into `arena`, which is declared
// first so it outlives them.
struct SearchPage {
    std::uint64_t search = 0; // the search() it answers (SearchState::searches then)
    std::string term;
    common::LinearArena arena;
    net::SearchResults results;
};

enum class SearchStatus : std::uint8_t {
    Idle,      // nothing searched yet
    Searching, // a search is out; `page` is still the one before it, if any
    Done,      // `page` has what the newest search found (maybe nothing)
    NoToken,   // no developer token to search with: `message` says what to do
    Failed,    // no answer, Apple said no, or the answer didn't parse: `message` says which
};

// A copy of where the search stands. Cheap to copy: the page is shared.
struct SearchState {
    std::uint64_t searches = 0; // goes up by one at every search()
    std::string term;           // the newest search's words
    SearchStatus status = SearchStatus::Idle;
    std::string message; // for NoToken and Failed: one line for the window
    std::shared_ptr<const SearchPage> page;
};

// What one song-name lookup (CatalogSearch::lookup_songs) came to for a catalog
// id: the song's words, or `found` false when Apple answered without it (or
// the request failed for a lasting reason). A failure that may pass is never
// reported here: that id is asked again later (CatalogSearch::lookup_songs).
struct LookedUpSong {
    std::uint64_t catalog_id = 0;
    bool found = false;
    std::string title;
    std::string artist;
    std::uint64_t duration_micros = 0;
};

struct CatalogSearchOptions {
    std::string storefront{"us"}; // until set_storefront() names the user's own
    std::uint32_t limit = 25;     // of each kind; Apple's most is net::kMaxSearchLimit
    // Apple's, unless a test points it at a server on this machine.
    std::string origin{net::kMusicApiOrigin};
    // The clock the lookup retries wait by (steady_clock::now() when empty).
    // A test passes its own and moves it, so nothing sleeps. Called on both
    // threads.
    std::function<std::chrono::steady_clock::time_point()> now;
};

// The developer token, or the line the window shows when there's no usable
// one. Called on the search thread.
using TokenSource = std::function<std::expected<std::string, std::string>()>;

// The token `amapi token import` saved in the keyring, checked: not broken
// and not expired.
[[nodiscard]] std::expected<std::string, std::string> developer_token_from_keyring();

// The same, using an already-opened vault (so reading a second secret from it
// doesn't open the keyring twice).
[[nodiscard]] std::expected<std::string, std::string>
developer_token_from_vault(pal::CredentialVault& vault);

// What the window says about a search's state, under the search box: "" when
// there's nothing to say (Idle, or Done with results to show).
[[nodiscard]] std::string search_status_line(const SearchState& state);

class CatalogSearch {
  public:
    // Called on the search or HTTP thread when the state changed. Keep it
    // short and don't call back into the search from it.
    using WakeCallback = std::function<void()>;

    CatalogSearch(CatalogSearchOptions options, TokenSource token, WakeCallback on_change);
    // Stops both threads. Nothing calls back after this returns. A search
    // thread still waiting on the keyring (an unlock prompt nobody has
    // answered) isn't waited for: it's let go, and ends by itself once the
    // keyring answers.
    ~CatalogSearch();
    CatalogSearch(const CatalogSearch&) = delete;
    CatalogSearch& operator=(const CatalogSearch&) = delete;
    CatalogSearch(CatalogSearch&&) = delete;
    CatalogSearch& operator=(CatalogSearch&&) = delete;

    // Searches for `term`, in place of any search still out. Returns at once.
    // Spaces around it are dropped, and a term of nothing but spaces is
    // ignored.
    void search(std::string_view term);

    // Which country's store to search and look songs up in from now on ("ca");
    // empty, or anything that isn't one, for CatalogSearchOptions::storefront.
    // Song ids the last store didn't have may be looked up again in the new one.
    void set_storefront(std::string_view storefront);
    // Goes up each time that changes the store: whoever kept which songs
    // weren't found should forget them then.
    [[nodiscard]] std::uint64_t store_changes() const;

    [[nodiscard]] SearchState state() const;

    // Looks up the names of songs by catalog id (the queue shows ids, #379),
    // on the same threads and token as a search, in batches of
    // net::kMaxSongIdsPerRequest to /v1/catalog/{storefront}/songs?ids=.
    // Returns at once. Each id is asked for once: one already asked for,
    // answered or failed, is skipped, so a failure isn't retried every frame.
    // A request that failed for a reason that may pass (no answer at all, 429,
    // 5xx, 401) is retried by CatalogSearch itself, its ids sent again after
    // 2 s, then 4 s, 8 s, ... up to 60 s between tries, for as long as it keeps
    // failing; until then the ids are neither answered nor asked by a new call.
    // `ids` go before any still waiting from earlier calls (in the order
    // given), so the caller passes the rows on screen last. An id of 0 is
    // skipped. A lookup doesn't disturb a search, and the other way round.
    void lookup_songs(std::span<const std::uint64_t> ids);

    // The lookups answered since the last call, each id once, found or not
    // (a request refused for a lasting reason, or with no token, counts every id
    // in it as not found; one that may pass gives nothing yet). The wake callback
    // runs when some arrive.
    [[nodiscard]] std::vector<LookedUpSong> take_lookups();

    // Whether any search thread, even one let go when its CatalogSearch went,
    // is still reading the keyring. am-ui's main() leaves with std::_Exit()
    // when one is, so exit() doesn't tear libsecret down under it.
    [[nodiscard]] static bool token_reads_under_way() noexcept;

  private:
    void start_thread();

    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace am::client
