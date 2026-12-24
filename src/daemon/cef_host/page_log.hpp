#pragma once

#include "daemon/cef_host/page_events.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace am::daemon {

inline constexpr std::size_t kMaxLoggedLineBytes = 512;

[[nodiscard]] inline std::string loggable(std::string_view text,
                                          std::size_t max_bytes = kMaxLoggedLineBytes) {
    return printable_text(text, max_bytes);
}

// The scheme is checked per RFC 3986, so "javascript:...&u=https://x" isn't read as one.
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
    if (const std::size_t at = authority.rfind('@'); at != std::string_view::npos) {
        authority = authority.substr(at + 1);
    }
    return loggable(std::string(scheme) + "://" + std::string(authority), 120);
}

} // namespace am::daemon
