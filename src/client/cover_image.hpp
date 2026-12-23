#pragma once

// The checks a cover picture passes before am-ui decodes it (#320), and the
// address it's fetched from. Nothing here touches SDL, so the tests and the
// fuzzer (tests/fuzz_cover_image.cpp) run it alone, and it's constexpr, so
// the tests check it at compile time too.
//
// A cover comes from the network, so it's read as hostile: at most
// kMaxCoverBytes, a JPEG or PNG by its first bytes, and no more than
// kMaxCoverSide pixels a side, read from the file's own header before the
// decoder allocates anything for it.

#include "common/https_url.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace am::client {

// Apple's 600 x 600 covers are 50 to 150 KB, but the picture someone gave their
// own playlist comes as they uploaded it (#460): 1904 x 3374 and 3.9 MB, for
// one.
inline constexpr std::size_t kMaxCoverBytes = std::size_t{10} * 1024 * 1024;
// A side of a cover, as fetched. One this big each way takes about
// 130 MB for the moment it's decoded and shrunk; the texture kept is much smaller (kMaxTextureSide,
// cover_art.hpp).
inline constexpr std::uint32_t kMaxCoverSide = 4096;
// A progressive JPEG draws the whole picture again for each scan, so a small
// file with thousands of them keeps the decoder, and the window, busy for
// minutes. Ordinary ones have about ten.
inline constexpr std::size_t kMaxJpegScans = 100;

enum class ImageFormat : std::uint8_t { Jpeg, Png };

struct ImageInfo {
    ImageFormat format = ImageFormat::Jpeg;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// Why a cover isn't shown; am-ui draws the stand-in instead.
enum class CoverRefusal : std::uint8_t {
    NoAnswer,     // no answer, or "later" (408, 429, 5xx): worth another try
    NotFetched,   // any other answer that wasn't 200 OK, such as a 404
    TooManyBytes, // over kMaxCoverBytes
    NotAnImage,   // not a JPEG or PNG we can read the size of
    BadSize,      // a side of 0 or over kMaxCoverSide
    TooManyScans, // a JPEG with more than kMaxJpegScans, slow to decode
    Undecodable,  // the header was fine, the decoder still said no
};

namespace cover_detail {

[[nodiscard]] constexpr std::uint32_t byte_at(std::span<const std::byte> bytes,
                                              std::size_t at) noexcept {
    return std::to_integer<std::uint32_t>(bytes[at]);
}

[[nodiscard]] constexpr std::uint32_t big_endian_16(std::span<const std::byte> bytes,
                                                    std::size_t at) noexcept {
    return (byte_at(bytes, at) << 8U) | byte_at(bytes, at + 1);
}

[[nodiscard]] constexpr std::uint32_t big_endian_32(std::span<const std::byte> bytes,
                                                    std::size_t at) noexcept {
    return (big_endian_16(bytes, at) << 16U) | big_endian_16(bytes, at + 2);
}

// A PNG starts with its signature, then the IHDR chunk: its length (13), its
// name, the width and the height, both 4 bytes big-endian.
[[nodiscard]] constexpr std::optional<ImageInfo>
read_png_info(std::span<const std::byte> bytes) noexcept {
    constexpr std::array<std::uint32_t, 16> kStart{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
                                                   0,    0,   0,   13,  'I',  'H',  'D',  'R'};
    if (bytes.size() < kStart.size() + 8) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < kStart.size(); ++i) {
        if (byte_at(bytes, i) != kStart[i]) {
            return std::nullopt;
        }
    }
    return ImageInfo{ImageFormat::Png, big_endian_32(bytes, 16), big_endian_32(bytes, 20)};
}

// A JPEG is FF D8, then segments, each a marker (FF and a code, maybe after
// more FF fill bytes) and, for most, a 2-byte length that counts itself. The
// size is in the first start-of-frame segment (C0 to CF, apart from C4, C8
// and CC, which are other things): precision, height, width. Scan data (DA)
// or the end (D9) before one means there's no size to read.
[[nodiscard]] constexpr std::optional<ImageInfo>
read_jpeg_info(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() < 4 || byte_at(bytes, 0) != 0xFF || byte_at(bytes, 1) != 0xD8) {
        return std::nullopt;
    }
    std::size_t at = 2;
    while (at < bytes.size()) {
        if (byte_at(bytes, at) != 0xFF) {
            return std::nullopt;
        }
        while (at < bytes.size() && byte_at(bytes, at) == 0xFF) {
            ++at;
        }
        if (at >= bytes.size()) {
            return std::nullopt;
        }
        const std::uint32_t marker = byte_at(bytes, at);
        ++at;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            continue; // stand alone, no length
        }
        if (marker == 0x00 || marker == 0xD8 || marker == 0xD9 || marker == 0xDA) {
            return std::nullopt;
        }
        if (bytes.size() - at < 2) {
            return std::nullopt;
        }
        const std::size_t length = big_endian_16(bytes, at);
        if (length < 2 || length > bytes.size() - at) {
            return std::nullopt;
        }
        const bool frame =
            marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (frame) {
            if (length < 8) { // length, precision, height, width, components
                return std::nullopt;
            }
            return ImageInfo{ImageFormat::Jpeg, big_endian_16(bytes, at + 5),
                             big_endian_16(bytes, at + 3)};
        }
        at += length;
    }
    return std::nullopt;
}

} // namespace cover_detail

// The format and size a JPEG or PNG says it has, or nullopt for anything
// else, a header cut short included. Reads only the header.
[[nodiscard]] constexpr std::optional<ImageInfo>
read_image_info(std::span<const std::byte> bytes) noexcept {
    if (auto png = cover_detail::read_png_info(bytes)) {
        return png;
    }
    return cover_detail::read_jpeg_info(bytes);
}

// How often a JPEG says a scan starts (the SOS marker, FF DA). The picture's own
// data can't hold that pair; a thumbnail or other extra in the file can, so this
// may count a few too many, never too few.
[[nodiscard]] constexpr std::size_t count_jpeg_scans(std::span<const std::byte> bytes) noexcept {
    std::size_t scans = 0;
    for (std::size_t i = 1; i < bytes.size(); ++i) {
        if (bytes[i] == std::byte{0xDA} && bytes[i - 1] == std::byte{0xFF}) {
            ++scans;
        }
    }
    return scans;
}

// Whether a fetched body may go to the decoder, and what it says it is.
[[nodiscard]] constexpr std::expected<ImageInfo, CoverRefusal>
check_cover_bytes(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() > kMaxCoverBytes) {
        return std::unexpected(CoverRefusal::TooManyBytes);
    }
    const std::optional<ImageInfo> info = read_image_info(bytes);
    if (!info) {
        return std::unexpected(CoverRefusal::NotAnImage);
    }
    if (info->width == 0 || info->height == 0 || info->width > kMaxCoverSide ||
        info->height > kMaxCoverSide) {
        return std::unexpected(CoverRefusal::BadSize);
    }
    if (info->format == ImageFormat::Jpeg && count_jpeg_scans(bytes) > kMaxJpegScans) {
        return std::unexpected(CoverRefusal::TooManyScans);
    }
    return *info;
}

// Whether the window may fetch a cover from `url`: Apple's covers
// (common::is_cover_art_url), and the pictures people gave their own playlists,
// which Apple keeps on numbered servers under blobstore.apple.com (#460).
//
// Only the window: such a link works for anyone who has it, so it isn't in the
// common list, which decides what the daemon hands to the desktop's media
// widget and so to other programs.
[[nodiscard]] constexpr bool may_fetch_cover(std::string_view url) noexcept {
    if (common::is_cover_art_url(url)) {
        return true;
    }
    for (const char c : url) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte >= 0x7F) {
            return false;
        }
    }
    const std::optional<std::string_view> host = common::https_host(url);
    return host.has_value() && common::is_under(*host, "blobstore.apple.com");
}

// The sizes covers are fetched at, so a window being resized asks for a few
// pictures, not one per pixel of width. Rows are about 35 px, 70 on a 2x
// screen; the playlist header is 80 to 150, twice that on a 2x screen.
inline constexpr std::array<std::uint32_t, 4> kCoverSizes{96, 192, 320, 640};

// The smallest of kCoverSizes at least `pixels` wide, or the biggest.
[[nodiscard]] constexpr std::uint32_t cover_pixels(float pixels) noexcept {
    for (const std::uint32_t size : kCoverSizes) {
        if (pixels <= static_cast<float>(size)) {
            return size;
        }
    }
    return kCoverSizes.back();
}

// Apple's artwork address with the size filled in: {w} and {h} become
// `pixels`, and {c} and {f}, which some templates have, become "bb" (the
// plain square crop) and "jpg". `pixels` is cut down to the original's size
// when that's known (`width`, 0 if not), as Apple asks. nullopt when the
// result isn't an address may_fetch_cover() allows or still has a brace in it.
[[nodiscard]] constexpr std::optional<std::string>
artwork_url(std::string_view url_template, std::uint32_t pixels, std::uint32_t width = 0) {
    if (width != 0 && width < pixels) {
        pixels = width;
    }
    if (pixels == 0 || pixels > kMaxCoverSide) {
        return std::nullopt;
    }
    std::string size;
    for (std::uint32_t left = pixels; left != 0; left /= 10) {
        size.insert(size.begin(), static_cast<char>('0' + left % 10));
    }
    std::string url;
    url.reserve(url_template.size() + 8);
    for (std::size_t at = 0; at < url_template.size(); ++at) {
        const std::string_view rest = url_template.substr(at);
        if (rest.starts_with("{w}") || rest.starts_with("{h}")) {
            url += size;
            at += 2;
        } else if (rest.starts_with("{c}")) {
            url += "bb";
            at += 2;
        } else if (rest.starts_with("{f}")) {
            url += "jpg";
            at += 2;
        } else {
            url += url_template[at];
        }
    }
    if (url.find_first_of("{}") != std::string::npos || !may_fetch_cover(url)) {
        return std::nullopt;
    }
    return url;
}

} // namespace am::client
