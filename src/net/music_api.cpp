// Requests to the Apple Music API (music_api.hpp).

#include "net/music_api.hpp"

#include <simdjson.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace am::net {

namespace {

std::string percent_escape(std::string_view text, bool space_as_plus) {
    constexpr std::array<char, 16> kHex{'0', '1', '2', '3', '4', '5', '6', '7',
                                        '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
    std::string out;
    out.reserve(text.size() * 3);
    for (const char c : text) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                                c == '~';
        if (unreserved) {
            out.push_back(c);
        } else if (space_as_plus && c == ' ') {
            out.push_back('+');
        } else {
            const auto byte = static_cast<unsigned char>(c);
            out.push_back('%');
            out.push_back(kHex[byte >> 4U]);
            out.push_back(kHex[byte & 0x0FU]);
        }
    }
    return out;
}

// Each token goes straight into the one string that carries it, and that
// string is moved, not copied, into the request, so HttpClient's wipe
// (http_client.cpp) reaches the only copy. A brace list of headers would copy
// it out of an initializer_list nobody wipes.
// `room` leaves space for headers the caller adds, so the vector never moves
// the tokens to a bigger block.
std::vector<HttpHeader> auth_headers(std::string_view developer_token,
                                     std::string_view user_token = {}, std::size_t room = 0) {
    constexpr std::string_view kBearer = "Bearer ";
    std::string authorization;
    authorization.reserve(kBearer.size() + developer_token.size());
    authorization += kBearer;
    authorization += developer_token;

    std::vector<HttpHeader> headers;
    headers.reserve((user_token.empty() ? 1 : 2) + room);
    headers.push_back({.name = "Authorization", .value = std::move(authorization)});
    if (!user_token.empty()) {
        std::string user;
        user.reserve(user_token.size());
        user += user_token;
        headers.push_back({.name = "Music-User-Token", .value = std::move(user)});
    }
    return headers;
}

// `text` as the inside of a JSON string.
void append_json_escaped(std::string& out, std::string_view text) {
    constexpr std::string_view kHex = "0123456789abcdef";
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte < 0x20U) {
            out += "\\u00";
            out += kHex[byte >> 4U];
            out += kHex[byte & 0x0FU];
        } else {
            out += c;
        }
    }
}

bool valid_tracks(std::span<const TrackRef> tracks) noexcept {
    return !tracks.empty() &&
           std::ranges::none_of(tracks, [](const TrackRef& track) { return track.id.empty(); });
}

// `tracks` as a JSON object: {"data":[{"id":"1","type":"songs"}]}.
void append_tracks(std::string& out, std::span<const TrackRef> tracks) {
    out += R"({"data":[)";
    for (const TrackRef& track : tracks) {
        if (out.back() == '}') {
            out += ',';
        }
        out += R"({"id":")";
        append_json_escaped(out, track.id);
        out += R"(","type":")";
        out += track.kind == TrackKind::LibrarySong ? "library-songs" : "songs";
        out += R"("})";
    }
    out += "]}";
}

HttpRequest json_post(std::string url, std::string body, std::string_view developer_token,
                      std::string_view user_token) {
    std::vector<HttpHeader> headers = auth_headers(developer_token, user_token, 1);
    headers.push_back({.name = "Content-Type", .value = "application/json"});
    return HttpRequest{
        .url = std::move(url),
        .headers = std::move(headers),
        .body = std::move(body),
    };
}

} // namespace

std::string query_escape(std::string_view text) { return percent_escape(text, true); }

bool valid_library_next(std::string_view path) noexcept {
    constexpr std::string_view kPrefix = "/v1/me/library/";
    if (!path.starts_with(kPrefix) || path.size() == kPrefix.size()) {
        return false;
    }
    if (path.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char c : path) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20U || byte >= 0x7FU || c == '\\' || c == '#') {
            return false;
        }
    }
    return true;
}

HttpRequest catalog_search_request(std::string_view developer_token, std::string_view storefront,
                                   std::string_view term, std::uint32_t limit,
                                   std::string_view origin) {
    const std::uint32_t clamped = std::clamp(limit, std::uint32_t{1}, kMaxSearchLimit);
    std::string url(origin);
    url += "/v1/catalog/";
    url += query_escape(storefront);
    url += "/search?types=songs,albums,playlists,artists&limit=";
    url += std::to_string(clamped);
    url += "&term=";
    url += query_escape(term);
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token),
    };
}

HttpRequest catalog_charts_request(std::string_view developer_token, std::string_view storefront,
                                   std::uint32_t limit, std::string_view origin) {
    const std::uint32_t clamped = std::clamp(limit, std::uint32_t{1}, kMaxSearchLimit);
    std::string url(origin);
    url += "/v1/catalog/";
    url += query_escape(storefront);
    url += "/charts?types=songs,albums,playlists&limit=";
    url += std::to_string(clamped);
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token),
    };
}

HttpRequest catalog_songs_request(std::string_view developer_token, std::string_view storefront,
                                  std::span<const std::uint64_t> ids, std::string_view origin) {
    std::string url(origin);
    url += "/v1/catalog/";
    url += query_escape(storefront);
    url += "/songs?ids=";
    const std::size_t count = std::min(ids.size(), kMaxSongIdsPerRequest);
    for (std::size_t i = 0; i < count; ++i) {
        if (i != 0) {
            url += ',';
        }
        url += std::to_string(ids[i]);
    }
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token),
    };
}

HttpRequest catalog_artist_request(std::string_view developer_token, std::string_view storefront,
                                   std::uint64_t artist_id, std::string_view origin) {
    std::string url(origin);
    url += "/v1/catalog/";
    url += query_escape(storefront);
    url += "/artists/";
    url += std::to_string(artist_id);
    url += "?views=top-songs&include=albums";
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token),
    };
}

HttpRequest catalog_song_parent_request(std::string_view developer_token,
                                        std::string_view storefront, std::uint64_t song_id,
                                        SongParent parent, std::string_view origin) {
    std::string url(origin);
    url += "/v1/catalog/";
    url += query_escape(storefront);
    url += "/songs/";
    url += std::to_string(song_id);
    url += parent == SongParent::Artist ? "/artists?limit=1" : "/albums?limit=1";
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token),
    };
}

// GET {origin}/v1/me/library/{kind}, the first page of up to `limit`.
static HttpRequest library_list_request(std::string_view developer_token,
                                        std::string_view user_token, std::string_view kind,
                                        std::uint32_t limit, std::string_view origin) {
    const std::uint32_t clamped = std::clamp(limit, std::uint32_t{1}, kMaxLibraryLimit);
    std::string url(origin);
    url += "/v1/me/library/";
    url += kind;
    url += "?limit=";
    url += std::to_string(clamped);
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token, user_token),
    };
}

HttpRequest library_playlists_request(std::string_view developer_token, std::string_view user_token,
                                      std::uint32_t limit, std::string_view origin) {
    return library_list_request(developer_token, user_token, "playlists", limit, origin);
}

HttpRequest library_albums_request(std::string_view developer_token, std::string_view user_token,
                                   std::uint32_t limit, std::string_view origin) {
    return library_list_request(developer_token, user_token, "albums", limit, origin);
}

HttpRequest library_songs_request(std::string_view developer_token, std::string_view user_token,
                                  std::uint32_t limit, std::string_view origin) {
    return library_list_request(developer_token, user_token, "songs", limit, origin);
}

std::expected<HttpRequest, HttpError>
library_playlist_tracks_request(std::string_view developer_token, std::string_view user_token,
                                std::string_view playlist_id, std::uint32_t limit,
                                std::string_view origin) {
    if (playlist_id.empty() || playlist_id == "." || playlist_id == "..") {
        return std::unexpected(HttpError::BadRequest);
    }
    const std::uint32_t clamped = std::clamp(limit, std::uint32_t{1}, kMaxLibraryLimit);
    std::string url(origin);
    url += "/v1/me/library/playlists/";
    url += percent_escape(playlist_id, false);
    url += "/tracks?limit=";
    url += std::to_string(clamped);
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token, user_token),
    };
}

// GET {origin}{next_path}, with a `limit` when Apple's link has none.
static HttpRequest next_page_request(std::string_view developer_token, std::string_view user_token,
                                     std::string_view next_path, std::uint32_t limit,
                                     std::string_view origin) {
    std::string url(origin);
    url += next_path;
    const auto query = next_path.find('?');
    const bool has_limit = query != std::string_view::npos &&
                           (next_path.find("?limit=", query) != std::string_view::npos ||
                            next_path.find("&limit=", query) != std::string_view::npos);
    if (!has_limit) {
        const std::uint32_t clamped = std::clamp(limit, std::uint32_t{1}, kMaxLibraryLimit);
        url += query == std::string_view::npos ? "?limit=" : "&limit=";
        url += std::to_string(clamped);
    }
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token, user_token),
    };
}

std::expected<HttpRequest, HttpError>
library_next_request(std::string_view developer_token, std::string_view user_token,
                     std::string_view next_path, std::uint32_t limit, std::string_view origin) {
    if (!valid_library_next(next_path)) {
        return std::unexpected(HttpError::BadRequest);
    }
    return next_page_request(developer_token, user_token, next_path, limit, origin);
}

HttpRequest recommendations_request(std::string_view developer_token, std::string_view user_token,
                                    std::string_view origin) {
    return HttpRequest{
        .url = std::string(origin) +
               "/v1/me/recommendations?limit=" + std::to_string(kMaxRecommendations),
        .headers = auth_headers(developer_token, user_token),
    };
}

HttpRequest recent_stations_request(std::string_view developer_token, std::string_view user_token,
                                    std::string_view origin) {
    return HttpRequest{
        .url = std::string(origin) +
               "/v1/me/recent/radio-stations?limit=" + std::to_string(kMaxRecentStations),
        .headers = auth_headers(developer_token, user_token),
    };
}

HttpRequest recently_played_request(std::string_view developer_token, std::string_view user_token,
                                    std::string_view origin) {
    return HttpRequest{
        .url = std::string(origin) +
               "/v1/me/recent/played?limit=" + std::to_string(kMaxRecentlyPlayed),
        .headers = auth_headers(developer_token, user_token),
    };
}

HttpRequest storefront_request(std::string_view developer_token, std::string_view user_token,
                               std::string_view origin) {
    return HttpRequest{
        .url = std::string(origin) + "/v1/me/storefront",
        .headers = auth_headers(developer_token, user_token),
    };
}

bool valid_item_href(std::string_view href) noexcept {
    constexpr std::string_view kCatalog = "/v1/catalog/";
    constexpr std::string_view kLibrary = "/v1/me/library/";
    if (href.starts_with(kCatalog)) {
        href.remove_prefix(kCatalog.size());
        if (href.size() < 3 || !valid_storefront(href.substr(0, 2)) || href[2] != '/') {
            return false;
        }
        href.remove_prefix(3);
    } else if (href.starts_with(kLibrary)) {
        href.remove_prefix(kLibrary.size());
    } else {
        return false;
    }
    const std::size_t slash = href.find('/');
    if (slash == std::string_view::npos) {
        return false;
    }
    const std::string_view kind = href.substr(0, slash);
    const std::string_view id = href.substr(slash + 1);
    return (kind == "playlists" || kind == "albums") && !id.empty() && id != "." && id != ".." &&
           std::ranges::all_of(id, [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '.' || c == '-' || c == '_';
           });
}

std::expected<HttpRequest, HttpError> item_tracks_request(std::string_view developer_token,
                                                          std::string_view user_token,
                                                          std::string_view href,
                                                          std::string_view origin) {
    if (!valid_item_href(href)) {
        return std::unexpected(HttpError::BadRequest);
    }
    return HttpRequest{
        .url = std::string(origin) + std::string(href) +
               "/tracks?limit=" + std::to_string(kMaxLibraryLimit),
        .headers = auth_headers(developer_token, user_token),
    };
}

bool valid_item_next(std::string_view path) noexcept {
    constexpr std::string_view kTracks = "/tracks?";
    const std::size_t at = path.find(kTracks);
    if (at == std::string_view::npos || !valid_item_href(path.substr(0, at))) {
        return false;
    }
    const std::string_view query = path.substr(at + kTracks.size());
    return !query.empty() && std::ranges::all_of(query, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               std::string_view{"=&-_.,%"}.contains(c);
    });
}

std::expected<HttpRequest, HttpError> item_next_request(std::string_view developer_token,
                                                        std::string_view user_token,
                                                        std::string_view next_path,
                                                        std::string_view origin) {
    if (!valid_item_next(next_path)) {
        return std::unexpected(HttpError::BadRequest);
    }
    return next_page_request(developer_token, user_token, next_path, kMaxLibraryLimit, origin);
}

std::expected<HttpRequest, HttpError> add_playlist_tracks_request(std::string_view developer_token,
                                                                  std::string_view user_token,
                                                                  std::string_view playlist_id,
                                                                  std::span<const TrackRef> tracks,
                                                                  std::string_view origin) {
    if (playlist_id.empty() || playlist_id == "." || playlist_id == ".." || !valid_tracks(tracks)) {
        return std::unexpected(HttpError::BadRequest);
    }
    std::string url(origin);
    url += "/v1/me/library/playlists/";
    url += percent_escape(playlist_id, false);
    url += "/tracks";

    std::string body;
    append_tracks(body, tracks);
    return json_post(std::move(url), std::move(body), developer_token, user_token);
}

bool valid_playlist_name(std::string_view name) noexcept {
    return name.size() <= kMaxPlaylistNameBytes &&
           std::ranges::any_of(name,
                               [](char c) { return static_cast<unsigned char>(c) > 0x20U; }) &&
           simdjson::validate_utf8(name.data(), name.size());
}

std::expected<HttpRequest, HttpError> create_playlist_request(std::string_view developer_token,
                                                              std::string_view user_token,
                                                              std::string_view name,
                                                              std::span<const TrackRef> tracks,
                                                              std::string_view origin) {
    if (!valid_playlist_name(name) || !valid_tracks(tracks)) {
        return std::unexpected(HttpError::BadRequest);
    }
    std::string url(origin);
    url += "/v1/me/library/playlists";

    std::string body = R"({"attributes":{"name":")";
    append_json_escaped(body, name);
    body += R"("},"relationships":{"tracks":)";
    append_tracks(body, tracks);
    body += "}}";
    return json_post(std::move(url), std::move(body), developer_token, user_token);
}

bool valid_catalog_id(CatalogKind kind, std::string_view id) noexcept {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (kind != CatalogKind::Playlist) {
        return !id.empty() && std::ranges::all_of(id, digit);
    }
    constexpr std::string_view kPrefix = "pl.";
    return id.size() > kPrefix.size() && id.starts_with(kPrefix) &&
           std::ranges::all_of(id.substr(kPrefix.size()), [&](char c) {
               return digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' ||
                      c == '-' || c == '_';
           });
}

std::optional<CatalogRef> catalog_ref_from_href(std::string_view href) noexcept {
    if (!href.starts_with("/v1/catalog/") || !valid_item_href(href)) {
        return std::nullopt;
    }
    const std::size_t slash = href.rfind('/');
    const CatalogRef item{.kind = href.substr(0, slash).ends_with("/albums")
                                      ? CatalogKind::Album
                                      : CatalogKind::Playlist,
                          .id = href.substr(slash + 1)};
    if (!valid_catalog_id(item.kind, item.id)) {
        return std::nullopt;
    }
    return item;
}

std::expected<HttpRequest, HttpError> save_request(std::string_view developer_token,
                                                   std::string_view user_token, SaveTo to,
                                                   CatalogRef item, std::string_view origin) {
    if (!valid_catalog_id(item.kind, item.id)) {
        return std::unexpected(HttpError::BadRequest);
    }
    std::string url(origin);
    url += to == SaveTo::Library ? "/v1/me/library" : "/v1/me/favorites";
    switch (item.kind) {
    case CatalogKind::Song:
        url += "?ids[songs]=";
        break;
    case CatalogKind::Album:
        url += "?ids[albums]=";
        break;
    case CatalogKind::Playlist:
        url += "?ids[playlists]=";
        break;
    }
    url += item.id;
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token, user_token),
    };
}

AddTracksResult add_tracks_result(const HttpResponse& response) noexcept {
    if (response.error != HttpError::None) {
        return response.maybe_sent ? AddTracksResult::Unknown : AddTracksResult::NotAdded;
    }
    if (response.status >= 200 && response.status < 300) {
        return AddTracksResult::Added;
    }
    if (response.status >= 400 && response.status < 500) {
        return AddTracksResult::NotAdded;
    }
    return AddTracksResult::Unknown;
}

} // namespace am::net
