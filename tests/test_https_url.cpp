// Hosts of https:// addresses and Apple's cover links (src/common/https_url.hpp).
// The host rules are also tested through the browser's lists, in
// test_page_policy.cpp.

#include "common/https_url.hpp"

#include <catch2/catch_test_macros.hpp>

using am::common::https_host;
using am::common::is_cover_art_url;

static_assert(is_cover_art_url("https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg"));
static_assert(!is_cover_art_url("https://music.apple.com/x.jpg"));
static_assert(https_host("https://api.music.apple.com:443/v1?x") == "api.music.apple.com");
static_assert(!https_host("https://apple.com@evil.example/").has_value());

TEST_CASE("cover art links go only to Apple's covers", "[url]") {
    CHECK(is_cover_art_url("https://is1-ssl.mzstatic.com/image/thumb/x/600x600bb.jpg"));
    CHECK(is_cover_art_url("https://mzstatic.com/x.jpg"));
    CHECK(is_cover_art_url("HTTPS://A.MZSTATIC.COM:443/x.jpg"));
    for (const char* url : {
             "",
             "https://",
             "https://apple.com/x.jpg", // the browser may load it, but it isn't a cover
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
