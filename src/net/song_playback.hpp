#pragma once

// Apple's requests for playing a song without a browser (#187): where it is, its parts and the
// licence for them. Only with AM_WITH_NATIVE_PLAYER. Apple doesn't document them.
//
// In order: web_playback_request() says where things are; GET the certificate and the playlist
// there, with no token; widevine_pssh() of the playlist's key id goes to the CDM; and
// song_licence_request() takes the CDM's request to the licence server.
//
// The answers hold song addresses and licences: don't log them. HttpResponse::body's padding is
// needed (net/http_client.hpp).

#include "net/http_client.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::net {

// Apple's answer to this says where a song and its licence are.
inline constexpr std::string_view kWebPlaybackUrl =
    "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/webPlayback";

enum class SongError : std::uint8_t {
    Network,         // no answer
    TooManyRequests, // 429
    Token,           // Apple refused the developer token
    SignIn,          // Apple refused the user's sign-in
    NotPlayable,     // this song can't play here
    License,         // the licence server said no
    Other,           // another status, or an answer we can't read
};

[[nodiscard]] constexpr std::string_view to_string(SongError error) noexcept {
    switch (error) {
    case SongError::Network:
        return "no answer from Apple";
    case SongError::TooManyRequests:
        return "too many requests";
    case SongError::Token:
        return "the developer token was refused";
    case SongError::SignIn:
        return "the sign-in was refused";
    case SongError::NotPlayable:
        return "the song can't play here";
    case SongError::License:
        return "the licence was refused";
    case SongError::Other:
        break;
    }
    return "an answer we can't use";
}

struct SongFailure {
    // Apple's failureType, or the licence's status and errorCode, if any. No secrets.
    std::string detail{};
    SongError error = SongError::Other;
};

// From the web playback answer. The playlist is the 256 kbit/s AAC one.
struct SongAddresses {
    std::string playlist{};
    std::string certificate{};
    std::string key_server{};
};

// A byte range of a file. A length of 0 is the whole file.
struct SongPart {
    std::string url;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    double seconds = 0;
};

using SongKeyId = std::array<std::byte, 16>;

struct SongPlaylist {
    std::string key_uri; // as the playlist has it, for the licence server
    SongPart start;      // what every part needs before it; empty url if nothing
    std::vector<SongPart> parts;
    SongKeyId key_id{};
};

// `url` is another only in tests.
[[nodiscard]] HttpRequest web_playback_request(std::string_view developer_token,
                                               std::string_view user_token, std::uint64_t song_id,
                                               std::string_view url = kWebPlaybackUrl);

[[nodiscard]] std::expected<SongAddresses, SongFailure>
read_web_playback(const HttpResponse& response);

// The result is the response's body.
[[nodiscard]] std::expected<std::span<const std::byte>, SongFailure>
read_certificate(const HttpResponse& response);

// Relative addresses in it are resolved against `url`, where it came from.
[[nodiscard]] std::expected<SongPlaylist, SongFailure>
read_song_playlist(const HttpResponse& response, std::string_view url);

// The `pssh` box that asks the CDM for the key of `key_id`.
[[nodiscard]] constexpr std::array<std::byte, 52> widevine_pssh(const SongKeyId& key_id) noexcept {
    // Box size, "pssh", version and flags, Widevine's system id, the data's size, and the data:
    // a protobuf with algorithm AES-CTR and one key id.
    constexpr std::array<std::uint8_t, 36> kHeader = {
        0,    0,    0,    52,   'p',  's',  's',  'h',  0,    0,    0,    0,
        0xed, 0xef, 0x8b, 0xa9, 0x79, 0xd6, 0x4a, 0xce, 0xa3, 0xc8, 0x27, 0xdc,
        0xd5, 0x1d, 0x21, 0xed, 0,    0,    0,    20,   0x08, 0x01, 0x12, 0x10};
    std::array<std::byte, 52> box{};
    for (std::size_t i = 0; i < kHeader.size(); ++i) {
        box[i] = std::byte{kHeader[i]};
    }
    for (std::size_t i = 0; i < key_id.size(); ++i) {
        box[kHeader.size() + i] = key_id[i];
    }
    return box;
}

// The tokens go to `key_server` only if it's https under apple.com; otherwise there is no
// request. `challenge` is the CDM's licence request.
[[nodiscard]] std::expected<HttpRequest, SongFailure>
song_licence_request(std::string_view developer_token, std::string_view user_token,
                     std::string_view key_server, std::string_view key_uri,
                     std::span<const std::byte> challenge, std::uint64_t song_id);

[[nodiscard]] std::expected<std::vector<std::byte>, SongFailure>
read_song_licence(const HttpResponse& response);

} // namespace am::net
