#pragma once

// Requests to the Apple Music API (https://api.music.apple.com). Catalog
// endpoints need only the developer token; /v1/me/* also require the
// Music-User-Token (#127).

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

// Apple's per-request limits.
inline constexpr std::uint32_t kMaxSearchLimit = 25;
inline constexpr std::uint32_t kMaxLibraryLimit = 100;
inline constexpr std::uint32_t kMaxRecommendations = 30;
inline constexpr std::uint32_t kMaxRecentStations = 10;
inline constexpr std::uint32_t kMaxRecentlyPlayed = 10;
inline constexpr std::size_t kMaxSongIdsPerRequest = 300;

// Lowercase two-letter store country code ("us", "gb", "jp").
[[nodiscard]] constexpr bool valid_storefront(std::string_view storefront) noexcept {
    return storefront.size() == 2 && storefront[0] >= 'a' && storefront[0] <= 'z' &&
           storefront[1] >= 'a' && storefront[1] <= 'z';
}

// Encodes space as '+' (expected by Apple's search) and other non-unreserved bytes as %XX.
[[nodiscard]] std::string query_escape(std::string_view text);

// Safe relative "/v1/me/library/" pagination URL (no "..", '\\', '#', or non-visible ASCII).
[[nodiscard]] bool valid_library_next(std::string_view path) noexcept;

// Clamps limit to 1..kMaxSearchLimit; `origin` is overridden in tests.
[[nodiscard]] HttpRequest catalog_search_request(std::string_view developer_token,
                                                 std::string_view storefront, std::string_view term,
                                                 std::uint32_t limit,
                                                 std::string_view origin = kMusicApiOrigin);

[[nodiscard]] HttpRequest catalog_charts_request(std::string_view developer_token,
                                                 std::string_view storefront, std::uint32_t limit,
                                                 std::string_view origin = kMusicApiOrigin);

// Truncates `ids` to kMaxSongIdsPerRequest.
[[nodiscard]] HttpRequest catalog_songs_request(std::string_view developer_token,
                                                std::string_view storefront,
                                                std::span<const std::uint64_t> ids,
                                                std::string_view origin = kMusicApiOrigin);

[[nodiscard]] HttpRequest catalog_artist_request(std::string_view developer_token,
                                                 std::string_view storefront,
                                                 std::uint64_t artist_id,
                                                 std::string_view origin = kMusicApiOrigin);

enum class SongParent : std::uint8_t { Artist, Album };

[[nodiscard]] HttpRequest catalog_song_parent_request(std::string_view developer_token,
                                                      std::string_view storefront,
                                                      std::uint64_t song_id, SongParent parent,
                                                      std::string_view origin = kMusicApiOrigin);

// Library list requests clamp limit to 1..kMaxLibraryLimit.
[[nodiscard]] HttpRequest library_playlists_request(std::string_view developer_token,
                                                    std::string_view user_token,
                                                    std::uint32_t limit = kMaxLibraryLimit,
                                                    std::string_view origin = kMusicApiOrigin);

[[nodiscard]] HttpRequest library_albums_request(std::string_view developer_token,
                                                 std::string_view user_token,
                                                 std::uint32_t limit = kMaxLibraryLimit,
                                                 std::string_view origin = kMusicApiOrigin);

[[nodiscard]] HttpRequest library_songs_request(std::string_view developer_token,
                                                std::string_view user_token,
                                                std::uint32_t limit = kMaxLibraryLimit,
                                                std::string_view origin = kMusicApiOrigin);

// BadRequest on empty, "." or ".." playlist_id.
[[nodiscard]] std::expected<HttpRequest, HttpError> library_playlist_tracks_request(
    std::string_view developer_token, std::string_view user_token, std::string_view playlist_id,
    std::uint32_t limit = kMaxLibraryLimit, std::string_view origin = kMusicApiOrigin);

// BadRequest if valid_library_next() fails. Adds `limit` when omitted, since Apple's `next` links
// drop it and would default to 25.
[[nodiscard]] std::expected<HttpRequest, HttpError>
library_next_request(std::string_view developer_token, std::string_view user_token,
                     std::string_view next_path, std::uint32_t limit = kMaxLibraryLimit,
                     std::string_view origin = kMusicApiOrigin);

[[nodiscard]] HttpRequest recommendations_request(std::string_view developer_token,
                                                  std::string_view user_token,
                                                  std::string_view origin = kMusicApiOrigin);

[[nodiscard]] HttpRequest recent_stations_request(std::string_view developer_token,
                                                  std::string_view user_token,
                                                  std::string_view origin = kMusicApiOrigin);

[[nodiscard]] HttpRequest recently_played_request(std::string_view developer_token,
                                                  std::string_view user_token,
                                                  std::string_view origin = kMusicApiOrigin);

[[nodiscard]] HttpRequest storefront_request(std::string_view developer_token,
                                             std::string_view user_token,
                                             std::string_view origin = kMusicApiOrigin);

// e.g. "/v1/catalog/ca/playlists/pl.x" or "/v1/me/library/albums/l.x".
[[nodiscard]] bool valid_item_href(std::string_view href) noexcept;

// Needs both tokens (personalized mixes are private). BadRequest if valid_item_href() fails.
[[nodiscard]] std::expected<HttpRequest, HttpError>
item_tracks_request(std::string_view developer_token, std::string_view user_token,
                    std::string_view href, std::string_view origin = kMusicApiOrigin);

// Matches valid_item_href() + "/tracks?" + plain query.
[[nodiscard]] bool valid_item_next(std::string_view path) noexcept;

// BadRequest if valid_item_next() fails.
[[nodiscard]] std::expected<HttpRequest, HttpError>
item_next_request(std::string_view developer_token, std::string_view user_token,
                  std::string_view next_path, std::string_view origin = kMusicApiOrigin);

// Numeric catalog id or library id ("i.x").
enum class TrackKind : std::uint8_t { CatalogSong, LibrarySong };

struct TrackRef {
    std::string_view id;
    TrackKind kind = TrackKind::CatalogSong;
};

// Send with HttpClient::post() and read with add_tracks_result().
// BadRequest on empty, "." or ".." playlist_id, empty tracks, or empty track id.
[[nodiscard]] std::expected<HttpRequest, HttpError>
add_playlist_tracks_request(std::string_view developer_token, std::string_view user_token,
                            std::string_view playlist_id, std::span<const TrackRef> tracks,
                            std::string_view origin = kMusicApiOrigin);

enum class AddTracksResult : std::uint8_t {
    Added,    // Apple answered 2xx (204, or 201 for a new playlist)
    NotAdded, // never sent, or turned down with a 4xx
    Unknown,  // may or may not have happened: look before adding again
};

// Our limit; Apple documents none.
inline constexpr std::size_t kMaxPlaylistNameBytes = 200;

// Valid UTF-8, <= kMaxPlaylistNameBytes, with at least one non-space, non-control byte.
[[nodiscard]] bool valid_playlist_name(std::string_view name) noexcept;

// Send with HttpClient::post() and read with add_tracks_result().
// BadRequest on invalid name, empty tracks, or empty track id.
[[nodiscard]] std::expected<HttpRequest, HttpError>
create_playlist_request(std::string_view developer_token, std::string_view user_token,
                        std::string_view name, std::span<const TrackRef> tracks,
                        std::string_view origin = kMusicApiOrigin);

[[nodiscard]] AddTracksResult add_tracks_result(const HttpResponse& response) noexcept;

enum class CatalogKind : std::uint8_t { Song, Album, Playlist };
enum class SaveTo : std::uint8_t { Library, Favorites };

struct CatalogRef {
    CatalogKind kind = CatalogKind::Song;
    std::string_view id;
};

// Digits for Song/Album, "pl.<...>" for Playlist (rejects library "i.", "l.", "p." ids).
[[nodiscard]] bool valid_catalog_id(CatalogKind kind, std::string_view id) noexcept;

// Catalog album/playlist href only; returned id points into `href`.
[[nodiscard]] std::optional<CatalogRef> catalog_ref_from_href(std::string_view href) noexcept;

// POST /v1/me/library or /v1/me/favorites (no body, returns 202, irreversible via API).
// BadRequest if valid_catalog_id() fails.
[[nodiscard]] std::expected<HttpRequest, HttpError>
save_request(std::string_view developer_token, std::string_view user_token, SaveTo to,
             CatalogRef item, std::string_view origin = kMusicApiOrigin);

} // namespace am::net
