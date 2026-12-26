#include "media_controls.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

using namespace std::chrono_literals;
using am::common::PlaybackState;
using am::pal::MediaControls;
using am::pal::MediaRequest;
using am::pal::Reactor;

namespace {

std::string test_name(std::string_view test) {
    return std::string(am::common::kAppName) + "_test_" + std::string(test);
}

std::optional<Reactor> create_or_skip_reactor() {
    auto reactor = Reactor::create();
    if (!reactor) {
        WARN("no reactor on this platform yet (" << reactor.error().message() << "), skipping");
        return std::nullopt;
    }
    return std::move(*reactor);
}

std::optional<MediaControls> open_or_skip(Reactor& reactor, std::string_view test, int& requests) {
    auto controls = MediaControls::open(
        reactor, [&requests](const MediaRequest&) { ++requests; }, test_name(test));
    if (!controls) {
        CHECK(controls.error() == std::errc::function_not_supported);
        WARN("no media controls here (" << controls.error().message() << "), skipping");
        return std::nullopt;
    }
    return std::move(*controls);
}

void run_pending(Reactor& reactor) {
    for (int i = 0; i < 10; ++i) {
        CHECK(reactor.run_once(0ms).has_value());
    }
}

} // namespace

TEST_CASE("an empty name is rejected", "[media]") {
    auto reactor = create_or_skip_reactor();
    if (!reactor) {
        return;
    }
    auto controls = MediaControls::open(*reactor, [](const MediaRequest&) {}, "");
    REQUIRE_FALSE(controls.has_value());
    CHECK((controls.error() == std::errc::invalid_argument ||
           controls.error() == std::errc::function_not_supported));
}

TEST_CASE("the setters take a whole track's life without sending requests", "[media]") {
    auto reactor = create_or_skip_reactor();
    if (!reactor) {
        return;
    }
    int requests = 0;
    auto controls = open_or_skip(*reactor, "track", requests);
    if (!controls) {
        return;
    }

    controls->set_volume(80);
    controls->set_track({
        .title = "Test Track",
        .artist = "Test Artist",
        .album = "Test Album",
        // A missing file, not a web address: on Windows an image still downloading at exit can hang
        // (#296).
        .artwork_url = "file:///C:/nonexistent/cover.jpg",
        .length = 3min,
    });
    controls->set_playback_state(PlaybackState::Buffering);
    controls->set_playback_state(PlaybackState::Playing);
    run_pending(*reactor);

    controls->set_position(1s);
    controls->set_position(2s);
    controls->seeked(90s);
    controls->set_playback_state(PlaybackState::Paused);
    controls->set_volume(0);
    controls->set_volume(100);
    run_pending(*reactor);

    controls->set_playback_state(PlaybackState::Stopped);
    controls->clear_track();
    run_pending(*reactor);

    CHECK(requests == 0);
}

TEST_CASE("odd track info is accepted", "[media]") {
    auto reactor = create_or_skip_reactor();
    if (!reactor) {
        return;
    }
    int requests = 0;
    auto controls = open_or_skip(*reactor, "odd_track", requests);
    if (!controls) {
        return;
    }

    controls->set_track({});
    run_pending(*reactor);

    controls->set_track({
        .title = std::string(1000, 'x'),
        .artist = "Sigur R\xc3\xb3s",
        .album = "\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88",
        .artwork_url = "",
        .length = 0s,
    });
    run_pending(*reactor);

    controls->set_position(10min);
    controls->clear_track();
    controls->clear_track();
    run_pending(*reactor);

    CHECK(requests == 0);
}

TEST_CASE("media controls can be moved, closed and opened again", "[media]") {
    auto reactor = create_or_skip_reactor();
    if (!reactor) {
        return;
    }
    int requests = 0;
    {
        auto controls = open_or_skip(*reactor, "reopen", requests);
        if (!controls) {
            return;
        }
        MediaControls moved = std::move(*controls);
        moved.set_playback_state(PlaybackState::Playing);
        run_pending(*reactor);
    }
    run_pending(*reactor);

    auto again = open_or_skip(*reactor, "reopen", requests);
    REQUIRE(again.has_value());
    again->set_playback_state(PlaybackState::Paused);
    run_pending(*reactor);

    CHECK(requests == 0);
}
