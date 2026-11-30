#pragma once

// What the daemon says about an Apple Music song (#4): the details the player
// page sent in its am:track line (page_events.hpp), for the desktop's media
// widget and, in a TrackChangedEvent, for am-ui and amctl. The test sources'
// own details are in test_sources.hpp.
//
// Until am:track arrives, a song is only its catalog id: the details are
// empty and its length is 0, "not known yet".

#include "common/ipc_messages.hpp"
#include "daemon/cef_host/page_events.hpp"
#include "media_controls.hpp"

#include <chrono>
#include <cstdint>
#include <string>

namespace am::daemon {

// For the TrackChangedEvent. `details` belongs to another song (or none
// came yet) unless its catalog id is `catalog_id`; then only the id is sent.
[[nodiscard]] inline common::TrackChangedBody song_changed(std::uint64_t catalog_id,
                                                           const PageTrack& details) {
    const bool known = details.catalog_id == catalog_id;
    const auto length =
        known ? std::chrono::duration_cast<std::chrono::microseconds>(details.duration)
              : std::chrono::microseconds{0};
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

// For the media widget, the same rule.
[[nodiscard]] inline pal::TrackInfo song_info(std::uint64_t catalog_id, const PageTrack& details) {
    if (details.catalog_id != catalog_id) {
        return {};
    }
    return {.title = details.title,
            .artist = details.artist,
            .album = details.album,
            .artwork_url = details.artwork_url,
            .length = std::chrono::duration_cast<std::chrono::microseconds>(details.duration)};
}

} // namespace am::daemon
