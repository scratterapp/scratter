#pragma once

// Requests to the Apple Music API (https://api.music.apple.com), ready for
// HttpClient::get(). Only the catalog search so far; the library views add
// albums and playlists the same way.
//
//   const auto token = read_developer_token(*saved);  // developer_token.hpp
//   http->get(catalog_search_request(token->text, "us", "daft punk", 5));
//   // then, in the callback: parser.parse_search(response.body, arena)
//
// Catalog requests need only the developer token. Anything about the user's
// own library will also need the Music-User-Token from the login (#3).
//
// What Apple answers that isn't a 200, for the error message:
//   401  the developer token is expired, revoked, or signed wrong
//   403  the token is fine but isn't allowed this (a user token is missing)
//   404  no such storefront or resource
//   429  too many requests: wait and try again

#include "net/http_client.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace am::net {

inline constexpr std::string_view kMusicApiOrigin = "https://api.music.apple.com";

// Apple lets a search return at most 25 of each kind.
inline constexpr std::uint32_t kMaxSearchLimit = 25;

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

// GET /v1/catalog/{storefront}/search for songs, albums and playlists
// matching `term`, up to `limit` of each (1 to kMaxSearchLimit; anything else
// is clamped). The answer goes to CatalogParser::parse_search(). `origin` is
// Apple's unless a test points it at a server of its own on this machine.
[[nodiscard]] HttpRequest catalog_search_request(std::string_view developer_token,
                                                 std::string_view storefront, std::string_view term,
                                                 std::uint32_t limit,
                                                 std::string_view origin = kMusicApiOrigin);

} // namespace am::net
