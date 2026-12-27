#pragma once

// Apple Music catalog responses into plain structs (spec section 3.3.2, issue
// #105).
//
// The HTTP client (#104) hands over a response body; the parser reads it with
// simdjson's On-Demand API and copies what the window shows (ids, titles,
// artists, durations, artwork) into a LinearArena (#103):
//
//   auto arena = LinearArena::create(1024 * 1024);  // one per view
//   ...
//   // In the HttpClient callback, on the HTTP thread:
//   auto parser = CatalogParser::create_for(response.body.size()); // per answer
//   const auto playlist = parser->parse_playlist(response.body, *arena);
//   if (!playlist) { log to_string(playlist.error()); }
//   for (const Song& song : playlist->tracks) { ... }
//   ...
//   arena->reset(); // the user moved to another view: everything above is gone
//
// What comes out points into the arena, never into the body, so the HTTP
// client can reuse its buffer for the next response straight away.
//
// The body must be followed in memory by kBodyPadding readable bytes, as
// HttpResponse::body always is: simdjson reads up to 64 bytes past the end
// with wide vector loads. A test or fuzzer that makes its own body has to add
// them (tests/catalog_samples.hpp shows how).
//
// What counts as an error:
//   - Anything that isn't one whole JSON document in UTF-8: a body cut short,
//     trailing bytes after it, or a part we read that isn't valid JSON.
//   - A field we read that has the wrong type (a name that's a number, a
//     duration that's negative or a string) or a number that doesn't fit.
//   - A response with no resource in it (`data` missing or empty), or a
//     resource with no `id`.
//   - A full arena. What was copied in before then stays in it, so reset()
//     the arena and try a bigger one.
// A missing optional field is not an error: it's left empty or 0. Fields we
// don't read are skipped without looking inside them: they're only checked
// for UTF-8 and for where they end, so `"genreNames":["a",]` or `"x":tru` in
// one of them doesn't stop the parse. Checking them too would take a second
// pass over the body and most of the speed.
//
// The parser makes all of its own memory in create() and nothing after: a
// parse allocates only in the arena (bench/catalog_parse.cpp checks it). One
// thread at a time; for parsing on two threads, make two parsers.

#include "common/arena_allocator.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>

namespace am::net {

// A picture at a URL with {w} and {h} in it, for the width and height wanted
// (no bigger than width x height, the original's size).
struct Artwork {
    std::string_view url_template;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// A song, from a song, album, playlist or search response ("type": "songs").
struct Song {
    std::string_view id; // Apple's id, as sent ("1440857786", or "i.xyz" in a library)
    std::uint64_t catalog_id =
        0; // the id as a number, the way LoadTrackBody carries it; 0 if it isn't one
    std::string_view title;
    std::string_view artist;
    std::string_view album;
    std::uint64_t duration_micros = 0; // the same unit as TrackChangedBody
    std::uint32_t track_number = 0;
    std::uint32_t disc_number = 0;
    bool explicit_words = false; // Apple's "contentRating" says "explicit"
    Artwork artwork;
};

struct Album {
    std::string_view id;
    std::uint64_t catalog_id = 0;
    std::string_view title;
    std::string_view artist;
    std::string_view release_date; // "2019-05-24", or just a year for some old records
    Artwork artwork;
    std::span<const Song> tracks; // empty in search results, which don't include them
    std::string_view tracks_next; // where the next page of tracks is, or empty
    std::string_view href;        // where Apple keeps it, as HomeItem::href
};

struct Playlist {
    std::string_view id; // "pl.<hex>" in the catalog, or "p.<id>" in a user library
    std::string_view name;
    std::string_view curator;     // who made it: Apple Music, or a person
    std::string_view description; // the standard one, or else the short one
    Artwork artwork;
    std::span<const Song> tracks;
    std::string_view tracks_next;
    std::string_view href;  // where Apple keeps it, as HomeItem::href
    std::string_view added; // as HomeItem::added
    // A library playlist the user can add to ("canEdit"); false when Apple
    // doesn't say, as for catalog playlists.
    bool can_edit = false;
};

struct Artist {
    std::uint64_t id = 0; // the catalog's, never 0
    std::string_view name;
    Artwork artwork;
};

// A search: up to four kinds, each in Apple's order of relevance.
struct SearchResults {
    std::span<const Song> songs;
    std::span<const Album> albums;
    std::span<const Playlist> playlists;
    std::span<const Artist> artists;
};

// One page of playlists (GET /v1/me/library/playlists). `playlists` may be
// empty when the user has none; `next` is the relative URL of the next page,
// or empty on the last page.
struct PlaylistPage {
    std::span<const Playlist> playlists;
    std::string_view next;
};

// One page of songs (GET /v1/me/library/playlists/{id}/tracks). `songs` may
// be empty; `next` is the relative URL of the next page, or empty on the last.
struct SongPage {
    std::span<const Song> songs;
    std::string_view next;
};

enum class HomeItemKind : std::uint8_t { Album, Playlist, Station };

// Something the Home page can show and play: what the three kinds have in
// common.
struct HomeItem {
    HomeItemKind kind = HomeItemKind::Playlist;
    std::string_view id; // "1440857781", "pl.<...>" or "ra.<...>"; "l." and "p." in a library
    std::string_view name;
    std::string_view by; // the album's artist or the playlist's curator; empty for a station
    Artwork artwork;
    // Where Apple keeps it: "/v1/catalog/ca/playlists/pl.<...>", with the user's
    // own store in it. Empty if Apple didn't say.
    std::string_view href;
    // When it came into the user's library, "2026-11-04T15:24:18Z", so later ones
    // compare greater. Empty for what isn't in one.
    std::string_view added;
    // A station that broadcasts (Apple Music 1): a stream, not songs.
    bool is_live = false;
};

// An artist with what their page shows. Either list may be empty.
struct ArtistPage {
    Artist artist;
    std::span<const Song> top_songs;
    std::span<const HomeItem> albums; // the first ones: Apple pages the rest
};

// One page of the user's albums (GET /v1/me/library/albums). `albums` may be
// empty; `next` is the relative URL of the next page, or empty on the last.
struct AlbumPage {
    std::span<const HomeItem> albums;
    std::string_view next;
};

// One group of Home, with the title Apple gives it ("Stations for You").
struct Recommendation {
    std::string_view id;
    std::string_view title;
    std::span<const HomeItem> items; // never empty
};

enum class ParseError : std::uint8_t {
    NotJson,     // not one whole JSON document: cut short, more after it, or a part we read is
                 // malformed
    NotUtf8,     // a byte sequence that isn't UTF-8
    WrongType,   // a field we read has another type, or a number that doesn't fit
    NoResource,  // no `data` (or `results`), an empty one, or a resource without an id
    TooLarge,    // the body is bigger than create()'s max_body_bytes
    ArenaFull,   // the arena ran out of room
    OutOfMemory, // create() couldn't get its memory
};

[[nodiscard]] std::string_view to_string(ParseError error) noexcept;

class CatalogParser {
  public:
    // 4 MiB: a 500-track playlist is about 470 KB, and Apple pages bigger
    // lists anyway (tracks_next).
    static constexpr std::size_t kDefaultMaxBodyBytes = std::size_t{4} * 1024 * 1024;

    // Makes simdjson's buffers for bodies up to `max_body_bytes`, once. 0
    // is refused with TooLarge.
    [[nodiscard]] static std::expected<CatalogParser, ParseError>
    create(std::size_t max_body_bytes = kDefaultMaxBodyBytes) noexcept;

    // A parser just big enough for one body of `body_bytes`, to read an answer
    // and drop again: simdjson holds about 5.7 bytes for each byte it can take,
    // so one kept for the biggest answer is 24 MB that's mostly idle (#187).
    // A body over `max_body_bytes` still gets TooLarge from the parse.
    [[nodiscard]] static std::expected<CatalogParser, ParseError>
    create_for(std::size_t body_bytes, std::size_t max_body_bytes = kDefaultMaxBodyBytes) noexcept;

    CatalogParser(CatalogParser&&) noexcept;
    CatalogParser& operator=(CatalogParser&&) noexcept;
    CatalogParser(const CatalogParser&) = delete;
    CatalogParser& operator=(const CatalogParser&) = delete;
    ~CatalogParser();

    // GET /v1/catalog/{storefront}/songs/{id}, or /songs?ids=...: every song
    // in `data`.
    [[nodiscard]] std::expected<std::span<const Song>, ParseError>
    parse_songs(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/catalog/{storefront}/albums/{id}: the first album in `data`,
    // with its tracks.
    [[nodiscard]] std::expected<Album, ParseError> parse_album(std::span<const std::byte> body,
                                                               common::LinearArena& arena) noexcept;

    // GET /v1/catalog/{storefront}/playlists/{id}: the first playlist in
    // `data`, with its tracks. Music videos in a playlist are left out.
    [[nodiscard]] std::expected<Playlist, ParseError>
    parse_playlist(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/catalog/{storefront}/search?types=songs,albums,playlists,artists:
    // any kind Apple left out (no matches, or not asked for) is empty.
    [[nodiscard]] std::expected<SearchResults, ParseError>
    parse_search(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/catalog/{storefront}/artists/{id}?views=top-songs&include=albums:
    // the first artist in `data`.
    [[nodiscard]] std::expected<ArtistPage, ParseError>
    parse_artist(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/catalog/{storefront}/charts?types=songs,albums,playlists: the
    // first chart of each kind, which is the most played one. Any kind Apple
    // left out is empty.
    [[nodiscard]] std::expected<SearchResults, ParseError>
    parse_charts(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/me/library/playlists: a page of the user's playlists (may be
    // empty), with its `next` pagination path if any.
    [[nodiscard]] std::expected<PlaylistPage, ParseError>
    parse_playlist_list(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/me/library/playlists/{id}/tracks: a page of songs (may be empty;
    // music videos are left out), with its `next` pagination path if any.
    [[nodiscard]] std::expected<SongPage, ParseError>
    parse_song_list(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/me/library/albums: a page of the user's albums (may be empty),
    // with its `next` pagination path if any.
    [[nodiscard]] std::expected<AlbumPage, ParseError>
    parse_album_list(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/me/recommendations: the groups of the user's Home page, in
    // Apple's order (may be empty). Kinds we can't show are left out, and so
    // is a group with nothing left in it. Only what's in this answer: a `next`
    // for more groups, or for more of a long group, is dropped.
    [[nodiscard]] std::expected<std::span<const Recommendation>, ParseError>
    parse_recommendations(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/me/recent/radio-stations: stations, the last played first (may
    // be empty).
    [[nodiscard]] std::expected<std::span<const HomeItem>, ParseError>
    parse_stations(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/me/recent/played: albums, playlists and stations, the last played
    // first (may be empty). Other kinds are left out.
    [[nodiscard]] std::expected<std::span<const HomeItem>, ParseError>
    parse_recently_played(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

    // GET /v1/me/storefront: the store's two letters ("ca"), or NoResource.
    [[nodiscard]] std::expected<std::string_view, ParseError>
    parse_storefront(std::span<const std::byte> body, common::LinearArena& arena) noexcept;

  private:
    struct Impl;
    explicit CatalogParser(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::net
