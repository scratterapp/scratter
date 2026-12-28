#pragma once

// am-ui's Apple Music search (#128), off the window's thread. Nothing starts until first use,
// keeping start-up fast (#89). The keyring read can block on an unlock prompt. A published page
// never changes, so the window reads it without locks.

#include "client/access_text.hpp"
#include "common/arena_allocator.hpp"
#include "net/catalog_parser.hpp"
#include "net/music_api.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace am::pal {
class CredentialVault;
}

namespace am::client {

// Charts are numbered from here, so a page of them is never taken for a search's.
inline constexpr std::uint64_t kFirstCharts = std::uint64_t{1} << 63U;

// `arena` is declared first so it outlives `results`.
struct SearchPage {
    std::uint64_t search = 0; // which search, or kFirstCharts and up for charts
    std::string term;
    common::LinearArena arena;
    net::SearchResults results;
};

enum class SearchStatus : std::uint8_t {
    Idle,
    Searching,
    Done,
    NoToken,
    Failed,
};

struct SearchState {
    std::uint64_t searches = 0;
    std::string term;
    SearchStatus status = SearchStatus::Idle;
    std::string message;
    std::shared_ptr<const SearchPage> page;
};

// `arena` is declared first so it outlives `page`.
struct LoadedArtist {
    common::LinearArena arena;
    net::ArtistPage page;
};

// The artist opened last. `page` is there once `status` is Done.
struct ArtistState {
    std::uint64_t id = 0; // 0: none yet
    std::string name;
    SearchStatus status = SearchStatus::Idle;
    std::string message;
    std::shared_ptr<const LoadedArtist> page;
};

// What find_parent() came to: the song's artist or album, or why there's none.
struct FoundParent {
    net::SongParent kind = net::SongParent::Artist;
    std::string problem{}; // empty: found
    std::uint64_t artist_id = 0;
    std::string name{};
    // An album's only.
    std::string id{};
    std::string by{};
    std::string href{};
    std::string artwork_url{};
    std::uint32_t artwork_width = 0;
};

// A failure that may pass isn't reported: that id is asked again later.
struct LookedUpSong {
    std::uint64_t catalog_id = 0;
    bool found = false;
    std::string title;
    std::string artist;
    std::uint64_t duration_micros = 0;
};

struct CatalogSearchOptions {
    std::string storefront{"us"};
    std::uint32_t limit = 25;
    // Tests point this at a local server.
    std::string origin{net::kMusicApiOrigin};
    std::function<std::chrono::steady_clock::time_point()> now;
};

// Apple's most played, shown before anything is searched for (#681).
struct Charts {
    std::shared_ptr<const SearchPage> page; // null until they're here
    bool failed = false;                    // the last try to get them
};

// Asked to stop when the window closes. It can't stop a password prompt.
using TokenSource = std::function<std::expected<std::string, std::string>(std::stop_token)>;

[[nodiscard]] std::expected<std::string, std::string>
developer_token_from_keyring(std::stop_token stop);

// At the first start, and after a week off, the daemon is still downloading the token when the
// window wants it, so a build that downloads one looks again for a while.
struct TokenWait {
    bool downloads = downloads_token();
    int tries = 20;
    // With one saved that has run out by this computer's clock: Apple may still take it.
    int tries_with_old_one = 5;
    std::chrono::milliseconds pause{1000};
    std::stop_token stop{};
};

[[nodiscard]] std::expected<std::string, std::string>
developer_token_from_vault(pal::CredentialVault& vault, const TokenWait& wait = {});

[[nodiscard]] std::string search_status_line(const SearchState& state);

class CatalogSearch {
  public:
    // Called on the search or HTTP thread. Don't call back into the search from it.
    using WakeCallback = std::function<void()>;

    CatalogSearch(CatalogSearchOptions options, TokenSource token, WakeCallback on_change);
    // Nothing calls back after this returns. A search thread waiting on the keyring isn't waited
    // for.
    ~CatalogSearch();
    CatalogSearch(const CatalogSearch&) = delete;
    CatalogSearch& operator=(const CatalogSearch&) = delete;
    CatalogSearch(CatalogSearch&&) = delete;
    CatalogSearch& operator=(CatalogSearch&&) = delete;

    void search(std::string_view term);

    // Fetches the artist's songs and albums, again if it's the one open. `name` is what to
    // call them until then.
    void open_artist(std::uint64_t id, std::string_view name);
    [[nodiscard]] ArtistState artist() const;

    // Looks up which artist or album `song_id` is from (#726), instead of the one asked
    // for before. take_parent() has the answer, once.
    void find_parent(std::uint64_t song_id, net::SongParent kind);
    [[nodiscard]] std::optional<FoundParent> take_parent();
    // Nobody waits for it anymore.
    void forget_parent();

    // Empty or invalid means the options' storefront.
    void set_storefront(std::string_view storefront);
    [[nodiscard]] std::uint64_t store_changes() const;

    [[nodiscard]] SearchState state() const;

    // Fetches the store's charts unless they're here and still fresh, or were asked for a moment
    // ago. Cheap enough for each frame that shows them.
    void load_charts();
    [[nodiscard]] Charts charts() const;

    // Each id is asked once, except that failures which may pass are retried with backoff. `ids` go
    // ahead of earlier ones, so pass the rows on screen last.
    void lookup_songs(std::span<const std::uint64_t> ids);

    [[nodiscard]] std::vector<LookedUpSong> take_lookups();

    // am-ui leaves with std::_Exit() when one is, so exit() doesn't tear libsecret down under it.
    [[nodiscard]] static bool token_reads_under_way() noexcept;

  private:
    void start_thread();

    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace am::client
