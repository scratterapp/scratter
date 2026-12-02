#pragma once

// Which addresses the daemon's hidden browser may load. The browser runs
// MusicKit JS, code that Apple serves and we can't read ahead of time, with
// the developer token in reach, so it's kept to the sites the page on show
// needs (spec 3.1.1). Each page gets its own list:
//
//   any page          player.invalid           our own pages, served from
//                                              memory (docs/CEF.md)
//   the player page   *.apple.com              MusicKit JS, the Apple Music API,
//                                              playback and its license server
//                     *.mzstatic.com           Apple's cover art and other
//                                              static files
//   the sign-in       *.apple.com              Apple's sign-in pages (#127)
//     window          *.mzstatic.com           the same static files
//                     *.cdn-apple.com          the sign-in pages' scripts and
//                                              styles
//   the test films    cdn.jsdelivr.net         Shaka Player
//                     storage.googleapis.com   the films themselves
//                     proxy.uat.widevine.com   the films' license server
//
// The films' hosts are kept off the player page's list on purpose: anyone can
// publish on the first two, so a script on the player page could hand the
// token to them in an address. And the films never need Apple's sites.
//
// Everything else is refused, both as a page to go to (CefRequestHandler::
// OnBeforeBrowse) and as something a page asks for (OnBeforeResourceLoad).
// Only https:// counts, on its usual port. data: and blob: addresses don't
// leave the browser, so they're allowed: MusicKit and Shaka build media
// streams out of blob: addresses.
//
// No CEF types here, so the tests check the lists in every build.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace am::daemon {

// Which page the browser shows, and so which list applies.
enum class PageSites : std::uint8_t {
    Player, // the Apple Music player page, with the developer token in reach
    Film,   // the Widevine or clear test film
    SignIn, // Apple's sign-in window, which MusicKit opens from the player page
};

// Our own pages' host, allowed for every page.
inline constexpr std::string_view kOwnPagesHost = "player.invalid";

// The player page's sites, with every name under them ("apple.com" lets in
// "js-cdn.music.apple.com" and "apple.com" itself).
inline constexpr std::array<std::string_view, 2> kPlayerDomains{"apple.com", "mzstatic.com"};

// The sign-in window's sites, with every name under them.
inline constexpr std::array<std::string_view, 3> kSignInDomains{"apple.com", "mzstatic.com",
                                                                "cdn-apple.com"};

// The test films' hosts, by their exact names only.
inline constexpr std::array<std::string_view, 3> kFilmHosts{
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
        if (!is_host_char(c)) {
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

} // namespace page_policy_detail

// Whether `host` (a bare host name, no port) is on the list for `sites`.
[[nodiscard]] constexpr bool is_allowed_host(std::string_view host, PageSites sites) noexcept {
    using namespace page_policy_detail;
    if (!is_plain_host(host)) {
        return false;
    }
    if (same_ignoring_case(host, kOwnPagesHost)) {
        return true;
    }
    switch (sites) {
    case PageSites::Player:
        for (const std::string_view domain : kPlayerDomains) {
            if (is_under(host, domain)) {
                return true;
            }
        }
        return false;
    case PageSites::SignIn:
        for (const std::string_view domain : kSignInDomains) {
            if (is_under(host, domain)) {
                return true;
            }
        }
        return false;
    case PageSites::Film:
        for (const std::string_view allowed : kFilmHosts) {
            if (same_ignoring_case(host, allowed)) {
                return true;
            }
        }
        return false;
    }
    return false;
}

// Whether the browser may load `url`, a whole address as CEF gives it, while
// it shows the page `sites` names.
[[nodiscard]] constexpr bool is_allowed_url(std::string_view url, PageSites sites) noexcept {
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
    const std::optional<std::string_view> host = https_host(url);
    return host.has_value() && is_allowed_host(*host, sites);
}

// Whether `url` is a cover art link the desktop's media widget and the window
// may fetch: https:// to Apple's covers under mzstatic.com, with nothing in it
// that isn't a printable character. Those fetches happen outside the browser,
// so the list is shorter than the player page's.
[[nodiscard]] constexpr bool is_cover_art_url(std::string_view url) noexcept {
    using namespace page_policy_detail;
    for (const char c : url) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte >= 0x7F) {
            return false;
        }
    }
    const std::optional<std::string_view> host = https_host(url);
    return host.has_value() && is_under(*host, "mzstatic.com");
}

} // namespace am::daemon
