#pragma once

// Apple's requests for playing a song without a browser (#187): where it is, its parts and the
// licence for them. Only with AM_WITH_NATIVE_PLAYER. Apple doesn't document them.
//
// The answers hold song addresses and licences: don't log them. HttpResponse::body's padding is
// needed (net/http_client.hpp).

#include "net/http_client.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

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

// `url` is another only in tests.
[[nodiscard]] HttpRequest web_playback_request(std::string_view developer_token,
                                               std::string_view user_token, std::uint64_t song_id,
                                               std::string_view url = kWebPlaybackUrl);

[[nodiscard]] std::expected<SongAddresses, SongFailure>
read_web_playback(const HttpResponse& response);

} // namespace am::net
