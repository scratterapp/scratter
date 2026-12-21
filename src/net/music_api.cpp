// Requests to the Apple Music API (music_api.hpp).

#include "net/music_api.hpp"

#include <algorithm>
#include <array>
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
std::vector<HttpHeader> auth_headers(std::string_view developer_token,
                                     std::string_view user_token = {}) {
    constexpr std::string_view kBearer = "Bearer ";
    std::string authorization;
    authorization.reserve(kBearer.size() + developer_token.size());
    authorization += kBearer;
    authorization += developer_token;

    std::vector<HttpHeader> headers;
    headers.reserve(user_token.empty() ? 1 : 2);
    headers.push_back({.name = "Authorization", .value = std::move(authorization)});
    if (!user_token.empty()) {
        std::string user;
        user.reserve(user_token.size());
        user += user_token;
        headers.push_back({.name = "Music-User-Token", .value = std::move(user)});
    }
    return headers;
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
    url += "/search?types=songs,albums,playlists&limit=";
    url += std::to_string(clamped);
    url += "&term=";
    url += query_escape(term);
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

HttpRequest library_playlists_request(std::string_view developer_token, std::string_view user_token,
                                      std::uint32_t limit, std::string_view origin) {
    const std::uint32_t clamped = std::clamp(limit, std::uint32_t{1}, kMaxLibraryLimit);
    std::string url(origin);
    url += "/v1/me/library/playlists?limit=";
    url += std::to_string(clamped);
    return HttpRequest{
        .url = std::move(url),
        .headers = auth_headers(developer_token, user_token),
    };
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

std::expected<HttpRequest, HttpError>
library_next_request(std::string_view developer_token, std::string_view user_token,
                     std::string_view next_path, std::uint32_t limit, std::string_view origin) {
    if (!valid_library_next(next_path)) {
        return std::unexpected(HttpError::BadRequest);
    }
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

} // namespace am::net
