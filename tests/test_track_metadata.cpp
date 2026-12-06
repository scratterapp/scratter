// Tests for what the daemon says about its test sources (src/daemon/test_sources.hpp,
// issue #106): the same title, artist, album and artwork go to the desktop's
// media widget and, in a TrackChangedEvent, to am-ui and amctl.

#include "daemon/song_info.hpp"
#include "daemon/test_sources.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <string_view>

namespace {

using namespace std::chrono_literals;
using am::common::TrackSource;
using am::daemon::source_info;
using am::daemon::track_changed;
using am::daemon::track_info;

constexpr TrackSource kAllSources[] = {TrackSource::Tone, TrackSource::ClearFilm,
                                       TrackSource::WidevineFilm};

} // namespace

TEST_CASE("the films carry the film's own metadata", "[track-metadata]") {
    for (const TrackSource film : {TrackSource::ClearFilm, TrackSource::WidevineFilm}) {
        const auto info = source_info(film);
        CHECK(info.title == "Tears of Steel");
        CHECK(info.artist == "Blender Foundation");
        CHECK(info.artwork_url == am::daemon::kTestFilmPoster);
        CHECK(info.artwork_url.starts_with("https://"));
    }
    // The album line tells the two films apart.
    CHECK(source_info(TrackSource::ClearFilm).album !=
          source_info(TrackSource::WidevineFilm).album);
}

TEST_CASE("the tone is by the app and has no artwork", "[track-metadata]") {
    const auto info = source_info(TrackSource::Tone);
    CHECK(info.title == "440 Hz test tone");
    CHECK(info.artist == am::common::kAppName);
    CHECK(info.album.empty());
    CHECK(info.artwork_url.empty());

    const auto none = source_info(TrackSource::None);
    CHECK(none.title.empty());
    CHECK(none.artist.empty());
    CHECK(none.album.empty());
    CHECK(none.artwork_url.empty());

    const auto none_event = track_changed(TrackSource::None, 734s);
    CHECK(none_event.source == TrackSource::None);
    CHECK(none_event.catalog_id == 0);
    CHECK(none_event.duration_micros == 0);
    CHECK(none_event.queue_index == am::common::kNoQueueIndex);
    CHECK(am::common::track_title(none_event).empty());
    CHECK(am::common::is_valid(none_event));
}

TEST_CASE("the desktop and the TrackChangedEvent hear the same thing", "[track-metadata]") {
    for (const TrackSource source : kAllSources) {
        INFO("source " << static_cast<int>(source));
        const auto length = source == TrackSource::Tone ? 0us : 734s;
        const auto desktop = track_info(source, length);
        const auto event = track_changed(source, length);

        CHECK(event.source == source);
        CHECK(event.catalog_id == 0);
        CHECK(event.duration_micros == static_cast<std::uint64_t>(desktop.length.count()));
        CHECK(am::common::track_title(event) == desktop.title);
        CHECK(am::common::track_artist(event) == desktop.artist);
        CHECK(am::common::track_album(event) == desktop.album);
        CHECK(am::common::track_artwork_url(event) == desktop.artwork_url);
        CHECK(am::common::is_valid(event)); // what decode_body() will check on arrival
    }
}

TEST_CASE("a song is its catalog id until the page says more", "[track-metadata]") {
    using am::daemon::PageTrack;
    const PageTrack details{.catalog_id = 617154366,
                            .title = "Get Lucky",
                            .artist = "Daft Punk",
                            .album = "Random Access Memories",
                            .artwork_url = "https://is1-ssl.mzstatic.com/x/600x600bb.jpg",
                            .duration = std::chrono::milliseconds{369629},
                            .preview = false};

    const auto known = am::daemon::song_changed(617154366, details);
    CHECK(known.catalog_id == 617154366);
    CHECK(known.source == TrackSource::Catalog);
    CHECK(known.duration_micros == 369'629'000);
    CHECK(am::common::track_title(known) == "Get Lucky");
    CHECK(am::common::track_artist(known) == "Daft Punk");
    CHECK(am::common::track_album(known) == "Random Access Memories");
    CHECK(am::common::track_artwork_url(known) == "https://is1-ssl.mzstatic.com/x/600x600bb.jpg");
    CHECK(am::common::is_valid(known));

    const auto info = am::daemon::song_info(617154366, details);
    CHECK(info.title == "Get Lucky");
    CHECK(info.length == 369'629'000us);

    // Details for another song (the one before, say) aren't this one's.
    const auto unknown = am::daemon::song_changed(1, details);
    CHECK(unknown.catalog_id == 1);
    CHECK(unknown.duration_micros == 0);
    CHECK(am::common::track_title(unknown).empty());
    CHECK(am::common::is_valid(unknown));
    CHECK(am::daemon::song_info(1, details).title.empty());
    CHECK(am::daemon::song_info(1, details).length == 0us);
}

TEST_CASE("a preview is no longer than Apple's 30 seconds, whatever the page says",
          "[track-metadata]") {
    using am::daemon::PageTrack;
    using am::daemon::song_length;
    // The length is how far a seek goes, so a full song's duration on a
    // preview would let one go past what the page can play.
    PageTrack details;
    details.catalog_id = 617154366;
    details.duration = std::chrono::milliseconds{369629};
    details.preview = true;
    CHECK(song_length(details) == 30s);
    CHECK(am::daemon::song_changed(617154366, details).duration_micros == 30'000'000);
    CHECK(am::daemon::song_info(617154366, details).length == 30s);

    // A preview of a song shorter than that is the whole song.
    details.duration = std::chrono::milliseconds{12345};
    CHECK(song_length(details) == 12'345'000us);

    // Signed in, the song plays to its end.
    details.duration = std::chrono::milliseconds{369629};
    details.preview = false;
    CHECK(song_length(details) == 369'629'000us);
}

namespace {
constexpr std::chrono::microseconds length_of(std::chrono::milliseconds duration, bool preview) {
    am::daemon::PageTrack details;
    details.duration = duration;
    details.preview = preview;
    return am::daemon::song_length(details);
}
} // namespace
static_assert(length_of(std::chrono::minutes{5}, true) == am::daemon::kPreviewLength);
static_assert(length_of(std::chrono::minutes{5}, false) == std::chrono::minutes{5});
