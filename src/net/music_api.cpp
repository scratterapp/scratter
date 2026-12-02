// Requests to the Apple Music API (music_api.hpp).

#include "net/music_api.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <utility>
#include <vector>

namespace am::net {

std::string query_escape(std::string_view text) {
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
        } else if (c == ' ') {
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
    // The token goes straight into the one string that carries it, and that
    // string is moved, not copied, into the request, so HttpClient's wipe
    // (http_client.cpp) reaches the only copy. A brace list of headers would
    // copy it out of an initializer_list nobody wipes.
    constexpr std::string_view kBearer = "Bearer ";
    std::string authorization;
    authorization.reserve(kBearer.size() + developer_token.size());
    authorization += kBearer;
    authorization += developer_token;
    std::vector<HttpHeader> headers;
    headers.push_back({.name = "Authorization", .value = std::move(authorization)});
    return HttpRequest{
        .url = std::move(url),
        .headers = std::move(headers),
    };
}

} // namespace am::net
