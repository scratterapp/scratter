#pragma once

// Events from the player page's "am:" console lines (docs/PLAYER.md). The page runs Apple's
// JavaScript, so it's untrusted: a line that isn't exactly right is refused whole. am:token carries
// a secret: never print it, wipe it once parsed.

#include "common/telemetry_shm.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace am::daemon {

enum class PageEventKind : std::uint8_t {
    Ready,
    Track,
    State,
    Ended,
    Error,
    SignIn,
    // Never from a page line. PageEvent::text holds the sign-in page's address, a secret (#165).
    SignInPage,
    UserToken,
    Similar,
    Station,
};

enum class PageSignIn : std::uint8_t {
    SignedIn,
    Cancelled,
    Failed,
};

enum class PageError : std::uint8_t {
    Token,
    NotFound,
    NotPlayable,
    Network,
    License,
    SignIn,
    TooManyRequests,
    Other,
};

struct PageTrack {
    std::uint64_t catalog_id = 0;
    std::string title;
    std::string artist;
    std::string album;
    std::string artwork_url;
    std::chrono::milliseconds duration{};
    bool preview = false;
};

struct PageEvent {
    PageEventKind kind = PageEventKind::Ready;
    common::PlaybackState state = common::PlaybackState::Stopped;
    PageError error = PageError::Other;
    PageTrack track;
    std::string text;
    PageSignIn sign_in = PageSignIn::Failed;
    std::string user_token;
    // 0 for events about no particular amLoad(). For Station, the amStation()'s number.
    std::uint64_t load = 0;
    // Similar: catalog ids, at least one. Station: catalog ids, or none.
    std::vector<std::uint64_t> songs{};
};

// In one am:similar or am:station.
inline constexpr std::size_t kMaxPageSongs = 50;

inline constexpr std::size_t kMaxPageEventBytes = 8192;

inline constexpr std::size_t kMaxErrorTextBytes = 512;

inline constexpr std::chrono::milliseconds kMaxSongDuration = std::chrono::hours{24};

[[nodiscard]] constexpr bool is_page_event(std::string_view line) noexcept {
    return line.starts_with("am:");
}

// The error never quotes the line, which may hold a secret.
[[nodiscard]] std::expected<PageEvent, std::string_view> parse_page_event(std::string_view line);

// Control characters (C1 too, which some terminals read as escapes) and invalid UTF-8 become '?'.
[[nodiscard]] std::string printable_text(std::string_view text, std::size_t max_bytes);

[[nodiscard]] constexpr std::string_view page_error_name(PageError error) noexcept {
    switch (error) {
    case PageError::Token:
        return "token";
    case PageError::NotFound:
        return "not-found";
    case PageError::NotPlayable:
        return "not-playable";
    case PageError::Network:
        return "network";
    case PageError::License:
        return "license";
    case PageError::SignIn:
        return "sign-in";
    case PageError::TooManyRequests:
        return "too-many-requests";
    case PageError::Other:
        return "other";
    }
    return "other";
}

} // namespace am::daemon
