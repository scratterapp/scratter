#pragma once

// The cover art of what plays, kept in a folder of the daemon's, so the
// window and the desktop's media widget can show it without each fetching it
// from Apple, and so it's there again after a restart with no network.
//
// The daemon fetches a cover once per link and hands the bytes to store():
//
//   CoverCache covers(folder);              // a folder only its owner can open
//   if (auto file = covers.find(url)) { ... }           // fetched before
//   auto file = covers.store(url, response.body);       // just fetched
//
// What store() keeps, and why it checks it: the link comes from the player
// page, which runs Apple's code we can't read, so the bytes are taken as
// untrusted. Only a link is_cover_art_url() accepts (https:// to mzstatic.com),
// no more than kMaxCoverBytes, and only a JPEG or PNG by its first bytes.
// Nothing here decodes an image: whoever shows it does, in its own process.
//
// Files are named after the link (16 hex digits of its 64-bit FNV-1a hash,
// then .jpg or .png), written to a .part file first and renamed into place,
// so a reader never sees half a cover. Once there are more than `keep`
// covers, the ones used longest ago go: find() and store() both count as a
// use (they set the file's modification time).
//
// No platform calls: std::filesystem and std::ofstream only. The folder
// itself, and who may open it, is the caller's (the PAL's) to decide.

#include "daemon/cef_host/page_policy.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace am::daemon {

// A 600×600 cover (the size the player page asks for) is 50 to 200 KB.
inline constexpr std::size_t kMaxCoverBytes = std::size_t{2} * 1024 * 1024;
// About a long album's worth of songs, a few MB on disk at most.
inline constexpr std::size_t kCoversKept = 64;

enum class CoverFormat : std::uint8_t { Jpeg, Png };

// The format `bytes` start like, or nothing for anything else. Only the
// signature is checked, not that the rest decodes.
[[nodiscard]] constexpr std::optional<CoverFormat>
cover_format(std::span<const std::byte> bytes) noexcept {
    constexpr std::array<std::uint8_t, 3> kJpeg = {0xFF, 0xD8, 0xFF};
    constexpr std::array<std::uint8_t, 8> kPng = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    const auto starts_with = [&](std::span<const std::uint8_t> signature) {
        return bytes.size() >= signature.size() &&
               std::ranges::equal(bytes.first(signature.size()), signature,
                                  [](std::byte b, std::uint8_t s) {
                                      return std::to_integer<std::uint8_t>(b) == s;
                                  });
    };
    if (starts_with(kJpeg)) {
        return CoverFormat::Jpeg;
    }
    if (starts_with(kPng)) {
        return CoverFormat::Png;
    }
    return std::nullopt;
}

[[nodiscard]] constexpr std::string_view extension(CoverFormat format) noexcept {
    return format == CoverFormat::Png ? ".png" : ".jpg";
}

// The 64-bit FNV-1a hash of `text`.
[[nodiscard]] constexpr std::uint64_t fnv1a_64(std::string_view text) noexcept {
    std::uint64_t hash = 0xCBF29CE484222325ULL;
    for (const char c : text) {
        hash ^= static_cast<std::uint8_t>(c);
        hash *= 0x100000001B3ULL;
    }
    return hash;
}

// A cover's file name without its extension: 16 lower-case hex digits.
[[nodiscard]] constexpr std::string cover_stem(std::string_view url) {
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::uint64_t hash = fnv1a_64(url);
    std::string stem(16, '0');
    for (auto it = stem.rbegin(); it != stem.rend(); ++it) {
        *it = kDigits[hash & 0xFU];
        hash >>= 4U;
    }
    return stem;
}

enum class CoverError : std::uint8_t {
    NotCoverUrl, // not a link is_cover_art_url() accepts
    TooLarge,    // more than kMaxCoverBytes
    NotAnImage,  // neither a JPEG nor a PNG
    WriteFailed, // the file couldn't be written or renamed into place
};

[[nodiscard]] constexpr std::string_view to_string(CoverError error) noexcept {
    switch (error) {
    case CoverError::NotCoverUrl:
        return "not a cover art link";
    case CoverError::TooLarge:
        return "cover is too large";
    case CoverError::NotAnImage:
        return "cover is neither a JPEG nor a PNG";
    case CoverError::WriteFailed:
        return "couldn't write the cover";
    }
    return "unknown cover error";
}

class CoverCache {
  public:
    explicit CoverCache(std::filesystem::path folder, std::size_t keep = kCoversKept)
        : folder_(std::move(folder)), keep_(std::max<std::size_t>(keep, 1)) {}

    [[nodiscard]] const std::filesystem::path& folder() const noexcept { return folder_; }

    // The file `url`'s cover was stored in, or nothing if it isn't there
    // (never stored, or since evicted). A cover found counts as used.
    [[nodiscard]] std::optional<std::filesystem::path> find(std::string_view url) const {
        if (!is_cover_art_url(url)) {
            return std::nullopt;
        }
        const std::string stem = cover_stem(url);
        for (const CoverFormat format : {CoverFormat::Jpeg, CoverFormat::Png}) {
            std::filesystem::path file = folder_ / (stem + std::string(extension(format)));
            std::error_code error;
            if (std::filesystem::is_regular_file(file, error)) {
                touch(file);
                return file;
            }
        }
        return std::nullopt;
    }

    // Keeps `bytes` as `url`'s cover and returns its file, after the checks
    // at the top. Then drops the covers used longest ago past `keep`.
    [[nodiscard]] std::expected<std::filesystem::path, CoverError>
    store(std::string_view url, std::span<const std::byte> bytes) const {
        if (!is_cover_art_url(url)) {
            return std::unexpected(CoverError::NotCoverUrl);
        }
        if (bytes.size() > kMaxCoverBytes) {
            return std::unexpected(CoverError::TooLarge);
        }
        const std::optional<CoverFormat> format = cover_format(bytes);
        if (!format) {
            return std::unexpected(CoverError::NotAnImage);
        }
        const std::string stem = cover_stem(url);
        std::filesystem::path file = folder_ / (stem + std::string(extension(*format)));
        const std::filesystem::path part = folder_ / (stem + ".part");
        {
            std::ofstream out(part, std::ios::binary | std::ios::trunc);
            // ofstream writes chars, and char may alias std::byte.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            const auto* chars = reinterpret_cast<const char*>(bytes.data());
            out.write(chars, static_cast<std::streamsize>(bytes.size()));
            out.close();
            if (!out) {
                std::error_code ignored;
                std::filesystem::remove(part, ignored);
                return std::unexpected(CoverError::WriteFailed);
            }
        }
        std::error_code error;
        std::filesystem::rename(part, file, error);
        if (error) {
            std::filesystem::remove(part, error);
            return std::unexpected(CoverError::WriteFailed);
        }
        // The same link with the other format, from before, would shadow
        // or outlive this one.
        const std::filesystem::path other =
            folder_ /
            (stem + std::string(extension(*format == CoverFormat::Png ? CoverFormat::Jpeg
                                                                      : CoverFormat::Png)));
        std::filesystem::remove(other, error);
        touch(file);
        evict(file);
        return file;
    }

  private:
    static void touch(const std::filesystem::path& file) {
        std::error_code ignored;
        std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now(),
                                         ignored);
    }

    static bool is_cover_file(const std::filesystem::path& file) {
        const std::filesystem::path ext = file.extension();
        return ext == extension(CoverFormat::Jpeg) || ext == extension(CoverFormat::Png);
    }

    // Drops the covers used longest ago until `keep_` are left, never `just_stored`.
    void evict(const std::filesystem::path& just_stored) const {
        std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> covers;
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(folder_, error)) {
            std::error_code entry_error;
            if (!entry.is_regular_file(entry_error) || !is_cover_file(entry.path()) ||
                entry.path() == just_stored) {
                continue;
            }
            const auto time = entry.last_write_time(entry_error);
            if (!entry_error) {
                covers.emplace_back(time, entry.path());
            }
        }
        if (covers.size() < keep_) {
            return; // with just_stored, keep_ or fewer
        }
        std::ranges::sort(covers); // oldest first
        const std::size_t drop = covers.size() - (keep_ - 1);
        for (std::size_t i = 0; i < drop; ++i) {
            std::filesystem::remove(covers[i].second, error);
        }
    }

    std::filesystem::path folder_;
    std::size_t keep_;
};

} // namespace am::daemon
