#pragma once

// Reading the host out of an https:// address, for the lists of sites the
// daemon's hidden browser may load (daemon/cef_host/page_policy.hpp), and
// whether an address is one of Apple's cover pictures, which both the daemon
// and the window fetch (#320). Everything here is constexpr, so the tests
// check it at compile time too.

#include <cstddef>
#include <optional>
#include <string_view>

namespace am::common {

namespace url_detail {

[[nodiscard]] constexpr char lower(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] constexpr bool is_host_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '.';
}

} // namespace url_detail

[[nodiscard]] constexpr bool same_ignoring_case(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (url_detail::lower(a[i]) != url_detail::lower(b[i])) {
            return false;
        }
    }
    return true;
}

// Whether `text` starts with `prefix`, ignoring case, the way schemes compare.
[[nodiscard]] constexpr bool starts_with_ignoring_case(std::string_view text,
                                                       std::string_view prefix) noexcept {
    return text.size() >= prefix.size() &&
           same_ignoring_case(text.substr(0, prefix.size()), prefix);
}

// Whether `host` is `domain` or a name under it: "x.apple.com", but not
// "evilapple.com", since the name before has to end at a dot.
[[nodiscard]] constexpr bool is_under(std::string_view host, std::string_view domain) noexcept {
    if (same_ignoring_case(host, domain)) {
        return true;
    }
    return host.size() > domain.size() + 1 &&
           same_ignoring_case(host.substr(host.size() - domain.size()), domain) &&
           host[host.size() - domain.size() - 1] == '.';
}

// Whether `host` is a plain host name: letters, digits, '-' and '.', with no
// empty name between the dots.
[[nodiscard]] constexpr bool is_plain_host(std::string_view host) noexcept {
    if (host.empty() || host.front() == '.' || host.back() == '.' ||
        host.find("..") != std::string_view::npos) {
        return false; // "", ".apple.com", "apple.com." or "api..apple.com"
    }
    for (const char c : host) {
        if (!url_detail::is_host_char(c)) {
            return false;
        }
    }
    return true;
}

// The host of an https:// address on the usual port ("api.music.apple.com"
// from "https://api.music.apple.com:443/v1?x"), or nothing for any other
// address, or one with "user@" in it.
[[nodiscard]] constexpr std::optional<std::string_view> https_host(std::string_view url) noexcept {
    constexpr std::string_view kHttps = "https://";
    if (!starts_with_ignoring_case(url, kHttps)) {
        return std::nullopt;
    }
    url.remove_prefix(kHttps.size());
    // The host runs up to the path, query or fragment.
    std::size_t end = 0;
    while (end < url.size() && url[end] != '/' && url[end] != '?' && url[end] != '#') {
        ++end;
    }
    std::string_view host = url.substr(0, end);
    if (host.find('@') != std::string_view::npos) {
        return std::nullopt; // "https://apple.com@evil.example/" goes to evil.example
    }
    if (const std::size_t colon = host.find(':'); colon != std::string_view::npos) {
        if (host.substr(colon + 1) != "443") {
            return std::nullopt;
        }
        host = host.substr(0, colon);
    }
    if (!is_plain_host(host)) {
        return std::nullopt;
    }
    return host;
}

// Whether `url` is a cover art link the desktop's media widget and the window
// may fetch: https:// to Apple's covers under mzstatic.com, with nothing in it
// that isn't a printable character. Those fetches happen outside the browser,
// so the list is shorter than the player page's.
[[nodiscard]] constexpr bool is_cover_art_url(std::string_view url) noexcept {
    for (const char c : url) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte >= 0x7F) {
            return false;
        }
    }
    const std::optional<std::string_view> host = https_host(url);
    return host.has_value() && is_under(*host, "mzstatic.com");
}

} // namespace am::common
