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

struct ArtistState {
    std::uint64_t id = 0; // 0: none yet
    std::string name;
    SearchStatus status = SearchStatus::Idle;
    std::string message;
    std::shared_ptr<const LoadedArtist> page;
};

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

// Transient failures are retried instead of reported.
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

struct Charts {
    std::shared_ptr<const SearchPage> page;
    bool failed = false;
};

// Asked to stop when the window closes. It can't stop a password prompt.
using TokenSource = std::function<std::expected<std::string, std::string>(std::stop_token)>;

[[nodiscard]] std::expected<std::string, std::string>
developer_token_from_keyring(std::stop_token stop);

// Retries while the daemon downloads a fresh token on startup.
struct TokenWait {
    bool downloads = downloads_token();
    int tries = 20;
    // Shorter wait when an expired token exists (Apple may still accept it).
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
    // No callbacks fire after return; won't wait on a blocked keyring read.
    ~CatalogSearch();
    CatalogSearch(const CatalogSearch&) = delete;
    CatalogSearch& operator=(const CatalogSearch&) = delete;
    CatalogSearch(CatalogSearch&&) = delete;
    CatalogSearch& operator=(CatalogSearch&&) = delete;

    void search(std::string_view term);

    void open_artist(std::uint64_t id, std::string_view name);
    [[nodiscard]] ArtistState artist() const;

    void find_parent(std::uint64_t song_id, net::SongParent kind);
    [[nodiscard]] std::optional<FoundParent> take_parent();
    void forget_parent();

    // Empty/invalid falls back to options.storefront.
    void set_storefront(std::string_view storefront);
    [[nodiscard]] std::uint64_t store_changes() const;

    // Safe to call every frame. When it turns true, the names that were missing for want of a
    // token are looked up once more (#898).
    void follow_sign_in(bool signed_in);

    [[nodiscard]] SearchState state() const;

    // Cached and rate-limited; safe to call every frame.
    void load_charts();
    [[nodiscard]] Charts charts() const;

    // Prioritizes `ids` ahead of queued work; pass visible rows last.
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
