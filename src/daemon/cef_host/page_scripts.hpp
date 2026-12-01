#pragma once

// The JavaScript the daemon runs in the player page, one call per string
// (the functions are listed in docs/CEF.md, "What the page offers"). Built
// here, with no CEF types, so the tests can check exactly what the page gets.
//
// Everything that goes into a script is checked to hold only characters that
// can't end the string it sits in: the page is a browser, and a script built
// from an unchecked string is how one gets made to run something else.

#include <chrono>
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

// amLoad("1440833098"): the catalog id as a string, since a JavaScript number
// can't hold every 64-bit id exactly.
[[nodiscard]] inline std::string load_song_script(std::uint64_t catalog_id) {
    return "amLoad(\"" + std::to_string(catalog_id) + "\")";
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
