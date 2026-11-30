#pragma once

// Making what the hidden browser says safe to put in the daemon's log. The
// page's console lines and the addresses it asks for come from code Apple
// serves, so before they're printed:
//
//   loggable(line)       control characters become '?', so a line can't move
//                        the terminal's cursor or change its colours, and a
//                        long one is cut
//   origin_for_log(url)  only "https://host": a path, query or fragment can
//                        hold a token, and "user:password@" is dropped too
//
// No CEF types here, so the tests check both in every build.

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace am::daemon {

// The longest page line the log keeps.
inline constexpr std::size_t kMaxLoggedLineBytes = 512;

[[nodiscard]] inline std::string loggable(std::string_view text,
                                          std::size_t max_bytes = kMaxLoggedLineBytes) {
    const std::string_view kept = text.substr(0, std::min(text.size(), max_bytes));
    std::string out;
    out.reserve(kept.size());
    for (const char c : kept) {
        const auto byte = static_cast<unsigned char>(c);
        out += byte < 0x20 || byte == 0x7F ? '?' : c;
    }
    return out;
}

// "https://api.music.apple.com" from a whole address. Anything that isn't
// scheme://host comes out as "(an address)".
[[nodiscard]] inline std::string origin_for_log(std::string_view url) {
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return "(an address)";
    }
    const std::string_view scheme = url.substr(0, scheme_end);
    std::string_view authority = url.substr(scheme_end + 3);
    authority = authority.substr(0, authority.find_first_of("/?#"));
    // "user:password@host": keep the host only.
    if (const std::size_t at = authority.rfind('@'); at != std::string_view::npos) {
        authority = authority.substr(at + 1);
    }
    return loggable(std::string(scheme) + "://" + std::string(authority), 120);
}

} // namespace am::daemon
