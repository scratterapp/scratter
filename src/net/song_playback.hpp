#pragma once

// Apple's requests for playing a song without a browser (#187): where it is, its parts and the
// licence for them. Only with AM_WITH_NATIVE_PLAYER. Apple doesn't document them.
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

} // namespace am::net
