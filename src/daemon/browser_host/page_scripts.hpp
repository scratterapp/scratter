#pragma once

// Scripts run in the player page (docs/PLAYER.md). Everything put into one is checked so it can't
// break out of its string.

#include "common/ipc_messages.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

namespace am::daemon {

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

inline constexpr std::size_t kMaxUserTokenBytes = 4096;

[[nodiscard]] constexpr bool is_token_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' ||
           c == '/' || c == '=' || c == '-' || c == '_' || c == '.';
}

// Base64 and dots only, so it can't end the string it sits in.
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

// Sent as strings: JavaScript numbers can't hold every 64-bit value.
[[nodiscard]] inline std::string load_song_script(std::uint64_t catalog_id, std::uint64_t load,
                                                  std::uint64_t next = 0) {
    std::string script =
        "amLoad(\"" + std::to_string(catalog_id) + "\", \"" + std::to_string(load) + "\"";
    if (next != 0) {
        script += ", \"" + std::to_string(next) + "\"";
    }
    return script + ")";
}

[[nodiscard]] inline std::string next_song_script(std::uint64_t next) {
    return next != 0 ? "amNext(\"" + std::to_string(next) + "\")" : "amNext()";
}

[[nodiscard]] inline std::string similar_script(std::uint64_t load) {
    return "amSimilar(\"" + std::to_string(load) + "\")";
}

[[nodiscard]] inline std::optional<std::string> station_script(std::string_view id,
                                                               std::uint64_t number) {
    if (!common::is_station_id(id)) { // letters, digits and -._ only
        return std::nullopt;
    }
    std::string script = "amStation(\"";
    script += id;
    script += "\", \"";
    script += std::to_string(number);
    script += "\")";
    return script;
}

[[nodiscard]] inline std::string drop_station_script(std::uint64_t number) {
    return "amDropStation(\"" + std::to_string(number) + "\")";
}

// Whole numbers, because %f prints a comma under some locales and JavaScript would read two
// arguments.
[[nodiscard]] inline std::string seek_script(std::chrono::microseconds position) {
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(position).count();
    char script[64];
    std::snprintf(script, sizeof script, "amSeek(%lld + %lld / 1000)",
                  static_cast<long long>(millis / 1000), static_cast<long long>(millis % 1000));
    return script;
}

} // namespace am::daemon
