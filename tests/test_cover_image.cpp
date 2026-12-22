// The checks a cover passes before am-ui decodes it, and its address
// (src/client/cover_image.hpp, #320). The pictures in tests/data/covers/ are
// real files from ImageMagick; the broken ones are made here, byte by byte.

#include "client/cover_image.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using am::client::artwork_url;
using am::client::check_cover_bytes;
using am::client::count_jpeg_scans;
using am::client::cover_pixels;
using am::client::CoverRefusal;
using am::client::ImageFormat;
using am::client::kMaxCoverBytes;
using am::client::kMaxJpegScans;
using am::client::may_fetch_cover;
using am::client::read_image_info;

std::vector<std::byte> bytes_of(std::initializer_list<int> values) {
    std::vector<std::byte> bytes;
    for (const int v : values) {
        bytes.push_back(static_cast<std::byte>(v));
    }
    return bytes;
}

// tests/data/covers/<name>; AM_COVER_SAMPLES is set by tests/CMakeLists.txt.
std::vector<std::byte> read_cover(std::string_view name) {
    const std::string path = std::string(AM_COVER_SAMPLES) + "/" + std::string(name);
    std::ifstream file(path, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const auto bytes = std::as_bytes(std::span(text));
    return {bytes.begin(), bytes.end()};
}

// A PNG's signature and IHDR chunk saying `width` x `height`.
std::vector<std::byte> png_header(std::uint32_t width, std::uint32_t height) {
    std::vector<std::byte> bytes =
        bytes_of({0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R'});
    for (const std::uint32_t v : {width, height}) {
        for (const unsigned shift : {24U, 16U, 8U, 0U}) {
            bytes.push_back(static_cast<std::byte>((v >> shift) & 0xFFU));
        }
    }
    return bytes;
}

// The smallest JPEG start with a size: SOI, then a baseline frame header.
constexpr std::array kTinyJpeg{std::byte{0xFF}, std::byte{0xD8}, std::byte{0xFF}, std::byte{0xC0},
                               std::byte{0x00}, std::byte{0x08}, std::byte{0x08}, std::byte{0x00},
                               std::byte{0x02}, std::byte{0x00}, std::byte{0x03}, std::byte{0x01}};
static_assert(read_image_info(kTinyJpeg)->width == 3);
static_assert(read_image_info(kTinyJpeg)->height == 2);
static_assert(check_cover_bytes(kTinyJpeg).has_value());
static_assert(!read_image_info(std::span(kTinyJpeg).first(11)).has_value());

static_assert(cover_pixels(35.0f) == 96);
static_assert(cover_pixels(96.0f) == 96);
static_assert(cover_pixels(97.0f) == 192);
static_assert(cover_pixels(300.0f) == 320);
static_assert(cover_pixels(5000.0f) == 640);
static_assert(artwork_url("https://is1-ssl.mzstatic.com/a/{w}x{h}bb.jpg", 96) ==
              "https://is1-ssl.mzstatic.com/a/96x96bb.jpg");

} // namespace

TEST_CASE("the real pictures' sizes come from their headers", "[cover]") {
    const auto baseline = read_image_info(read_cover("baseline_4x3.jpg"));
    REQUIRE(baseline);
    CHECK(baseline->format == ImageFormat::Jpeg);
    CHECK(baseline->width == 4);
    CHECK(baseline->height == 3);

    const auto progressive = read_image_info(read_cover("progressive_5x2.jpg"));
    REQUIRE(progressive);
    CHECK(progressive->format == ImageFormat::Jpeg);
    CHECK(progressive->width == 5);
    CHECK(progressive->height == 2);

    const auto png = read_image_info(read_cover("rgb_3x4.png"));
    REQUIRE(png);
    CHECK(png->format == ImageFormat::Png);
    CHECK(png->width == 3);
    CHECK(png->height == 4);

    for (const char* name : {"baseline_4x3.jpg", "progressive_5x2.jpg", "rgb_3x4.png"}) {
        INFO(name);
        CHECK(check_cover_bytes(read_cover(name)).has_value());
    }
    CHECK(check_cover_bytes(read_cover("too_wide_4097x2.png")).error() == CoverRefusal::BadSize);
}

TEST_CASE("every JPEG header cut short is refused, not read past its end", "[cover]") {
    // Cut anywhere before the frame header's width ends, there's no size.
    const std::vector<std::byte> jpeg = read_cover("baseline_4x3.jpg");
    REQUIRE(jpeg.size() > 32);
    std::size_t first_readable = 0;
    for (std::size_t length = 0; length <= jpeg.size(); ++length) {
        if (read_image_info(std::span(jpeg).first(length))) {
            first_readable = length;
            break;
        }
    }
    REQUIRE(first_readable > 0);
    for (std::size_t length = first_readable; length <= jpeg.size(); ++length) {
        CHECK(read_image_info(std::span(jpeg).first(length)).has_value());
    }
    const std::vector<std::byte> png = read_cover("rgb_3x4.png");
    for (std::size_t length = 0; length < 24; ++length) {
        CHECK_FALSE(read_image_info(std::span(png).first(length)).has_value());
    }
}

TEST_CASE("JPEG segments are walked by their lengths", "[cover]") {
    // An APP0 segment first, then fill bytes and a restart marker, then the frame.
    const auto walked = bytes_of({0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0xAA, 0xBB, 0xFF, 0xFF, 0xD0,
                                  0xFF, 0xC2, 0x00, 0x08, 0x08, 0x01, 0x2C, 0x00, 0xC8, 0x03});
    const auto info = read_image_info(walked);
    REQUIRE(info);
    CHECK(info->width == 200);
    CHECK(info->height == 300);

    // A size inside a segment that isn't a frame header isn't taken for one.
    const auto hidden = bytes_of(
        {0xFF, 0xD8, 0xFF, 0xE1, 0x00, 0x0A, 0xFF, 0xC0, 0x00, 0x08, 0x08, 0x00, 0x02, 0x00});
    CHECK_FALSE(read_image_info(hidden).has_value());

    // DHT (C4) sits among the frame codes and isn't one.
    const auto dht = bytes_of({0xFF, 0xD8, 0xFF, 0xC4, 0x00, 0x08, 0x08, 0x00, 0x02, 0x00, 0x03});
    CHECK_FALSE(read_image_info(dht).has_value());

    for (const auto& broken : {
             bytes_of({0xFF, 0xD8, 0xFF, 0xDA, 0x00, 0x08}),             // scan data first
             bytes_of({0xFF, 0xD8, 0xFF, 0xD9}),                         // the end first
             bytes_of({0xFF, 0xD8, 0x00, 0xC0}),                         // no FF before a marker
             bytes_of({0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x01, 0x08, 0x00}), // length under 2
             bytes_of({0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x07, 0x08, 0x00, 0x02, 0x00, 0x03}),
             bytes_of({0xFF, 0xD8, 0xFF, 0xE0, 0xFF, 0xFF}), // a length past the end
             bytes_of({0xFF, 0xD8, 0xFF, 0xFF, 0xFF}),       // fill to the end
         }) {
        CHECK_FALSE(read_image_info(broken).has_value());
    }
}

TEST_CASE("covers too big, too wide or not pictures are refused", "[cover]") {
    CHECK(check_cover_bytes({}).error() == CoverRefusal::NotAnImage);
    CHECK(check_cover_bytes(bytes_of({'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0})).error() ==
          CoverRefusal::NotAnImage);
    CHECK(check_cover_bytes(png_header(4096, 4096)).has_value());
    CHECK(check_cover_bytes(png_header(4097, 10)).error() == CoverRefusal::BadSize);
    CHECK(check_cover_bytes(png_header(10, 4097)).error() == CoverRefusal::BadSize);
    CHECK(check_cover_bytes(png_header(0, 10)).error() == CoverRefusal::BadSize);
    CHECK(check_cover_bytes(png_header(0xFFFFFFFF, 0xFFFFFFFF)).error() == CoverRefusal::BadSize);

    std::vector<std::byte> huge = png_header(600, 600);
    huge.resize(kMaxCoverBytes);
    CHECK(check_cover_bytes(huge).has_value());
    huge.push_back(std::byte{0});
    CHECK(check_cover_bytes(huge).error() == CoverRefusal::TooManyBytes);
}

TEST_CASE("a JPEG with too many scans is refused before it's decoded", "[cover]") {
    CHECK(count_jpeg_scans({}) == 0);
    CHECK(count_jpeg_scans(read_cover("baseline_4x3.jpg")) == 1);
    std::vector<std::byte> jpeg = read_cover("progressive_5x2.jpg");
    const std::size_t scans = count_jpeg_scans(jpeg);
    CHECK(scans > 1);
    REQUIRE(scans < kMaxJpegScans);
    const auto add_scan = [&jpeg] {
        jpeg.push_back(std::byte{0xFF});
        jpeg.push_back(std::byte{0xDA});
    };
    for (std::size_t i = scans; i < kMaxJpegScans; ++i) {
        add_scan();
    }
    CHECK(check_cover_bytes(jpeg).has_value());
    add_scan();
    CHECK(check_cover_bytes(jpeg).error() == CoverRefusal::TooManyScans);

    // Only a JPEG has scans: the same bytes in a PNG are just its data.
    std::vector<std::byte> png = read_cover("rgb_3x4.png");
    png.insert(png.end(), jpeg.begin(), jpeg.end());
    CHECK(check_cover_bytes(png).has_value());
}

TEST_CASE("a playlist's own picture may be fetched from Apple's store of them", "[cover]") {
    // As Apple sends it (#460): signed, and one size only.
    constexpr std::string_view kOwn =
        "https://store-037.blobstore.apple.com/a/b/image?x-sig=AbC%2F1%3D&e=1766400000";
    CHECK(may_fetch_cover(kOwn));
    CHECK(artwork_url(kOwn, 96, 1200) == kOwn);
    CHECK(may_fetch_cover("https://is1-ssl.mzstatic.com/x.jpg"));
    // The window only: the daemon doesn't hand it to other programs.
    CHECK_FALSE(am::common::is_cover_art_url(kOwn));
    for (const char* refused : {
             "",
             "http://store-037.blobstore.apple.com/x",
             "https://store-037.blobstore.apple.com.evil.example/x",
             "https://evilblobstore.apple.com/x",
             "https://blobstore.apple.com@evil.example/x",
             "https://store-037.blobstore.apple.com:8443/x",
             "https://store-037.blobstore.apple.com/x y",
             "https://store-037.blobstore.apple.com/\xC3\xA9",
             "https://api.music.apple.com/x.jpg",
         }) {
        INFO(refused);
        CHECK_FALSE(may_fetch_cover(refused));
    }
}

TEST_CASE("artwork addresses get their size filled in, and only Apple's are kept", "[cover]") {
    CHECK(artwork_url("https://is1-ssl.mzstatic.com/image/thumb/x/{w}x{h}bb.jpg", 192) ==
          "https://is1-ssl.mzstatic.com/image/thumb/x/192x192bb.jpg");
    CHECK(artwork_url("https://is1-ssl.mzstatic.com/image/thumb/x/{w}x{h}{c}.{f}", 320) ==
          "https://is1-ssl.mzstatic.com/image/thumb/x/320x320bb.jpg");
    // No bigger than the original.
    CHECK(artwork_url("https://a.mzstatic.com/{w}x{h}bb.jpg", 640, 300) ==
          "https://a.mzstatic.com/300x300bb.jpg");
    // Already filled in, as the daemon sends the playing track's.
    CHECK(artwork_url("https://a.mzstatic.com/600x600bb.jpg", 96) ==
          "https://a.mzstatic.com/600x600bb.jpg");

    for (const char* refused : {
             "",
             "https://example.invalid/pl/{w}x{h}cc.jpg",
             "https://a.mzstatic.com.evil.example/{w}x{h}bb.jpg",
             "http://a.mzstatic.com/{w}x{h}bb.jpg",
             "https://a.mzstatic.com/{w}x{h}{x}.jpg",
             "https://a.mzstatic.com/{w}x{h}bb.jpg}",
             "https://a.mzstatic.com/{w x}.jpg",
         }) {
        INFO(refused);
        CHECK_FALSE(artwork_url(refused, 96).has_value());
    }
    CHECK_FALSE(artwork_url("https://a.mzstatic.com/{w}.jpg", 0).has_value());
    CHECK_FALSE(artwork_url("https://a.mzstatic.com/{w}.jpg", 4097).has_value());
}
