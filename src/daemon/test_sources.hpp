#pragma once

#include "common/app_name.hpp"
#include "common/ipc_messages.hpp"
#include "media_controls.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace am::daemon {

// CC BY 3.0, Blender Foundation.
inline constexpr std::string_view kTestFilmPoster =
    "https://upload.wikimedia.org/wikipedia/commons/thumb/7/70/Tos-poster.png/330px-Tos-poster.png";

struct SourceInfo {
    std::string_view title;
    std::string_view artist;
    std::string_view album;
    std::string_view artwork_url;
};

[[nodiscard]] constexpr SourceInfo source_info(common::TrackSource source) noexcept {
    switch (source) {
    case common::TrackSource::Tone:
        return {.title = "440 Hz test tone",
                .artist = common::kAppName,
                .album = {},
                .artwork_url = {}};
    case common::TrackSource::ClearFilm:
        return {.title = "Tears of Steel",
                .artist = "Blender Foundation",
                .album = "Unencrypted test film",
                .artwork_url = kTestFilmPoster};
    case common::TrackSource::WidevineFilm:
        return {.title = "Tears of Steel",
                .artist = "Blender Foundation",
                .album = "Widevine test film",
                .artwork_url = kTestFilmPoster};
    case common::TrackSource::Catalog:
    case common::TrackSource::None:
        return {};
    }
    return {};
}

[[nodiscard]] inline pal::TrackInfo track_info(common::TrackSource source,
                                               std::chrono::microseconds length) {
    const SourceInfo info = source_info(source);
    return {.title = std::string(info.title),
            .artist = std::string(info.artist),
            .album = std::string(info.album),
            .artwork_url = std::string(info.artwork_url),
            .length = length};
}

[[nodiscard]] constexpr common::TrackChangedBody
track_changed(common::TrackSource source, std::chrono::microseconds length) noexcept {
    const SourceInfo info = source_info(source);
    const bool none = source == common::TrackSource::None;
    return {
        .catalog_id = 0,
        .duration_micros = none ? 0ULL : static_cast<std::uint64_t>(length.count()),
        .source = source,
        .reserved = {},
        .queue_index = none ? common::kNoQueueIndex : 0U,
        .title = common::make_text_field<common::kTrackTitleBytes>(info.title),
        .artist = common::make_text_field<common::kTrackArtistBytes>(info.artist),
        .album = common::make_text_field<common::kTrackAlbumBytes>(info.album),
        .artwork_url = common::make_url_field(info.artwork_url),
    };
}

static_assert(kTestFilmPoster.size() <= common::kTrackArtworkUrlBytes);

} // namespace am::daemon
