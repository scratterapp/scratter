#pragma once

// Requests to the Apple Music API (https://api.music.apple.com), ready for
// HttpClient: catalog search, the signed-in user's library playlists and tracks,
// and what's on their Home page (get()), and adding tracks to a playlist, making
// a new one, or saving something to their library or favorites (post()).
//
//   const auto token = read_developer_token(*saved);  // developer_token.hpp
//   http->get(catalog_search_request(token->text, "us", "daft punk", 5));
//   // then, in the callback: parser.parse_search(response.body, arena)
//
// Catalog requests need only the developer token. Library requests (/v1/me/*)
// also carry the Music-User-Token from the Apple ID sign-in (#127).
//
// What Apple answers that isn't a 200, for the error message:
//   401  the developer token is expired, revoked, or signed wrong
//   403  the token is fine but isn't allowed this (a user token is missing)
//   404  no such storefront or resource
//   429  too many requests: wait and try again

#include "net/http_client.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace am::net {

inline constexpr std::string_view kMusicApiOrigin = "https://api.music.apple.com";

// Apple lets a search return at most 25 of each kind, and a library page at
// most 100 items.
inline constexpr std::uint32_t kMaxSearchLimit = 25;
inline constexpr std::uint32_t kMaxLibraryLimit = 100;
// Home comes in at most this many groups, and the stations played lately in at
// most this many.
inline constexpr std::uint32_t kMaxRecommendations = 30;
inline constexpr std::uint32_t kMaxRecentStations = 10;
inline constexpr std::uint32_t kMaxRecentlyPlayed = 10; // Apple's most per page
// Apple answers /songs?ids= for at most this many ids at once.
inline constexpr std::size_t kMaxSongIdsPerRequest = 300;

// A storefront is a country's store, named by its two-letter code in lower
// case ("us", "gb", "jp"). The catalog differs between them.
[[nodiscard]] constexpr bool valid_storefront(std::string_view storefront) noexcept {
    return storefront.size() == 2 && storefront[0] >= 'a' && storefront[0] <= 'z' &&
           storefront[1] >= 'a' && storefront[1] <= 'z';
}

// Writes `text` the way a URL query wants it: letters, digits and - . _ ~ as
// they are, a space as '+' (which Apple's search asks for), and every other
// byte as %XX.
[[nodiscard]] std::string query_escape(std::string_view text);

// Whether `path` is a safe relative pagination URL from a library response's
// `next` field: starts with "/v1/me/library/", stays inside that path (no
// "..", backslashes or fragments), and contains only visible ASCII.
[[nodiscard]] bool valid_library_next(std::string_view path) noexcept;

// GET /v1/catalog/{storefront}/search for songs, albums, playlists and artists
// matching `term`, up to `limit` of each (1 to kMaxSearchLimit; anything else
// is clamped). The answer goes to CatalogParser::parse_search(). `origin` is
// Apple's unless a test points it at a server of its own on this machine.
[[nodiscard]] HttpRequest catalog_search_request(std::string_view developer_token,
                                                 std::string_view storefront, std::string_view term,
                                                 std::uint32_t limit,
                                                 std::string_view origin = kMusicApiOrigin);

// GET /v1/catalog/{storefront}/charts for that store's most played songs, albums
// and playlists, up to `limit` of each (clamped as for a search). The answer goes
// to CatalogParser::parse_charts().
[[nodiscard]] HttpRequest catalog_charts_request(std::string_view developer_token,
                                                 std::string_view storefront, std::uint32_t limit,
                                                 std::string_view origin = kMusicApiOrigin);

// GET /v1/catalog/{storefront}/songs?ids=a,b,c for those songs' names, at most
// kMaxSongIdsPerRequest of them (the rest of `ids` is left out). Ids Apple
// doesn't know are missing from the answer, which goes to
// CatalogParser::parse_songs().
[[nodiscard]] HttpRequest catalog_songs_request(std::string_view developer_token,
                                                std::string_view storefront,
                                                std::span<const std::uint64_t> ids,
                                                std::string_view origin = kMusicApiOrigin);

// GET /v1/catalog/{storefront}/artists/{artist_id} with the artist's top songs
// and first albums. The answer goes to CatalogParser::parse_artist().
[[nodiscard]] HttpRequest catalog_artist_request(std::string_view developer_token,
                                                 std::string_view storefront,
                                                 std::uint64_t artist_id,
                                                 std::string_view origin = kMusicApiOrigin);

// What a song in the catalog belongs to.
enum class SongParent : std::uint8_t { Artist, Album };

// GET /v1/catalog/{storefront}/songs/{song_id}/artists or .../albums for the first
// of them. The answer goes to CatalogParser::parse_artist() or parse_album().
[[nodiscard]] HttpRequest catalog_song_parent_request(std::string_view developer_token,
                                                      std::string_view storefront,
                                                      std::uint64_t song_id, SongParent parent,
                                                      std::string_view origin = kMusicApiOrigin);

// GET /v1/me/library/playlists for the signed-in user's playlists, up to
// `limit` per page (1 to kMaxLibraryLimit; clamped). Needs both tokens. The
// answer goes to CatalogParser::parse_playlist_list().
[[nodiscard]] HttpRequest library_playlists_request(std::string_view developer_token,
                                                    std::string_view user_token,
                                                    std::uint32_t limit = kMaxLibraryLimit,
                                                    std::string_view origin = kMusicApiOrigin);

// GET /v1/me/library/albums for the albums in the signed-in user's library, up
// to `limit` per page (1 to kMaxLibraryLimit; clamped). Needs both tokens. The
// answer goes to CatalogParser::parse_album_list().
[[nodiscard]] HttpRequest library_albums_request(std::string_view developer_token,
                                                 std::string_view user_token,
                                                 std::uint32_t limit = kMaxLibraryLimit,
                                                 std::string_view origin = kMusicApiOrigin);

// GET /v1/me/library/songs for all the songs in the signed-in user's library, as
// library_albums_request(). The answer goes to CatalogParser::parse_song_list().
[[nodiscard]] HttpRequest library_songs_request(std::string_view developer_token,
                                                std::string_view user_token,
                                                std::uint32_t limit = kMaxLibraryLimit,
                                                std::string_view origin = kMusicApiOrigin);

// GET /v1/me/library/playlists/{playlist_id}/tracks, up to `limit` per page
// (1 to kMaxLibraryLimit; clamped). Needs both tokens. Refuses
// (HttpError::BadRequest) an empty, "." or ".." playlist_id. The answer goes
// to CatalogParser::parse_song_list().
[[nodiscard]] std::expected<HttpRequest, HttpError> library_playlist_tracks_request(
    std::string_view developer_token, std::string_view user_token, std::string_view playlist_id,
    std::uint32_t limit = kMaxLibraryLimit, std::string_view origin = kMusicApiOrigin);

// Follows a `next` relative URL from a library page response. Refuses
// (HttpError::BadRequest) any path valid_library_next() rejects. Preserves
// `limit` (clamped 1..kMaxLibraryLimit) when `next_path` omits it, since
// Apple's `next` links drop `limit` and would otherwise fall back to 25.
[[nodiscard]] std::expected<HttpRequest, HttpError>
library_next_request(std::string_view developer_token, std::string_view user_token,
                     std::string_view next_path, std::uint32_t limit = kMaxLibraryLimit,
                     std::string_view origin = kMusicApiOrigin);

// GET /v1/me/recommendations: the groups of albums, playlists and stations on
// the signed-in user's Home page. Needs both tokens. The answer goes to
// CatalogParser::parse_recommendations().
[[nodiscard]] HttpRequest recommendations_request(std::string_view developer_token,
                                                  std::string_view user_token,
                                                  std::string_view origin = kMusicApiOrigin);

// GET /v1/me/recent/radio-stations: the stations the user played lately, the
// mood ones (Feel Good) too. Needs both tokens. The answer goes to
// CatalogParser::parse_stations().
[[nodiscard]] HttpRequest recent_stations_request(std::string_view developer_token,
                                                  std::string_view user_token,
                                                  std::string_view origin = kMusicApiOrigin);

// GET /v1/me/recent/played: the albums, playlists and stations the user played
// last. Needs both tokens. The answer goes to
// CatalogParser::parse_recently_played().
[[nodiscard]] HttpRequest recently_played_request(std::string_view developer_token,
                                                  std::string_view user_token,
                                                  std::string_view origin = kMusicApiOrigin);

// GET /v1/me/storefront: which country's store the signed-in user has. Needs
// both tokens. The answer goes to CatalogParser::parse_storefront().
[[nodiscard]] HttpRequest storefront_request(std::string_view developer_token,
                                             std::string_view user_token,
                                             std::string_view origin = kMusicApiOrigin);

// Whether `href` is a playlist's or an album's address as Apple writes it, in a
// store's catalog or the user's library, and nothing else: "/v1/catalog/ca/
// playlists/pl.x" or "/v1/me/library/albums/l.x".
[[nodiscard]] bool valid_item_href(std::string_view href) noexcept;

// GET {href}/tracks for the first kMaxLibraryLimit songs of a playlist or an
// album from the Home page (HomeItem::href). Needs both tokens: a mix made for
// the user is nobody else's. Refuses (HttpError::BadRequest) what
// valid_item_href() does. The answer goes to CatalogParser::parse_song_list().
[[nodiscard]] std::expected<HttpRequest, HttpError>
item_tracks_request(std::string_view developer_token, std::string_view user_token,
                    std::string_view href, std::string_view origin = kMusicApiOrigin);

// Whether `path` is where Apple says the next songs of such a playlist or album
// are: a valid_item_href(), then "/tracks?" and a plain query.
[[nodiscard]] bool valid_item_next(std::string_view path) noexcept;

// Follows the `next` address in an answer to item_tracks_request(), as
// library_next_request() does for the library's. Refuses (HttpError::BadRequest)
// what valid_item_next() does.
[[nodiscard]] std::expected<HttpRequest, HttpError>
item_next_request(std::string_view developer_token, std::string_view user_token,
                  std::string_view next_path, std::string_view origin = kMusicApiOrigin);

// What a track's id names: a catalog song's number, or a library song ("i.x").
enum class TrackKind : std::uint8_t { CatalogSong, LibrarySong };

struct TrackRef {
    std::string_view id;
    TrackKind kind = TrackKind::CatalogSong;
};

// POST /v1/me/library/playlists/{playlist_id}/tracks, adding `tracks` to the
// end of a playlist the user can edit (Playlist::can_edit). Needs both tokens.
// Send it with HttpClient::post(), which sends it once, and read the answer
// with add_tracks_result(). Refuses (HttpError::BadRequest) an empty, "." or
// ".." playlist_id, no tracks, or an empty track id.
[[nodiscard]] std::expected<HttpRequest, HttpError>
add_playlist_tracks_request(std::string_view developer_token, std::string_view user_token,
                            std::string_view playlist_id, std::span<const TrackRef> tracks,
                            std::string_view origin = kMusicApiOrigin);

enum class AddTracksResult : std::uint8_t {
    Added,    // Apple answered 2xx (204, or 201 for a new playlist)
    NotAdded, // never sent, or turned down with a 4xx
    Unknown,  // may or may not have happened: look before adding again
};

// The most a new playlist's name may be, in bytes. Apple doesn't say what it
// takes; this is plenty for a name.
inline constexpr std::size_t kMaxPlaylistNameBytes = 200;

// Whether a new playlist can be called `name`: valid UTF-8, at most
// kMaxPlaylistNameBytes, and more than spaces and control characters.
[[nodiscard]] bool valid_playlist_name(std::string_view name) noexcept;

// POST /v1/me/library/playlists, making a playlist called `name` with `tracks`
// in it. Needs both tokens. Sent and read like add_playlist_tracks_request().
// Refuses (HttpError::BadRequest) a name valid_playlist_name() does, no tracks,
// or an empty track id.
[[nodiscard]] std::expected<HttpRequest, HttpError>
create_playlist_request(std::string_view developer_token, std::string_view user_token,
                        std::string_view name, std::span<const TrackRef> tracks,
                        std::string_view origin = kMusicApiOrigin);

// What an add_playlist_tracks_request() or a create_playlist_request() came to.
[[nodiscard]] AddTracksResult add_tracks_result(const HttpResponse& response) noexcept;

// What of the catalog can go into the user's library or favorites.
enum class CatalogKind : std::uint8_t { Song, Album, Playlist };
enum class SaveTo : std::uint8_t { Library, Favorites };

struct CatalogRef {
    CatalogKind kind = CatalogKind::Song;
    std::string_view id;
};

// Whether `id` is a catalog id of that kind: digits for a song or an album,
// "pl.<...>" for a playlist. A library's ids ("i.", "l.", "p.") are neither.
[[nodiscard]] bool valid_catalog_id(CatalogKind kind, std::string_view id) noexcept;

// The album or playlist at `href` when it's one in a store's catalog
// ("/v1/catalog/ca/albums/1"); nothing for a library's, a station, or anything
// else. The id points into `href`.
[[nodiscard]] std::optional<CatalogRef> catalog_ref_from_href(std::string_view href) noexcept;

// POST /v1/me/library?ids[songs]=ID or /v1/me/favorites?ids[songs]=ID (also
// albums and playlists), with no body. Needs both tokens. Sent and read like
// add_playlist_tracks_request(); Apple answers 202. Neither can be undone
// through the API. Refuses (HttpError::BadRequest) what valid_catalog_id() does.
[[nodiscard]] std::expected<HttpRequest, HttpError>
save_request(std::string_view developer_token, std::string_view user_token, SaveTo to,
             CatalogRef item, std::string_view origin = kMusicApiOrigin);

} // namespace am::net
