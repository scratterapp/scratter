#pragma once

// Which addresses the daemon's hidden browser may load. The browser runs
// MusicKit JS, code that Apple serves and we can't read ahead of time, with
// the developer token in reach, so it's kept to the sites the two built-in
// pages need (spec 3.1.1):
//
//   player.invalid           our own pages, served from memory (docs/CEF.md)
//   *.apple.com              MusicKit JS, the Apple Music API, playback and its
//                            license server, and later the Apple ID sign-in
//   *.mzstatic.com           Apple's cover art and other static files
//   cdn.jsdelivr.net         Shaka Player, for the test films
//   storage.googleapis.com   the test films themselves
//   proxy.uat.widevine.com   the test film's license server
//
// Everything else is refused, both as a page to go to (CefRequestHandler::
// OnBeforeBrowse) and as something a page asks for (OnBeforeResourceLoad).
// Only https:// counts, on its usual port. data: and blob: addresses don't
// leave the browser, so they're allowed: MusicKit and Shaka build media
// streams out of blob: addresses.
//
// No CEF types here, so the tests check the list in every build.

#include <array>
#include <cstddef>
#include <string_view>

namespace am::daemon {

// Hosts allowed with every name under them ("apple.com" lets in
// "js-cdn.music.apple.com" and "apple.com" itself).
inline constexpr std::array<std::string_view, 2> kAllowedDomains{"apple.com", "mzstatic.com"};

// Hosts allowed only by their exact name.
inline constexpr std::array<std::string_view, 4> kAllowedHosts{
    "player.invalid",
    "cdn.jsdelivr.net",
    "storage.googleapis.com",
    "proxy.uat.widevine.com",
};

namespace page_policy_detail {

[[nodiscard]] constexpr char lower(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] constexpr bool same_ignoring_case(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (lower(a[i]) != lower(b[i])) {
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

[[nodiscard]] constexpr bool is_host_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '.';
}

} // namespace page_policy_detail

// Whether `host` (a bare host name, no port) is on the lists above.
[[nodiscard]] constexpr bool is_allowed_host(std::string_view host) noexcept {
    using namespace page_policy_detail;
    if (host.empty() || host.front() == '.' || host.back() == '.' ||
        host.find("..") != std::string_view::npos) {
        return false; // "", ".apple.com", "apple.com." or "api..apple.com" aren't plain names
    }
    for (const char c : host) {
        if (!is_host_char(c)) {
            return false;
        }
    }
    for (const std::string_view allowed : kAllowedHosts) {
        if (same_ignoring_case(host, allowed)) {
            return true;
        }
    }
    for (const std::string_view domain : kAllowedDomains) {
        if (same_ignoring_case(host, domain)) {
            return true;
        }
        // "x.apple.com", but not "evilapple.com": the name before has to end
        // at a dot.
        if (host.size() > domain.size() + 1 &&
            same_ignoring_case(host.substr(host.size() - domain.size()), domain) &&
            host[host.size() - domain.size() - 1] == '.') {
            return true;
        }
    }
    return false;
}

// Whether the browser may load `url`, a whole address as CEF gives it.
[[nodiscard]] constexpr bool is_allowed_url(std::string_view url) noexcept {
    using namespace page_policy_detail;
    // Schemes compare without case (Chromium hands them over in lower case
    // anyway), so all three are checked the same way.
    if (starts_with_ignoring_case(url, "data:")) {
        return true;
    }
    // blob:https://player.invalid/1f0c…: a blob belongs to the page that made
    // it, so it's allowed when that page's address is.
    if (starts_with_ignoring_case(url, "blob:")) {
        url.remove_prefix(5);
        if (starts_with_ignoring_case(url, "blob:")) {
            return false; // a blob of a blob isn't a thing
        }
    }
    constexpr std::string_view kHttps = "https://";
    if (!starts_with_ignoring_case(url, kHttps)) {
        return false;
    }
    url.remove_prefix(kHttps.size());
    // The host runs up to the path, query or fragment.
    std::size_t end = 0;
    while (end < url.size() && url[end] != '/' && url[end] != '?' && url[end] != '#') {
        ++end;
    }
    std::string_view host = url.substr(0, end);
    if (host.find('@') != std::string_view::npos) {
        return false; // "https://apple.com@evil.example/" goes to evil.example
    }
    if (const std::size_t colon = host.find(':'); colon != std::string_view::npos) {
        if (host.substr(colon + 1) != "443") {
            return false;
        }
        host = host.substr(0, colon);
    }
    return is_allowed_host(host);
}

} // namespace am::daemon
