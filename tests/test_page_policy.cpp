// Which addresses the hidden browser may load (src/daemon/cef_host/page_policy.hpp).

#include "daemon/cef_host/page_policy.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string_view>

using am::daemon::is_allowed_host;
using am::daemon::is_allowed_url;

// The pages' own addresses, MusicKit and the films.
static_assert(is_allowed_url("https://player.invalid/player.html"));
static_assert(is_allowed_url("https://js-cdn.music.apple.com/musickit/v3/musickit.js"));
static_assert(is_allowed_url("https://api.music.apple.com/v1/catalog/us/songs/1440833098"));
static_assert(is_allowed_url("https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg"));
static_assert(is_allowed_url("https://storage.googleapis.com/wvmedia/cenc/h264/tears/tears.mpd"));
static_assert(!is_allowed_url("https://example.com/"));

TEST_CASE("the browser may load Apple's sites and the films' hosts", "[page]") {
    for (const char* url : {
             "https://player.invalid/player.html",
             "https://player.invalid/test-film.html?clear",
             "https://apple.com/",
             "https://js-cdn.music.apple.com/musickit/v3/musickit.js",
             "https://api.music.apple.com/v1/me/storefront",
             "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/acquireWebPlaybackLicense",
             "https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg",
             "https://cdn.jsdelivr.net/npm/shaka-player@4.11.2/dist/shaka-player.compiled.js",
             "https://storage.googleapis.com/wvmedia/clear/h264/tears/tears.mpd",
             "https://proxy.uat.widevine.com/proxy?provider=widevine_test",
             "HTTPS://API.MUSIC.APPLE.COM/v1",
             "https://api.music.apple.com:443/v1",
             "https://apple.com?x=1",
             "https://apple.com#top",
             "https://apple.com",
             "data:image/png;base64,iVBORw0KGgo=",
             "DATA:image/png;base64,iVBORw0KGgo=", // schemes compare without case
             "Blob:https://player.invalid/1f0c",
             "blob:https://player.invalid/1f0c2d3e-0000-4000-8000-000000000000",
         }) {
        INFO(url);
        CHECK(is_allowed_url(url));
    }
}

TEST_CASE("the browser may load nothing else", "[page]") {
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
        CHECK_FALSE(is_allowed_url(url));
    }
}

TEST_CASE("host names are matched whole and without case", "[page]") {
    CHECK(is_allowed_host("music.apple.com"));
    CHECK(is_allowed_host("Music.Apple.Com"));
    CHECK(is_allowed_host("mzstatic.com"));
    CHECK_FALSE(is_allowed_host("pple.com"));
    CHECK_FALSE(is_allowed_host("apple.co"));
    CHECK_FALSE(is_allowed_host("api..apple.com"));
    CHECK_FALSE(is_allowed_host("music..mzstatic.com"));
    CHECK_FALSE(is_allowed_host(std::string_view("apple.com\0.evil", 15))); // a NUL inside
    CHECK_FALSE(is_allowed_host("xn--pple-43d.com"));
}
