// Which addresses the hidden browser may load (src/daemon/browser_host/page_policy.hpp).

#include "daemon/browser_host/page_policy.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

using am::daemon::is_allowed_host;
using am::daemon::is_allowed_url;
using am::daemon::kPlayerDomains;
using am::daemon::kPlayerSitesPolicy;
using am::daemon::PageSites;

namespace {

// Either page.
bool allowed_anywhere(std::string_view url) {
    return is_allowed_url(url, PageSites::Player) || is_allowed_url(url, PageSites::Film) ||
           is_allowed_url(url, PageSites::SignIn);
}

} // namespace

// The pages' own addresses, MusicKit and the films, each on its own page.
static_assert(is_allowed_url("https://player.invalid/player.html", PageSites::Player));
static_assert(is_allowed_url("https://player.invalid/test-film.html", PageSites::Film));
static_assert(is_allowed_url("https://js-cdn.music.apple.com/musickit/v3/musickit.js",
                             PageSites::Player));
static_assert(is_allowed_url("https://api.music.apple.com/v1/catalog/us/songs/1440833098",
                             PageSites::Player));
static_assert(is_allowed_url("https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg",
                             PageSites::Player));
static_assert(is_allowed_url("https://storage.googleapis.com/wvmedia/cenc/h264/tears/tears.mpd",
                             PageSites::Film));
static_assert(!is_allowed_url("https://example.com/", PageSites::Player));
// The films' hosts aren't on the player page's list, and Apple isn't on the films'.
static_assert(!is_allowed_url("https://storage.googleapis.com/bucket/x", PageSites::Player));
static_assert(!is_allowed_url("https://api.music.apple.com/v1", PageSites::Film));

TEST_CASE("the player page may load our pages and Apple's sites", "[page]") {
    for (const char* url : {
             "https://player.invalid/player.html",
             "https://apple.com/",
             "https://js-cdn.music.apple.com/musickit/v3/musickit.js",
             "https://api.music.apple.com/v1/me/storefront",
             "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/acquireWebPlaybackLicense",
             "https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg",
             "HTTPS://API.MUSIC.APPLE.COM/v1",
             "https://api.music.apple.com:443/v1",
             "https://apple.com?x=1",
             "https://apple.com#top",
             "https://apple.com",
             "data:image/png;base64,iVBORw0KGgo=",
             "DATA:image/png;base64,iVBORw0KGgo=", // schemes compare without case
             "Blob:https://player.invalid/1f0c",
             "blob:https://player.invalid/1f0c2d3e-0000-4000-8000-000000000000",
             "blob:https://js-cdn.music.apple.com/1f0c",
         }) {
        INFO(url);
        CHECK(is_allowed_url(url, PageSites::Player));
    }
}

TEST_CASE("the player page may not load the films' hosts", "[page]") {
    // Anyone can publish on the first two, so a script on the page holding
    // the developer token could hand it over in an address.
    for (const char* url : {
             "https://storage.googleapis.com/some-bucket/eyJhbGciOi",
             "https://cdn.jsdelivr.net/gh/someone/repo@eyJhbGciOi/x.js",
             "https://proxy.uat.widevine.com/proxy?provider=widevine_test",
             "blob:https://storage.googleapis.com/1f0c",
         }) {
        INFO(url);
        CHECK_FALSE(is_allowed_url(url, PageSites::Player));
        CHECK(is_allowed_url(url, PageSites::Film));
    }
}

TEST_CASE("MusicKit can't sign the user out while the page has the sign-in", "[page]") {
    constexpr const char* kSignOut =
        "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/webPlayerLogout";
    am::daemon::SignOutGuard guard;
    CHECK_FALSE(guard.refuses(kSignOut)); // no sign-in to lose
    guard.set_signed_in(true);
    for (const char* url : {
             kSignOut,
             "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/webPlayerLogout?a=/b",
             "https://play.music.apple.com/webplayerlogout#x",
         }) {
        INFO(url);
        CHECK(guard.refuses(url));
    }
    for (const char* url : {
             "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/webPlayback",
             "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/renewMusicToken",
             "https://api.music.apple.com/v1/me/account?x=/webPlayerLogout",
             "webPlayerLogout",
             "",
         }) {
        INFO(url);
        CHECK_FALSE(guard.refuses(url));
    }
    guard.set_signed_in(false);
    CHECK_FALSE(guard.refuses(kSignOut));
}

TEST_CASE("the test films may load our pages and the films' hosts, not Apple's", "[page]") {
    for (const char* url : {
             "https://player.invalid/test-film.html",
             "https://player.invalid/test-film.html?clear",
             "https://cdn.jsdelivr.net/npm/shaka-player@4.11.2/dist/shaka-player.compiled.js",
             "https://storage.googleapis.com/wvmedia/clear/h264/tears/tears.mpd",
             "https://proxy.uat.widevine.com/proxy?provider=widevine_test",
             "blob:https://player.invalid/1f0c",
             "data:text/plain,hi",
         }) {
        INFO(url);
        CHECK(is_allowed_url(url, PageSites::Film));
    }
    for (const char* url : {
             "https://api.music.apple.com/v1/me/storefront",
             "https://js-cdn.music.apple.com/musickit/v3/musickit.js",
             "https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg",
         }) {
        INFO(url);
        CHECK_FALSE(is_allowed_url(url, PageSites::Film));
    }
}

TEST_CASE("the sign-in window may load Apple's sign-in sites, not the films'", "[page]") {
    for (const char* url : {
             "https://authorize.music.apple.com/woa",
             "https://idmsa.apple.com/appleauth/auth/signin",
             "https://appleid.cdn-apple.com/appleauth/static/jsapi/appleid/1/en_US/appleid.auth.js",
             "https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg",
         }) {
        INFO(url);
        CHECK(is_allowed_url(url, PageSites::SignIn));
    }
    CHECK_FALSE(is_allowed_url("https://storage.googleapis.com/x", PageSites::SignIn));
    CHECK_FALSE(is_allowed_url("https://cdn.jsdelivr.net/x", PageSites::SignIn));
    CHECK_FALSE(is_allowed_url("https://evilcdn-apple.com/", PageSites::SignIn));
    // The sign-in's script host isn't the player page's: it doesn't need it.
    CHECK_FALSE(is_allowed_url("https://appleid.cdn-apple.com/x", PageSites::Player));
}

TEST_CASE("no page may load anything else", "[page]") {
    for (const char* url : {
             "",
             "https://example.com/",
             "https://evilapple.com/",               // not under apple.com
             "https://apple.com.evil.example/",      // apple.com is only the start
             "https://apple.com@evil.example/",      // goes to evil.example
             "https://user:pw@api.music.apple.com/", // no credentials in addresses
             "https://api.music.apple.com:8443/",    // only the usual port
             "https://api.music.apple.com:/",
             "http://api.music.apple.com/", // only https
             "file:///etc/passwd",
             "javascript:alert(1)",
             "chrome://settings",
             "wss://api.music.apple.com/",
             "https:///",
             "https://.apple.com/",
             "https://apple.com./",
             "https://api..apple.com/",      // an empty name between the dots
             "https://api_music.apple.com/", // _ isn't in a host name
             "https://apple.com_/",
             "https://storage.googleapis.com.evil.example/",
             "https://x.storage.googleapis.com/", // exact hosts only, not names under them
             "blob:https://example.com/1f0c",
             "blob:blob:https://player.invalid/1f0c",
             "blob:BLOB:https://player.invalid/1f0c",
             "blob:data:text/html,hi",
         }) {
        INFO(url);
        CHECK_FALSE(allowed_anywhere(url));
    }
}

TEST_CASE("host names are matched whole and without case", "[page]") {
    CHECK(is_allowed_host("music.apple.com", PageSites::Player));
    CHECK(is_allowed_host("Music.Apple.Com", PageSites::Player));
    CHECK(is_allowed_host("mzstatic.com", PageSites::Player));
    CHECK(is_allowed_host("Player.Invalid", PageSites::Film));
    CHECK(is_allowed_host("Storage.GoogleAPIs.com", PageSites::Film));
    CHECK_FALSE(is_allowed_host("pple.com", PageSites::Player));
    CHECK_FALSE(is_allowed_host("apple.co", PageSites::Player));
    CHECK_FALSE(is_allowed_host("api..apple.com", PageSites::Player));
    CHECK_FALSE(is_allowed_host("music..mzstatic.com", PageSites::Player));
    CHECK_FALSE(is_allowed_host(std::string_view("apple.com\0.evil", 15), PageSites::Player));
    CHECK_FALSE(is_allowed_host("xn--pple-43d.com", PageSites::Player));
}

TEST_CASE("the player page's own policy names the same sites") {
    std::string policy = "default-src blob: data: 'unsafe-inline' 'unsafe-eval'";
    for (const std::string_view domain : kPlayerDomains) {
        policy += " https://" + std::string(domain) + " https://*." + std::string(domain);
    }
    CHECK(kPlayerSitesPolicy == policy);
}
