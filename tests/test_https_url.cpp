#include "common/https_url.hpp"

#include <catch2/catch_test_macros.hpp>

using am::common::https_host;
using am::common::is_cover_art_url;
using am::common::is_under;
using am::common::same_ignoring_case;
using am::common::starts_with_ignoring_case;

static_assert(is_cover_art_url("https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg"));
static_assert(!is_cover_art_url("https://music.apple.com/x.jpg"));
static_assert(https_host("https://api.music.apple.com:443/v1?x") == "api.music.apple.com");
static_assert(!https_host("https://apple.com@evil.example/").has_value());

TEST_CASE("URL host and prefix helpers check exact boundaries", "[url]") {
    CHECK(same_ignoring_case("MzStatic.com", "mzstatic.com"));
    CHECK_FALSE(same_ignoring_case("xzstatic.com", "mzstatic.com"));
    CHECK_FALSE(same_ignoring_case("mzstatic.co", "mzstatic.com"));

    CHECK(starts_with_ignoring_case("https://", "https://"));
    CHECK(starts_with_ignoring_case("HTTPS://a", "https://"));
    CHECK_FALSE(starts_with_ignoring_case("https:/", "https://"));
    CHECK_FALSE(starts_with_ignoring_case("", "https://"));

    CHECK(is_under("mzstatic.com", "mzstatic.com"));
    CHECK(is_under("a.mzstatic.com", "mzstatic.com"));
    CHECK_FALSE(is_under(".mzstatic.com", "mzstatic.com"));
    CHECK_FALSE(is_under("amzstatic.com", "mzstatic.com"));
    CHECK_FALSE(is_under("xzstatic.com", "mzstatic.com"));

    CHECK(https_host("https://is9-ssl.mzstatic.com/x.jpg") == "is9-ssl.mzstatic.com");
    CHECK(https_host("https://a.mzstatic.com#top") == "a.mzstatic.com");
    for (const char* bad : {
             "https://",
             "https:///x",
             "https://?x",
             "https://#x",
             "https://a.mzstatic.com./x.jpg",
             "https://.mzstatic.com/x.jpg",
             "https://a..mzstatic.com/x.jpg",
             "https://bad_host.mzstatic.com/x.jpg",
         }) {
        INFO(bad);
        CHECK_FALSE(https_host(bad).has_value());
    }
}

TEST_CASE("cover art links go only to Apple's covers", "[url]") {
    CHECK(is_cover_art_url("https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg"));
    CHECK(is_cover_art_url("https://is9-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg"));
    CHECK(is_cover_art_url("https://mzstatic.com/x.jpg"));
    CHECK(is_cover_art_url("HTTPS://A.MZSTATIC.COM:443/x.jpg"));
    for (const char* url : {
             "",
             "https://",
             "https://xzstatic.com/x.jpg",
             "https://apple.com/x.jpg",
             "https://storage.googleapis.com/bucket/x.jpg",
             "https://player.invalid/x.jpg",
             "http://a.mzstatic.com/x.jpg",
             "https://a.mzstatic.com.evil.example/x.jpg",
             "https://is1-ssl.mzstatic.com@evil.example/x.jpg",
             "https://a.mzstatic.com:8443/x.jpg",
             "https://a.mzstatic.com./x.jpg",
             "https://a.mzstatic.com%2eevil.example/x.jpg",
             "https://a.mzstatic.com/x y.jpg",
             "https://a.mzstatic.com/x\ty.jpg",
             "https://a.mzstatic.com/x\x7fy.jpg",
             "https://a.mzstatic.com/\xC3\xA9.jpg",
             "data:image/png;base64,iVBORw0KGgo=",
             "blob:https://a.mzstatic.com/1f0c",
         }) {
        INFO(url);
        CHECK_FALSE(is_cover_art_url(url));
    }
}
