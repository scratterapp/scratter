#pragma once

// Details from am:track (#4); until it arrives a song is only its id. A preview's length is capped
// at 30 s so seeks can't pass what plays.

#include "common/ipc_messages.hpp"
#include "daemon/browser_host/page_events.hpp"
#include "media_controls.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>

namespace am::daemon {

inline constexpr std::chrono::seconds kPreviewLength{30};

[[nodiscard]] constexpr std::chrono::microseconds song_length(const PageTrack& details) noexcept {
    const auto length = std::chrono::duration_cast<std::chrono::microseconds>(details.duration);
    return details.preview ? std::min<std::chrono::microseconds>(length, kPreviewLength) : length;
}

[[nodiscard]] inline common::TrackChangedBody song_changed(std::uint64_t catalog_id,
                                                           const PageTrack& details) {
    const bool known = details.catalog_id == catalog_id;
    const auto length = known ? song_length(details) : std::chrono::microseconds{0};
    return {
        .catalog_id = catalog_id,
        .duration_micros = static_cast<std::uint64_t>(length.count()),
        .source = common::TrackSource::Catalog,
        .reserved = {},
        .queue_index = 0,
        .title = common::make_text_field<common::kTrackTitleBytes>(known ? details.title : ""),
        .artist = common::make_text_field<common::kTrackArtistBytes>(known ? details.artist : ""),
        .album = common::make_text_field<common::kTrackAlbumBytes>(known ? details.album : ""),
        .artwork_url = common::make_url_field(known ? details.artwork_url : ""),
    };
}

[[nodiscard]] inline pal::TrackInfo song_info(std::uint64_t catalog_id, const PageTrack& details) {
    if (details.catalog_id != catalog_id) {
        return {};
    }
    return {.title = details.title,
            .artist = details.artist,
            .album = details.album,
            .artwork_url = details.artwork_url,
            .length = song_length(details)};
}

} // namespace am::daemon
