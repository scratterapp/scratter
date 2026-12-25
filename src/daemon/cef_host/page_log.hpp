#pragma once

// Making what the hidden browser says safe to put in the daemon's log. The
// page's console lines and the addresses it asks for come from code Apple
// serves, so before they're printed:
//
//   loggable(line)       control characters (C1 ones too) and bytes that
//                        aren't UTF-8 become '?', so a line can't move the
//                        terminal's cursor or change its colours, and a long
//                        one is cut at a character boundary (printable_text()
//                        in page_events.hpp). Anything as long as a token is
//                        left out
//   origin_for_log(url)  only "https://host": a path, query or fragment can
//                        hold a token, and "user:password@" is dropped too.
//                        Anything that doesn't start with a real scheme
//                        (javascript:…?u=https://x) shows as "(an address)"
//
// No CEF types here, so the tests check both in every build.

#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_scripts.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace am::daemon {

// The longest page line the log keeps.
inline constexpr std::size_t kMaxLoggedLineBytes = 512;

// A run of base64 or JWT characters this long could be a token: Apple's are a
// few hundred. Inside a web address its +, / and = are %2B, %2F and %3D. A
// song's artwork address is hidden with it, which nobody misses.
inline constexpr std::size_t kTokenLikeBytes = 64;

[[nodiscard]] inline std::string loggable(std::string_view text,
                                          std::size_t max_bytes = kMaxLoggedLineBytes) {
    std::string shown;
    while (!text.empty()) {
        std::size_t run = 0;
        while (run < text.size() && (is_token_char(text[run]) || text[run] == '%')) {
            ++run;
        }
        if (run >= kTokenLikeBytes) {
            shown += "(hidden)";
        } else {
            run = std::max<std::size_t>(run, 1);
            shown += text.substr(0, run);
        }
        text.remove_prefix(run);
    }
    return printable_text(shown, max_bytes);
}

// "https://api.music.apple.com" from a whole address. Anything that isn't
// scheme://host comes out as "(an address)". The scheme is letters, digits,
// '+', '-' and '.', starting with a letter, up to the first ':' (RFC 3986), so
// "javascript:fetch('/x?t=eyJ…&u=https://evil')" isn't read as one whose
// scheme runs up to the "://" in its query.
[[nodiscard]] inline std::string origin_for_log(std::string_view url) {
    constexpr std::string_view kNone = "(an address)";
    const auto is_letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    const auto is_scheme_char = [&is_letter](char c) {
        return is_letter(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
    };
    const std::size_t colon = url.find(':');
    if (colon == std::string_view::npos || colon == 0 || !is_letter(url.front()) ||
        !url.substr(colon).starts_with("://")) {
        return std::string(kNone);
    }
    const std::string_view scheme = url.substr(0, colon);
    for (const char c : scheme) {
        if (!is_scheme_char(c)) {
            return std::string(kNone);
        }
    }
    std::string_view authority = url.substr(colon + 3);
    authority = authority.substr(0, authority.find_first_of("/?#\\"));
    // "user:password@host": keep the host only.
    if (const std::size_t at = authority.rfind('@'); at != std::string_view::npos) {
        authority = authority.substr(at + 1);
    }
    return loggable(std::string(scheme) + "://" + std::string(authority), 120);
}

} // namespace am::daemon
