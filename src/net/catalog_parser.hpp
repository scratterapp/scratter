#pragma once

// Parses Apple Music JSON:API responses via simdjson On-Demand into a
// LinearArena (#105). Returned views point into the arena, not `body`.
//
// `body` must have kBodyPadding readable bytes after it (simdjson vector loads;
// HttpResponse::body guarantees this). Unread fields are only checked for UTF-8
// and boundaries, not inner syntax, to stay single-pass. Parser memory is
// allocated upfront in create(); parsing allocates only in `arena`, unless a
// body has far more items for its size than Apple's do. Not thread-safe: use
// one parser per thread.

#include "common/arena_allocator.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>

namespace am::net {

// URL with {w}/{h} placeholders; width and height are the original's max size.
struct Artwork {
    std::string_view url_template;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct Song {
    std::string_view id;          // e.g. "1440857786", or "i.xyz" in a library
    std::uint64_t catalog_id = 0; // numeric catalog id, or 0 if non-numeric
    std::string_view title;
    std::string_view artist;
    std::string_view album;
    std::uint64_t duration_micros = 0;
    std::uint32_t track_number = 0;
    std::uint32_t disc_number = 0;
    bool explicit_words = false;
    Artwork artwork;
};

struct Album {
    std::string_view id;
    std::uint64_t catalog_id = 0;
    std::string_view title;
    std::string_view artist;
    std::string_view release_date; // "YYYY-MM-DD" or year only
    Artwork artwork;
    std::span<const Song> tracks; // empty in search results
    std::string_view tracks_next;
    std::string_view href;
};

struct Playlist {
    std::string_view id; // "pl.<hex>" (catalog) or "p.<id>" (library)
    std::string_view name;
    std::string_view curator;
    std::string_view description; // standard, falling back to short
    Artwork artwork;
    std::span<const Song> tracks;
    std::string_view tracks_next;
    std::string_view href;
    std::string_view added;
    bool can_edit = false; // library playlists only; false when omitted
};

struct Artist {
    std::uint64_t id = 0; // never 0
    std::string_view name;
    Artwork artwork;
};

struct SearchResults {
    std::span<const Song> songs;
    std::span<const Album> albums;
    std::span<const Playlist> playlists;
    std::span<const Artist> artists;
};

struct PlaylistPage {
    std::span<const Playlist> playlists;
    std::string_view next;
};

struct SongPage {
    std::span<const Song> songs;
    std::string_view next;
};

enum class HomeItemKind : std::uint8_t { Album, Playlist, Station };

struct HomeItem {
    HomeItemKind kind = HomeItemKind::Playlist;
    std::string_view id;
    std::string_view name;
    std::string_view by;
    Artwork artwork;
    std::string_view href;  // e.g. "/v1/catalog/ca/playlists/pl.<...>"
    std::string_view added; // ISO-8601 UTC; compares chronologically
    bool is_live = false;   // live broadcast stream, not songs
};

struct ArtistPage {
    Artist artist;
    std::span<const Song> top_songs;
    std::span<const HomeItem> albums; // first page only
};

struct AlbumPage {
    std::span<const HomeItem> albums;
    std::string_view next;
};

struct Recommendation {
    std::string_view id;
    std::string_view title;
    std::span<const HomeItem> items; // never empty
};

enum class ParseError : std::uint8_t {
    NotJson, // truncated, trailing bytes, or malformed where read
    NotUtf8,
    WrongType,  // unexpected JSON type or integer overflow
    NoResource, // missing/empty `data` (or `results`), or resource without `id`
    TooLarge,   // exceeds max_body_bytes
    ArenaFull,
    OutOfMemory,
};

[[nodiscard]] std::string_view to_string(ParseError error) noexcept;

class CatalogParser {
  public:
    // 4 MiB (~500-track playlist is ~470 KB; larger lists paginate).
    static constexpr std::size_t kDefaultMaxBodyBytes = std::size_t{4} * 1024 * 1024;

    // 0 fails with TooLarge.
    [[nodiscard]] static std::expected<CatalogParser, ParseError>
    create(std::size_t max_body_bytes = kDefaultMaxBodyBytes) noexcept;

    // Right-sized for one body (~5.7x overhead in simdjson avoids a 24 MB idle parser, #187).
    [[nodiscard]] static std::expected<CatalogParser, ParseError>
    create_for(std::size_t body_bytes, std::size_t max_body_bytes = kDefaultMaxBodyBytes) noexcept;

    CatalogParser(CatalogParser&&) noexcept;
    CatalogParser& operator=(CatalogParser&&) noexcept;
    CatalogParser(const CatalogParser&) = delete;
    CatalogParser& operator=(const CatalogParser&) = delete;
    ~CatalogParser();

    [[nodiscard]] std::expected<std::span<const Song>, ParseError>
    parse_songs(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Only the catalog ids of a list of songs, which may be empty. An entry without one, and a
    // body without the list, are NoResource.
    [[nodiscard]] std::expected<std::span<const std::uint64_t>, ParseError>
    parse_song_ids(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    [[nodiscard]] std::expected<Album, ParseError> parse_album(std::span<const std::byte> body,
                                                               common::LinearArena& arena) noexcept;

    // Drops music videos.
    [[nodiscard]] std::expected<Playlist, ParseError>
    parse_playlist(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Omitted kinds are empty.
    [[nodiscard]] std::expected<SearchResults, ParseError>
    parse_search(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    [[nodiscard]] std::expected<ArtistPage, ParseError>
    parse_artist(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Uses the first chart per kind; omitted kinds are empty.
    [[nodiscard]] std::expected<SearchResults, ParseError>
    parse_charts(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Empty `data` array is valid.
    [[nodiscard]] std::expected<PlaylistPage, ParseError>
    parse_playlist_list(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Drops music videos; empty `data` array is valid.
    [[nodiscard]] std::expected<SongPage, ParseError>
    parse_song_list(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Empty `data` array is valid.
    [[nodiscard]] std::expected<AlbumPage, ParseError>
    parse_album_list(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Drops unsupported kinds and empty groups; ignores `next`.
    [[nodiscard]] std::expected<std::span<const Recommendation>, ParseError>
    parse_recommendations(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Empty `data` array is valid.
    [[nodiscard]] std::expected<std::span<const HomeItem>, ParseError>
    parse_stations(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Drops unsupported kinds; empty `data` array is valid.
    [[nodiscard]] std::expected<std::span<const HomeItem>, ParseError>
    parse_recently_played(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // Two-letter storefront code, or NoResource.
    [[nodiscard]] std::expected<std::string_view, ParseError>
    parse_storefront(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

  private:
    struct Impl;
    explicit CatalogParser(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::net
