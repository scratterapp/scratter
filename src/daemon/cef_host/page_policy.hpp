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
// No CEF types here, so the tests check the lists in every build. Reading
// the host out of an address is common/https_url.hpp's.

#include "common/https_url.hpp"

#include <array>
#include <atomic>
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

// The player page's sites again, as a content security policy for the page.
// For QtWebEngine (#426), which sends a redirect on its way and only then asks
// whether it may, cancelling it if not, so a refused one could still reach its
// server. The page's own process checks this policy before a redirect is
// followed. It covers what the page asks for itself, not what a frame of
// Apple's does: that frame has its own policy, and never the developer token.
// Nor does it stop <link rel=preconnect> or WebRTC, which don't ask allows()
// either (#531). In QtWebEngine a WebRTC switch and proxy rules stop those, but
// the rules go when the person has a proxy we can't put in them
// (qt_web_view_proxy.hpp). CEF only has the switch, which stops WebRTC over UDP:
// preconnect and TURN over TCP still get out.
inline constexpr std::string_view kPlayerSitesPolicy =
    "default-src blob: data: 'unsafe-inline' 'unsafe-eval' https://apple.com https://*.apple.com "
    "https://mzstatic.com https://*.mzstatic.com";

// The sign-in window's sites, with every name under them.
inline constexpr std::array<std::string_view, 3> kSignInDomains{"apple.com", "mzstatic.com",
                                                                "cdn-apple.com"};

// The test films' hosts, by their exact names only.
inline constexpr std::array<std::string_view, 3> kFilmHosts{
    "cdn.jsdelivr.net",
    "storage.googleapis.com",
    "proxy.uat.widevine.com",
};

// Whether `host` (a bare host name, no port) is on the list for `sites`.
[[nodiscard]] constexpr bool is_allowed_host(std::string_view host, PageSites sites) noexcept {
    using namespace common;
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
    using namespace common;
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

// Keeps MusicKit from signing the user out at Apple by itself (#767). It does that when Apple
// refuses a song, and a refused developer token gets the same answer as a bad sign-in. So while the
// page has the user's sign-in, that request is refused. Set it before the page hears of the change:
// a Sign out by the user then goes through. If a new sign-in comes before that request is out, it's
// refused too: the user is signed out here, but Apple doesn't hear of it. Safe from any thread.
class SignOutGuard {
  public:
    void set_signed_in(bool signed_in) noexcept { signed_in_.store(signed_in); }
    [[nodiscard]] bool refuses(std::string_view url) const noexcept {
        constexpr std::string_view kSignOut = "/webPlayerLogout";
        url = url.substr(0, url.find_first_of("?#"));
        return signed_in_.load() && url.size() >= kSignOut.size() &&
               common::same_ignoring_case(url.substr(url.size() - kSignOut.size()), kSignOut);
    }

  private:
    std::atomic<bool> signed_in_{false};
};

} // namespace am::daemon
