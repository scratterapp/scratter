#pragma once

// The JavaScript the daemon runs in the player page, one call per string
// (the functions are listed in docs/CEF.md, "What the page offers"). Built
// here, with no CEF types, so the tests can check exactly what the page gets.
//
// Everything that goes into a script is checked to hold only characters that
// can't end the string it sits in: the page is a browser, and a script built
// from an unchecked string is how one gets made to run something else.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

namespace am::daemon {

// amConfigure("<token>"). A developer token is a JWT: base64url pieces
// joined by dots, nothing else, so anything else means it isn't one and no
// script is made.
[[nodiscard]] inline std::optional<std::string> configure_script(std::string_view token) {
    if (token.empty()) {
        return std::nullopt;
    }
    for (const char c : token) {
        const bool base64url = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                               (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!base64url) {
            return std::nullopt;
        }
    }
    std::string script;
    script.reserve(token.size() + 16);
    script += "amConfigure(\"";
    script += token;
    script += "\")";
    return script;
}

// The longest Music-User-Token taken. Apple's are a few hundred characters.
inline constexpr std::size_t kMaxUserTokenBytes = 4096;

// The characters of a JWT and of base64, plain or for addresses.
[[nodiscard]] constexpr bool is_token_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' ||
           c == '/' || c == '=' || c == '-' || c == '_' || c == '.';
}

// Whether `token` looks like a Music-User-Token: base64 (either alphabet,
// with its padding) and dots, nothing else, so it can't end the string it
// sits in. MusicKit's own validateToken() is looser about what it takes, but
// every token Apple hands out fits.
[[nodiscard]] constexpr bool is_user_token_text(std::string_view token) noexcept {
    if (token.empty() || token.size() > kMaxUserTokenBytes) {
        return false;
    }
    for (const char c : token) {
        if (!is_token_char(c)) {
            return false;
        }
    }
    return true;
}

static_assert(is_user_token_text("AkUhd+0/ab=="));
static_assert(!is_user_token_text(""));
static_assert(!is_user_token_text("a\"b"));
static_assert(!is_user_token_text("a b"));

// amSetUserToken("<token>") hands the page the saved Music-User-Token, so
// songs play in full; amSetUserToken("") forgets it (signed out), so they
// play as previews. Nothing for something that isn't a token.
[[nodiscard]] inline std::optional<std::string> user_token_script(std::string_view token) {
    if (!token.empty() && !is_user_token_text(token)) {
        return std::nullopt;
    }
    std::string script;
    script.reserve(token.size() + 20);
    script += "amSetUserToken(\"";
    script += token;
    script += "\")";
    return script;
}

// amLoad("1440833098", "12"): the catalog id and the load's number
// (Playback::song_load(), which the page's am:ended and am:error name), as
// strings, since a JavaScript number can't hold every 64-bit one exactly.
// amLoad("1440833098", "12", "1440833099") names the next song in the queue
// too, unless `next` is 0 (#329).
[[nodiscard]] inline std::string load_song_script(std::uint64_t catalog_id, std::uint64_t load,
                                                  std::uint64_t next = 0) {
    std::string script =
        "amLoad(\"" + std::to_string(catalog_id) + "\", \"" + std::to_string(load) + "\"";
    if (next != 0) {
        script += ", \"" + std::to_string(next) + "\"";
    }
    return script + ")";
}

// amNext("1440833099"): the song after the one loaded, or amNext() if it's 0.
[[nodiscard]] inline std::string next_song_script(std::uint64_t next) {
    return next != 0 ? "amNext(\"" + std::to_string(next) + "\")" : "amNext()";
}

// amSeek(<seconds>), written as a sum of whole numbers: %f would print a comma
// instead of a point under a locale that uses one, and JavaScript would read
// that as two arguments. The films and the player page take the same call.
[[nodiscard]] inline std::string seek_script(std::chrono::microseconds position) {
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(position).count();
    char script[64];
    std::snprintf(script, sizeof script, "amSeek(%lld + %lld / 1000)",
                  static_cast<long long>(millis / 1000), static_cast<long long>(millis % 1000));
    return script;
}

} // namespace am::daemon
