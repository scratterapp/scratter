#pragma once

#include "common/ipc_messages.hpp"
#include "net/catalog_parser.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::client {

[[nodiscard]] inline std::string playlist_summary(std::span<const net::Song> tracks) {
    if (tracks.empty()) {
        return "No songs yet";
    }
    std::uint64_t micros = 0;
    for (const net::Song& song : tracks) {
        micros += song.duration_micros;
    }
    std::string text =
        std::to_string(tracks.size()) + (tracks.size() == 1 ? " song, " : " songs, ");
    const std::uint64_t minutes = (micros + 30'000'000) / 60'000'000;
    if (minutes == 0) {
        return text + "under a minute";
    }
    const std::uint64_t hours = minutes / 60;
    const std::uint64_t rest = minutes % 60;
    if (hours > 0) {
        text += std::to_string(hours) + (hours == 1 ? " hour" : " hours");
        if (rest == 0) {
            return text;
        }
        text += ' ';
    }
    return text + std::to_string(rest) + (rest == 1 ? " minute" : " minutes");
}

template <std::invocable<std::string_view> Measure>
[[nodiscard]] std::string elide(std::string_view text, float max_width, Measure measure) {
    if (measure(text) <= max_width) {
        return std::string{text};
    }
    constexpr std::string_view kEllipsis = "\xE2\x80\xA6";
    auto start_of_letter = [&](std::size_t at) {
        while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0U) == 0x80U) {
            --at;
        }
        return at;
    };
    auto fits = [&](std::size_t length) {
        std::string candidate{text.substr(0, length)};
        candidate += kEllipsis;
        return measure(candidate) <= max_width;
    };
    std::size_t low = 0;
    std::size_t high = text.size();
    while (high - low > 1) {
        const std::size_t middle = low + (high - low) / 2;
        if (fits(middle)) {
            low = middle;
        } else {
            high = middle;
        }
    }
    std::size_t cut = start_of_letter(low);
    while (cut > 0 && text[cut - 1] == ' ') {
        --cut;
    }
    if (cut == 0 && !fits(0)) {
        return {};
    }
    std::string result{text.substr(0, cut)};
    result += kEllipsis;
    return result;
}

struct PlaylistQueue {
    std::vector<common::QueueItem> items;
    std::size_t start_index = 0;
};

[[nodiscard]] inline bool has_playable_tracks(std::span<const net::Song> tracks) noexcept {
    return std::ranges::any_of(tracks, [](const net::Song& song) { return song.catalog_id != 0; });
}

[[nodiscard]] inline PlaylistQueue
build_playlist_queue(std::span<const net::Song> tracks,
                     std::optional<std::size_t> start_row = std::nullopt) {
    if (start_row && (*start_row >= tracks.size() || tracks[*start_row].catalog_id == 0)) {
        return {};
    }
    PlaylistQueue queue;
    queue.items.reserve(tracks.size());
    std::size_t mapped_start = 0;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (tracks[i].catalog_id == 0) {
            continue;
        }
        if (start_row && i == *start_row) {
            mapped_start = queue.items.size();
        }
        queue.items.push_back(common::QueueItem{.catalog_id = tracks[i].catalog_id,
                                                .source = common::TrackSource::Catalog,
                                                .reserved = {}});
    }
    if (queue.items.size() > common::kMaxQueueItems) {
        const std::size_t half = common::kMaxQueueItems / 2;
        const std::size_t slice_start =
            mapped_start > half
                ? std::min(mapped_start - half, queue.items.size() - common::kMaxQueueItems)
                : 0;
        queue.items.erase(queue.items.begin(),
                          queue.items.begin() + static_cast<std::ptrdiff_t>(slice_start));
        if (queue.items.size() > common::kMaxQueueItems) {
            queue.items.resize(common::kMaxQueueItems);
        }
        mapped_start -= slice_start;
    }
    queue.start_index = mapped_start;
    return queue;
}

template <std::uniform_random_bit_generator Rng>
[[nodiscard]] PlaylistQueue build_shuffled_queue(std::span<const net::Song> tracks, Rng& rng) {
    PlaylistQueue queue;
    queue.items.reserve(tracks.size());
    for (const net::Song& song : tracks) {
        if (song.catalog_id == 0) {
            continue;
        }
        queue.items.push_back(common::QueueItem{
            .catalog_id = song.catalog_id, .source = common::TrackSource::Catalog, .reserved = {}});
    }
    std::ranges::shuffle(queue.items, rng);
    if (queue.items.size() > common::kMaxQueueItems) {
        queue.items.resize(common::kMaxQueueItems);
    }
    queue.start_index = 0;
    return queue;
}

} // namespace am::client
