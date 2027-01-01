// As the daemon does: a Play, Pause or Stop goes to set_state(), then after_state_change() if
// something changed. tick() is the daemon's timer.

#include "daemon/playback.hpp"

#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/sine_generator.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::audio::AudioPath;
using am::audio::SineGenerator;
using am::common::CommandStatus;
using am::common::PlaybackProblem;
using am::common::PlaybackState;
using am::common::QueueItem;
using am::common::QueueList;
using am::common::RepeatMode;
using am::common::TrackSource;
using am::daemon::frames_in;
using am::daemon::kEndOfSongGrace;
using am::daemon::kPageSilence;
using am::daemon::kReconnectedAfter;
using am::daemon::kReconnectEvery;
using am::daemon::kReconnectLimit;
using am::daemon::PageError;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageTrack;
using am::daemon::PageVerdict;
using am::daemon::Playback;
using am::daemon::PlaybackHooks;
using am::daemon::PlaybackSetup;
using am::daemon::uses_page;
using std::chrono::microseconds;

constexpr std::uint32_t kRate = 48000;

static_assert(uses_page(TrackSource::Catalog));
static_assert(!uses_page(TrackSource::Tone));
static_assert(frames_in(1s, kRate) == kRate);
static_assert(frames_in(1500ms, kRate) == 72000);

QueueItem tone() { return {.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}}; }
QueueItem song(std::uint64_t id) {
    return {.catalog_id = id, .source = TrackSource::Catalog, .reserved = {}};
}

QueueList list_of(std::vector<QueueItem> items, std::uint32_t current) {
    return {.current_index = current, .revision = 0, .items = std::move(items)};
}

PageEvent track_of(std::uint64_t id, std::uint64_t load = 0) {
    PageEvent event;
    event.kind = PageEventKind::Track;
    event.load = load;
    event.track = PageTrack{.catalog_id = id,
                            .title = "Song " + std::to_string(id),
                            .artist = "Artist",
                            .album = "Album",
                            .artwork_url = "",
                            .duration = 200s,
                            .preview = false};
    return event;
}

PageEvent event_of(PageEventKind kind) {
    PageEvent event;
    event.kind = kind;
    return event;
}

PageEvent error_of(PageError error, std::uint64_t load) {
    PageEvent event;
    event.kind = PageEventKind::Error;
    event.error = error;
    event.load = load;
    return event;
}

PageEvent ended_of(std::uint64_t load) {
    PageEvent event;
    event.kind = PageEventKind::Ended;
    event.load = load;
    return event;
}

struct Fixture {
    std::unique_ptr<AudioPath> audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine{kRate};
    std::vector<float> out = std::vector<float>(480 * AudioPath::kChannels);

    CommandStatus page_answer = CommandStatus::Ok;
    std::vector<std::string> calls;
    std::vector<std::pair<std::uint64_t, bool>> songs_requested;
    std::vector<std::uint64_t> loads_requested;
    std::vector<microseconds> page_seeks;
    std::vector<std::uint64_t> next_songs;
    std::vector<std::uint64_t> similar_asked;
    std::vector<std::pair<std::string, std::uint64_t>> stations_asked;
    std::vector<std::uint64_t> stations_dropped;
    std::vector<CommandStatus> stations_done;
    std::vector<PlaybackProblem> problems;
    PlaybackState state_when_done = PlaybackState::Stopped;
    // Only given to Playback when `timed`, so other tests see every press load at once.
    std::chrono::steady_clock::time_point clock{};
    std::chrono::system_clock::time_point wall_clock{};
    bool timed;
    int page_reloads = 0;
    std::function<void()> on_request;
    bool page_has_token = true;
    std::optional<Playback> playback;

    explicit Fixture(PlaybackSetup setup = {}, bool timed_ = false) : timed(timed_) {
        playback.emplace(*audio, sine, setup, hooks());
    }

    void advance(std::chrono::milliseconds by) {
        clock += by;
        wall_clock += by;
    }

    PlaybackHooks hooks() {
        return PlaybackHooks{
            .prepare_page =
                [this] {
                    calls.emplace_back("prepare_page");
                    return page_answer;
                },
            .drop_page_events = [this] { calls.emplace_back("drop_page_events"); },
            .show_page = [this] { calls.emplace_back("show_page"); },
            .request_song =
                [this](std::uint64_t id, std::uint64_t load, bool again) {
                    calls.emplace_back("request_song");
                    songs_requested.emplace_back(id, again);
                    loads_requested.push_back(load);
                    if (on_request) {
                        on_request();
                    }
                    if (page_has_token) {
                        playback->page_asked();
                    }
                },
            .next_song_changed = [this](std::uint64_t id) { next_songs.push_back(id); },
            .find_similar = [this](std::uint64_t load) { similar_asked.push_back(load); },
            .ask_station =
                [this](std::string_view id, std::uint64_t number) {
                    stations_asked.emplace_back(id, number);
                },
            .drop_station = [this](std::uint64_t number) { stations_dropped.push_back(number); },
            .station_done = [this](CommandStatus status) { stations_done.push_back(status); },
            .seek_page =
                [this](microseconds to) {
                    calls.emplace_back("seek_page");
                    page_seeks.push_back(to);
                },
            .sync_outputs = [this] { calls.emplace_back("sync_outputs"); },
            .tick_soon = [this] { calls.emplace_back("tick_soon"); },
            .switched =
                [this] {
                    calls.emplace_back("switched");
                    state_when_done = audio->state();
                },
            .seeked =
                [this] {
                    calls.emplace_back("seeked");
                    state_when_done = audio->state();
                },
            .stopped_itself =
                [this] {
                    calls.emplace_back("stopped_itself");
                    state_when_done = audio->state();
                },
            .reload_page =
                [this] {
                    calls.emplace_back("reload_page");
                    ++page_reloads;
                },
            .page_silent = [this] { calls.emplace_back("page_silent"); },
            .problem_changed = [this] { problems.push_back(playback->problem()); },
            .now = timed ? std::function<std::chrono::steady_clock::time_point()>(
                               [this] { return clock; })
                         : nullptr,
            .wall_now = timed ? std::function<std::chrono::system_clock::time_point()>(
                                    [this] { return wall_clock; })
                              : nullptr,
        };
    }

    void fade_out() {
        for (int i = 0; i < 10; ++i) {
            audio->render(out);
        }
    }

    void command(PlaybackState state) {
        if (playback->set_state(state)) {
            playback->after_state_change();
        }
    }

    void finish() {
        fade_out();
        playback->tick();
    }

    [[nodiscard]] microseconds position() const {
        return microseconds{static_cast<std::int64_t>(audio->position_micros())};
    }
    void move_to(microseconds at) const { audio->set_position_frames(frames_in(at, kRate)); }

    [[nodiscard]] bool called(const std::string& hook) const {
        return std::ranges::find(calls, hook) != calls.end();
    }
};

struct SongFixture : Fixture {
    explicit SongFixture(std::vector<QueueItem> items, std::uint32_t current = 0,
                         bool timed_ = false)
        : Fixture(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false},
                  timed_) {
        const QueueList list = list_of(std::move(items), current);
        REQUIRE(playback->replace(list) == CommandStatus::Ok);
        playback->tick();
        REQUIRE_FALSE(playback->switching());
        calls.clear();
        songs_requested.clear();
        loads_requested.clear();
    }
};

} // namespace

TEST_CASE("playback starts with what the daemon was started with", "[playback]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.playback->length() == 60s);
    CHECK(f.audio->length_frames() == frames_in(60s, kRate));
    f.audio->render(f.out);
    CHECK(std::ranges::any_of(f.out, [](float sample) { return sample != 0.0f; }));
    CHECK(f.playback->queue().size() == 1);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK_FALSE(f.playback->switching());
    CHECK_FALSE(f.playback->seeking());
}

TEST_CASE("playback can start with nothing loaded (#181)", "[playback]") {
    CHECK_FALSE(am::daemon::uses_page(TrackSource::None));
    const PlaybackSetup empty{.first = TrackSource::None,
                              .tone_length = 60s,
                              .has_output = true,
                              .state = PlaybackState::Playing};
    Fixture f(empty);
    CHECK(f.playback->source() == TrackSource::None);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.playback->length() == 0us);
    CHECK(f.playback->queue().empty());
    CHECK(f.playback->queue().index() == am::common::kNoQueueIndex);
    CHECK(f.calls.empty());

    const auto track = f.playback->current_track();
    CHECK(track.source == TrackSource::None);
    CHECK(track.catalog_id == 0);
    CHECK(track.duration_micros == 0);
    CHECK(track.queue_index == am::common::kNoQueueIndex);
    CHECK(am::common::track_title(track).empty());
    CHECK(am::common::is_valid(track));

    f.audio->render(f.out);
    CHECK(std::ranges::all_of(f.out, [](float sample) { return sample == 0.0f; }));
    CHECK(f.audio->quiet());

    CHECK_FALSE(f.playback->set_state(PlaybackState::Playing));
    CHECK_FALSE(f.playback->set_state(PlaybackState::Paused));
    CHECK_FALSE(f.playback->set_state(PlaybackState::Stopped));
    CHECK(f.playback->state() == PlaybackState::Stopped);

    CHECK(f.playback->next() == CommandStatus::Failed);
    const Playback::NextPress pressed = f.playback->press_next();
    CHECK(pressed.status == CommandStatus::Failed);
    CHECK_FALSE(pressed.stopped);
    CHECK(f.playback->previous() == CommandStatus::Failed);
    CHECK(f.playback->seek(10s) == CommandStatus::NotSupported);

    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    CHECK(f.playback->switching());
    CHECK(f.playback->set_state(PlaybackState::Paused));
    f.finish();
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.playback->queue().size() == 1);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.audio->state() == PlaybackState::Paused);
}

TEST_CASE("appending to an empty queue loads item 0, or leaves it empty if not ready",
          "[playback][queue]") {
    const PlaybackSetup empty{.first = TrackSource::None,
                              .tone_length = 0s,
                              .has_output = false,
                              .state = PlaybackState::Stopped};
    const std::array items{song(1), tone()};

    Fixture refused(empty);
    refused.page_answer = CommandStatus::NotSupported;
    CHECK(refused.playback->append(items) == CommandStatus::NotSupported);
    CHECK(refused.playback->queue().empty());
    CHECK(refused.playback->source() == TrackSource::None);
    CHECK_FALSE(refused.playback->switching());

    Fixture f(empty);
    CHECK(f.playback->append({}) == CommandStatus::Failed);
    const std::vector<am::common::QueueItem> too_many(am::common::kMaxQueueItems + 1, tone());
    CHECK(f.playback->append(too_many) == CommandStatus::Failed);
    CHECK(f.playback->queue().empty());
    REQUIRE(f.playback->append(items) == CommandStatus::Ok);
    CHECK(f.playback->queue().size() == 2);
    CHECK(f.playback->queue().index() == 0);
    CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
    f.playback->tick();
    CHECK(f.playback->source() == TrackSource::Catalog);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("playback can start stopped with the tone ready to play", "[playback]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone,
                            .tone_length = 0s,
                            .has_output = true,
                            .state = PlaybackState::Stopped});
    CHECK(f.audio->state() == PlaybackState::Stopped);
    f.audio->render(f.out);
    CHECK(std::ranges::all_of(f.out, [](float sample) { return sample == 0.0f; }));
    CHECK(f.audio->quiet());
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.calls.empty());

    f.command(PlaybackState::Playing);
    for (int i = 0; i < 10; ++i) {
        f.audio->top_up(f.sine);
        f.audio->render(f.out);
    }
    CHECK(std::ranges::any_of(f.out, [](float sample) { return sample != 0.0f; }));
}

TEST_CASE("what's loaded first after a quiet start plays", "[playback][switch]") {
    const PlaybackSetup quiet{.first = TrackSource::Tone,
                              .tone_length = 0s,
                              .has_output = false,
                              .state = PlaybackState::Stopped};
    Fixture f(quiet);
    REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->source() == TrackSource::Catalog);
    CHECK(f.audio->state() == PlaybackState::Playing);

    Fixture played(quiet);
    played.command(PlaybackState::Playing);
    played.command(PlaybackState::Stopped);
    REQUIRE(played.playback->load(song(1)) == CommandStatus::Ok);
    played.playback->tick();
    CHECK(played.audio->state() == PlaybackState::Stopped);
}

TEST_CASE("a switch waits for the old source to fade out", "[playback][switch]") {
    Fixture f;
    REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
    CHECK(f.calls == std::vector<std::string>{"prepare_page", "drop_page_events", "sync_outputs",
                                              "tick_soon"});
    CHECK(f.playback->switching());
    CHECK(f.playback->heading_to() == TrackSource::Catalog);
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);

    f.playback->tick();
    CHECK(f.playback->switching());

    f.calls.clear();
    f.finish();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->source() == TrackSource::Catalog);
    CHECK(f.calls == std::vector<std::string>{"show_page", "request_song", "switched"});
    CHECK(f.state_when_done == PlaybackState::Playing);
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.position() == 0us);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.playback->current_track().source == TrackSource::Catalog);
}

TEST_CASE("without a sound card a switch is done on the next tick", "[playback][switch]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
    REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->source() == TrackSource::Catalog);
}

TEST_CASE("a source that can't play changes nothing", "[playback][switch]") {
    Fixture f;
    f.page_answer = CommandStatus::NotSupported;
    CHECK(f.playback->load(song(1)) == CommandStatus::NotSupported);
    f.page_answer = CommandStatus::Failed;
    CHECK(f.playback->replace(list_of({tone(), song(1)}, 1)) == CommandStatus::Failed);
    CHECK(f.calls == std::vector<std::string>{"prepare_page", "prepare_page"});
    CHECK_FALSE(f.playback->switching());
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.playback->queue().size() == 1);
    CHECK(f.playback->current_track().queue_index == 0);

    f.calls.clear();
    CHECK(f.playback->load(tone()) == CommandStatus::Ok);
    CHECK_FALSE(f.called("prepare_page"));
}

TEST_CASE("a switch's hooks see the new queue in place", "[playback][switch]") {
    const PlaybackSetup setup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false};
    Fixture f(setup);
    std::vector<std::size_t> sizes_seen;
    PlaybackHooks hooks = f.hooks();
    hooks.sync_outputs = [&] { sizes_seen.push_back(f.playback->queue().size()); };
    hooks.tick_soon = [&] { f.playback->tick(); };
    f.playback.emplace(*f.audio, f.sine, setup, hooks);

    REQUIRE(f.playback->replace(list_of({tone(), song(1), tone()}, 1)) == CommandStatus::Ok);
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->source() == TrackSource::Catalog);
    CHECK(f.playback->current_track().queue_index == 1);
    CHECK(sizes_seen == std::vector<std::size_t>{3});

    REQUIRE(f.playback->next() == CommandStatus::Ok);
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.playback->current_track().queue_index == 2);

    REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(sizes_seen == std::vector<std::size_t>{3, 3, 1});
}

TEST_CASE("a play or pause during a switch is what the new source starts in",
          "[playback][switch]") {
    Fixture f;
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.command(PlaybackState::Paused);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    f.finish();
    CHECK(f.audio->state() == PlaybackState::Paused);

    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.command(PlaybackState::Playing);
    f.finish();
    CHECK(f.audio->state() == PlaybackState::Playing);

    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.command(PlaybackState::Paused);
    f.command(PlaybackState::Playing);
    f.command(PlaybackState::Paused);
    f.finish();
    CHECK(f.audio->state() == PlaybackState::Paused);
}

TEST_CASE("a stop during a switch, or a pause during a seek, is what it ends in",
          "[playback][switch][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});

    SECTION("a stop during a switch") {
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        CHECK(f.playback->state() == PlaybackState::Playing);
        CHECK(f.playback->set_state(PlaybackState::Stopped));
        CHECK(f.playback->state() == PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK_FALSE(f.playback->set_state(PlaybackState::Stopped));
        f.playback->tick();
        REQUIRE(f.playback->switching());
        CHECK(f.playback->state() == PlaybackState::Stopped);
        f.finish();
        CHECK(f.state_when_done == PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("a pause during a seek") {
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        CHECK(f.playback->state() == PlaybackState::Playing);
        CHECK(f.playback->set_state(PlaybackState::Paused));
        CHECK(f.playback->state() == PlaybackState::Paused);
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK_FALSE(f.playback->set_state(PlaybackState::Paused));
        f.playback->tick();
        REQUIRE(f.playback->seeking());
        CHECK(f.playback->state() == PlaybackState::Paused);
        f.finish();
        CHECK(f.state_when_done == PlaybackState::Paused);
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK(f.position() == 5s);
    }
    SECTION("and back again before it's done") {
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.command(PlaybackState::Paused);
        f.command(PlaybackState::Playing);
        f.finish();
        CHECK(f.state_when_done == PlaybackState::Playing);
    }
}

TEST_CASE("a request during a switch or a seek is answered before it's done",
          "[playback][switch][seek]") {
    const auto request = [](Fixture& f, PlaybackState state) {
        f.command(state);
        f.calls.emplace_back("ack");
    };

    SECTION("a pause during a switch, without a sound card") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.calls.clear();
        request(f, PlaybackState::Paused);
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "switched"});
        CHECK(f.state_when_done == PlaybackState::Paused);
    }
    SECTION("a stop during a seek, without a sound card") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = false});
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.calls.clear();
        request(f, PlaybackState::Stopped);
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "seeked"});
        CHECK(f.state_when_done == PlaybackState::Stopped);
        CHECK(f.position() == 0s); // and not where the seek was going
    }
    SECTION("a play during a seek that has already faded out") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
        f.command(PlaybackState::Paused);
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.fade_out();
        f.calls.clear();
        request(f, PlaybackState::Playing);
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "seeked"});
        CHECK(f.state_when_done == PlaybackState::Playing);
    }
    SECTION("two requests in a row, both before the tick") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.calls.clear();
        request(f, PlaybackState::Paused);
        request(f, PlaybackState::Playing);
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "ack", "switched"});
        CHECK(f.state_when_done == PlaybackState::Playing);
    }
    SECTION("a volume change during a seek") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = false});
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.calls.clear();
        f.playback->after_state_change();
        f.calls.emplace_back("ack");
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "seeked"});
    }
    SECTION("with nothing under way, nothing waits") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        request(f, PlaybackState::Paused);
        CHECK(f.calls == std::vector<std::string>{"ack"});
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
    }
}

TEST_CASE("set_state() plays, pauses and stops what plays", "[playback]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK_FALSE(f.playback->set_state(PlaybackState::Playing));
    CHECK(f.playback->set_state(PlaybackState::Paused));
    CHECK(f.audio->state() == PlaybackState::Paused);
    CHECK(f.playback->set_state(PlaybackState::Stopped));
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.calls.empty());
}

TEST_CASE("Stop, then Play before it has faded out, starts at 0", "[playback]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    f.audio->set_position_frames(std::uint64_t{20} * kRate);
    CHECK(f.playback->set_state(PlaybackState::Stopped));
    CHECK(f.playback->set_state(PlaybackState::Playing));
    CHECK(f.audio->position_micros() == 0);
}

TEST_CASE("Stop during a seek ends at 0, and so does a Play right after it", "[playback][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = false});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    CHECK(f.playback->set_state(PlaybackState::Stopped));
    f.playback->tick();
    CHECK_FALSE(f.playback->seeking());
    CHECK(f.called("seeked"));
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.audio->position_micros() == 0);
    CHECK(f.playback->set_state(PlaybackState::Playing));
    CHECK(f.audio->position_micros() == 0);
}

TEST_CASE("a second load during a switch keeps the first one's play state", "[playback][switch]") {
    Fixture f;
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
    f.finish();
    CHECK(f.playback->source() == TrackSource::Catalog);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("a load during a seek drops the seek and plays on as before it",
          "[playback][switch][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    REQUIRE(f.audio->state() == PlaybackState::Paused);
    REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
    CHECK_FALSE(f.playback->seeking());
    f.finish();
    CHECK_FALSE(f.called("seeked"));
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.position() == 0us);
}

TEST_CASE("a seek pauses, waits for the fade-out, then plays on from there", "[playback][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    CHECK(f.calls == std::vector<std::string>{"sync_outputs", "tick_soon"});
    CHECK(f.playback->seeking());
    CHECK(f.audio->state() == PlaybackState::Paused);
    f.playback->tick();
    CHECK(f.playback->seeking());

    f.calls.clear();
    f.finish();
    CHECK_FALSE(f.playback->seeking());
    CHECK(f.calls == std::vector<std::string>{"seeked"});
    CHECK(f.state_when_done == PlaybackState::Playing);
    CHECK(f.position() == 20s);

    SECTION("past the end is the end") {
        REQUIRE(f.playback->seek(90s) == CommandStatus::Ok);
        f.finish();
        CHECK(f.audio->position_frames() == 0);
    }
    SECTION("a stopped player is paused at the new place") {
        f.command(PlaybackState::Stopped);
        f.fade_out();
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK(f.position() == 5s);
    }
    SECTION("a second seek keeps the first one's play state") {
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        REQUIRE(f.playback->seek(7s) == CommandStatus::Ok);
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.position() == 7s);
    }
    SECTION("a play or stop during it is what it plays on in") {
        f.command(PlaybackState::Paused);
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.command(PlaybackState::Playing);
        CHECK(f.audio->state() == PlaybackState::Paused);
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Playing);

        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.command(PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Paused);
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

TEST_CASE("a seek is refused with no length, and during a switch", "[playback][seek]") {
    Fixture f;
    CHECK(f.playback->seek(5s) == CommandStatus::NotSupported);
    REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
    CHECK(f.playback->seek(5s) == CommandStatus::NotSupported);
    f.finish();
    f.playback->take_song(track_of(1).track);
    f.calls.clear();
    CHECK(f.playback->seek(5s) == CommandStatus::Ok);
    CHECK(f.calls == std::vector<std::string>{"sync_outputs", "seek_page", "tick_soon"});
    CHECK(f.page_seeks == std::vector<microseconds>{5s});
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    CHECK(f.playback->seek(5s) == CommandStatus::Failed);
}

TEST_CASE("Next and Previous at the ends of the queue", "[playback][queue]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});

    SECTION("Next on the last item changes nothing") {
        CHECK(f.playback->next() == CommandStatus::Failed);
        CHECK_FALSE(f.playback->switching());
        CHECK(f.calls.empty());
    }
    SECTION("Next pressed on the last item stops") {
        Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK(pressed.at_end);
        CHECK(pressed.stopped);
        CHECK_FALSE(f.playback->switching());
        CHECK(f.playback->state() == PlaybackState::Stopped);
        CHECK(f.playback->queue().size() == 1);
        pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK(pressed.at_end);
        CHECK_FALSE(pressed.stopped);
    }
    SECTION("what's loaded after Next stopped at the end stays stopped") {
        CHECK(f.playback->press_next().stopped);
        REQUIRE(f.playback->replace(list_of({tone(), tone()}, 0)) == CommandStatus::Ok);
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("Next pressed on the last item during a switch to it: the switch ends stopped") {
        REQUIRE(f.playback->replace(list_of({tone(), tone()}, 1)) == CommandStatus::Ok);
        REQUIRE(f.playback->switching());
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK(pressed.stopped);
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("Next pressed with an item after it moves on") {
        REQUIRE(f.playback->replace(list_of({tone(), tone()}, 0)) == CommandStatus::Ok);
        f.finish();
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.at_end);
        CHECK_FALSE(pressed.stopped);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous on the first item, with a length, is a seek to 0") {
        f.move_to(1s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->seeking());
        CHECK_FALSE(f.playback->switching());
        f.finish();
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous on the first item, without a length, loads it again") {
        Fixture endless;
        CHECK(endless.playback->previous() == CommandStatus::Ok);
        CHECK(endless.playback->switching());
        endless.finish();
        CHECK(endless.playback->current_track().queue_index == 0);
        CHECK(endless.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous early in a later item goes back one, later restarts it") {
        REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 2)) == CommandStatus::Ok);
        f.finish();
        f.move_to(1s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        f.move_to(10s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->seeking());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.position() == 0us);
    }
    SECTION("Previous during a switch counts from the start of the item it goes to") {
        REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 2)) == CommandStatus::Ok);
        f.move_to(30s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a stopped item loads again and stays stopped") {
        f.command(PlaybackState::Stopped);
        f.fade_out();
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

TEST_CASE("Previous twice quickly starts the song over, then goes back one", "[playback][queue]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 2)) == CommandStatus::Ok);
    f.finish();
    f.move_to(20s);
    CHECK(f.playback->previous() == CommandStatus::Ok);
    CHECK(f.playback->seeking());
    CHECK_FALSE(f.playback->switching());

    SECTION("the second press during the first one's seek") {}
    SECTION("the second press a second after the seek is done") {
        f.finish();
        CHECK(f.playback->current_track().queue_index == 2);
        CHECK(f.position() == 0us);
        f.move_to(1s);
    }
    CHECK(f.playback->previous() == CommandStatus::Ok);
    CHECK(f.playback->switching());
    f.finish();
    CHECK(f.playback->current_track().queue_index == 1);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("Stop during a seek, then Previous, stays stopped", "[playback][queue][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    SECTION("on the first item, it loads again") {}
    SECTION("further in, the item before loads") {
        REQUIRE(f.playback->replace(list_of({tone(), tone()}, 1)) == CommandStatus::Ok);
        f.finish();
    }
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    f.command(PlaybackState::Stopped);
    REQUIRE(f.audio->state() == PlaybackState::Paused);
    REQUIRE(f.playback->seeking());

    CHECK(f.playback->previous() == CommandStatus::Ok);
    CHECK(f.playback->switching());
    CHECK_FALSE(f.playback->seeking());
    f.finish();
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.position() == 0us);
}

TEST_CASE("a song that stops by itself during a seek stops at once", "[playback][song][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    f.calls.clear();
    f.playback->stop_song();
    CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
    CHECK(f.state_when_done == PlaybackState::Stopped);
    CHECK_FALSE(f.playback->seeking());

    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Stopped);

    f.finish();
    CHECK_FALSE(f.called("seeked"));
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.playback->state() == PlaybackState::Stopped);
}

TEST_CASE("a song that stops by itself during a switch changes nothing", "[playback][song]") {
    SongFixture f({song(1), song(2)});
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.calls.clear();
    f.playback->stop_song();
    CHECK(f.calls.empty());
    CHECK(f.playback->state() == PlaybackState::Playing);
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("a song that stops by itself after a stop during a seek changes nothing",
          "[playback][song][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    f.command(PlaybackState::Stopped);
    f.calls.clear();
    f.playback->stop_song();
    CHECK(f.calls.empty());
    CHECK(f.playback->seeking());
    f.finish();
    CHECK(f.state_when_done == PlaybackState::Stopped);
}

TEST_CASE("append adds to the queue and leaves what plays", "[playback][queue]") {
    Fixture f;
    const std::vector<QueueItem> more{tone(), song(1)};
    CHECK(f.playback->append(more) == CommandStatus::Ok);
    CHECK(f.playback->queue().size() == 3);
    CHECK(f.playback->queue().has_next());
    CHECK_FALSE(f.playback->switching());
    CHECK(f.calls.empty());

    const std::vector<QueueItem> too_many(am::common::kMaxQueueItems, tone());
    CHECK(f.playback->append(too_many) == CommandStatus::Failed);
    CHECK(f.playback->queue().size() == 3);
}

TEST_CASE("a song is asked for once its switch is done", "[playback][song]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
    REQUIRE(f.playback->load(song(1440833098)) == CommandStatus::Ok);
    CHECK(f.songs_requested.empty());
    f.calls.clear();
    f.playback->tick();
    CHECK(f.calls == std::vector<std::string>{"show_page", "request_song", "switched"});
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{1440833098, false}});
    CHECK(f.loads_requested == std::vector<std::uint64_t>{1});
    CHECK(f.playback->song_id() == 1440833098);
    CHECK(f.playback->song_load() == 1);
    CHECK(f.playback->length() == 0us);
    CHECK(f.audio->length_frames() == 0);

    REQUIRE(f.playback->judge(track_of(1440833098, f.playback->song_load())) ==
            PageVerdict::TakeTrack);
    f.playback->take_song(track_of(1440833098).track);
    CHECK(f.playback->length() == 200s);
    CHECK(f.audio->length_frames() == frames_in(200s, kRate));
    CHECK(f.playback->media_track().title == "Song 1440833098");
    CHECK(f.playback->current_track().duration_micros == 200'000'000);
}

TEST_CASE("what the page says, and what playback does about it", "[playback][page]") {
    SongFixture f({song(1), song(2)});

    const std::uint64_t first = f.playback->song_load();
    REQUIRE(first != 0);

    SECTION("an am:track for the amLoad that plays is taken, any other isn't") {
        CHECK(f.playback->judge(track_of(1, first)) == PageVerdict::TakeTrack);
        CHECK(f.playback->judge(track_of(2, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(1, first + 1)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(1, 0)) == PageVerdict::Ignore);
    }
    SECTION("ready and state are the page's own business, and the sign-in isn't playback's") {
        CHECK(f.playback->judge(event_of(PageEventKind::Ready)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(event_of(PageEventKind::State)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(event_of(PageEventKind::SignIn)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(event_of(PageEventKind::SignInPage)) == PageVerdict::Ignore);
    }

    SECTION("am:ended for the amLoad that plays plays the next one, even before am:track") {
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::PlayNext);
        f.playback->take_song(track_of(1).track);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::PlayNext);
        CHECK(f.playback->judge(ended_of(0)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first + 1)) == PageVerdict::Ignore);
    }
    SECTION("a song that isn't there or can't play here is skipped") {
        CHECK(f.playback->judge(error_of(PageError::NotFound, first)) == PageVerdict::Skip);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, first)) == PageVerdict::Skip);
    }
    SECTION("the other errors stop") {
        for (const PageError error : {PageError::License, PageError::SignIn, PageError::Other}) {
            CHECK(f.playback->judge(error_of(error, first)) == PageVerdict::Stop);
        }
    }
    SECTION("an error arriving mid-switch is the old song's") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Token, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(1, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(2, first + 1)) == PageVerdict::Ignore);
        f.playback->tick();
        CHECK(f.playback->judge(track_of(2, first + 1)) == PageVerdict::TakeTrack);
    }
    SECTION("an error or an end for another amLoad, or for none, is ignored (#139)") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.playback->song_id() == 2);
        const std::uint64_t second = f.playback->song_load();
        CHECK(second != first);
        CHECK(f.loads_requested == std::vector<std::uint64_t>{second});
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotFound, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Token, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Token, 0)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Other, 0)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, second)) == PageVerdict::Skip);
        CHECK(f.playback->judge(error_of(PageError::Token, second)) == PageVerdict::Retry);
        CHECK(f.playback->judge(ended_of(second)) == PageVerdict::PlayNext);
    }
    SECTION("nothing the page says stops the tone") {
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->judge(error_of(PageError::Other, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(1, first)) == PageVerdict::Ignore);
    }
}

TEST_CASE("the page's late word on an earlier load of the same song is ignored",
          "[playback][page]") {
    SECTION("the same song twice in a row in the queue") {
        SongFixture f({song(5), song(5)});
        const std::uint64_t first = f.playback->song_load();
        f.playback->take_song(track_of(5).track);
        REQUIRE(f.playback->judge(ended_of(first)) == PageVerdict::PlayNext);
        f.playback->next_or_stop();
        f.playback->tick();
        REQUIRE(f.playback->song_id() == 5);
        REQUIRE(f.playback->queue().index() == 1);
        const std::uint64_t second = f.playback->song_load();
        CHECK(second != first);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Token, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, second)) == PageVerdict::Skip);
        CHECK(f.playback->judge(ended_of(second)) == PageVerdict::PlayNext);
        CHECK(f.playback->judge(track_of(5, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(5, second)) == PageVerdict::TakeTrack);
    }
    SECTION("Play after a song stopped by itself") {
        SongFixture f({song(7)});
        const std::uint64_t first = f.playback->song_load();
        f.playback->stop_song();
        f.command(PlaybackState::Playing);
        REQUIRE(f.loads_requested.size() == 1);
        const std::uint64_t again = f.loads_requested.back();
        CHECK(again != first);
        CHECK(f.playback->song_load() == again);
        CHECK(f.playback->judge(error_of(PageError::Network, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Network, again)) == PageVerdict::Retry);
        CHECK(f.playback->judge(track_of(7, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(7, again)) == PageVerdict::TakeTrack);
    }
    SECTION("a sign-in that loads the song again in full") {
        SongFixture f({song(7)});
        const std::uint64_t first = f.playback->song_load();
        PageEvent preview = track_of(7);
        preview.track.preview = true;
        f.playback->take_song(preview.track);
        REQUIRE(f.playback->on_signed_in() == CommandStatus::Ok);
        f.playback->tick();
        const std::uint64_t full = f.playback->song_load();
        CHECK(f.loads_requested == std::vector<std::uint64_t>{full});
        CHECK(full != first);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::License, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::License, full)) == PageVerdict::Stop);
        PageEvent late = track_of(7, first);
        late.track.preview = true;
        late.track.duration = 30s;
        CHECK(f.playback->judge(late) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(7, full)) == PageVerdict::TakeTrack);
    }
}

TEST_CASE("a song that ends plays the next one, and the last one stops", "[playback][song]") {
    SongFixture f({song(1), song(2)});
    f.playback->next_or_stop();
    CHECK(f.playback->switching());
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.audio->state() == PlaybackState::Playing);

    f.calls.clear();
    f.playback->next_or_stop();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
    CHECK(f.playback->queue().index() == 1);

    f.calls.clear();
    f.playback->stop_song();
    CHECK(f.calls.empty());
}

TEST_CASE("a song held at its end moves on after the grace without am:ended (#179)",
          "[playback][song][ended]") {
    SongFixture f({song(1), song(2)}, 0, true);
    const std::uint64_t first = f.playback->song_load();
    f.playback->take_song(track_of(1, first).track);
    f.move_to(200s);
    REQUIRE(f.audio->state() == PlaybackState::Playing);

    f.playback->tick();
    f.advance(kEndOfSongGrace - 1ms);
    f.playback->tick();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->song_id() == 1);

    f.advance(1ms);
    f.playback->tick();
    CHECK(f.playback->switching());
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.playback->queue().index() == 1);

    SECTION("a late am:ended for the song it left is ignored") {
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
    }
    SECTION("the new song doesn't count the old one's wait") {
        f.advance(10s);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->queue().index() == 1);
    }
}

TEST_CASE("a song held at its end on the last item stops after the grace (#179)",
          "[playback][song][ended]") {
    SongFixture f({song(1)}, 0, true);
    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.move_to(200s);
    f.playback->tick();
    f.advance(kEndOfSongGrace);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.called("stopped_itself"));
    CHECK(f.playback->queue().index() == 0);

    CHECK(f.playback->judge(ended_of(f.playback->song_load())) == PageVerdict::Ignore);
    f.calls.clear();
    f.advance(10s);
    f.playback->tick();
    CHECK(f.calls.empty());
}

TEST_CASE("a song held at its end follows the repeat mode after the grace (#401)",
          "[playback][song][ended][repeat]") {
    auto wait_at_end = [](SongFixture& f) {
        f.playback->take_song(track_of(f.playback->song_id(), f.playback->song_load()).track);
        f.move_to(200s);
        f.playback->tick();
        f.advance(kEndOfSongGrace);
        f.playback->tick();
        f.playback->tick();
    };
    SECTION("One plays the song again, under a new load") {
        SongFixture f({song(1), song(2)}, 0, true);
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        const std::uint64_t before = f.playback->song_load();
        wait_at_end(f);
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->song_load() == before + 1);
        CHECK(f.playback->queue().index() == 0);
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.playback->judge(ended_of(before)) == PageVerdict::Ignore);
    }
    SECTION("All goes from the last song to the first") {
        SongFixture f({song(1), song(2)}, 1, true);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        wait_at_end(f);
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->queue().index() == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Off stops after the last song") {
        SongFixture f({song(1), song(2)}, 1, true);
        wait_at_end(f);
        CHECK(f.playback->song_id() == 2);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.called("stopped_itself"));
    }
}

TEST_CASE("an am:ended inside the grace is the only advance (#179)", "[playback][song][ended]") {
    SongFixture f({song(1), song(2), song(3)}, 0, true);
    const std::uint64_t first = f.playback->song_load();
    f.playback->take_song(track_of(1, first).track);
    f.move_to(200s);
    f.playback->tick();
    f.advance(kEndOfSongGrace - 1ms);
    f.playback->tick();

    REQUIRE(f.playback->judge(ended_of(first)) == PageVerdict::PlayNext);
    f.playback->next_or_stop();
    f.playback->tick();
    REQUIRE(f.playback->song_id() == 2);

    f.advance(10s);
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->queue().index() == 1);
}

TEST_CASE("a pause or a seek during the grace starts it over (#179)", "[playback][song][ended]") {
    SongFixture f({song(1), song(2)}, 0, true);
    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.move_to(200s);
    f.playback->tick();
    f.advance(kEndOfSongGrace - 1ms);

    SECTION("a pause") {
        f.command(PlaybackState::Paused);
        f.advance(10s);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK(f.playback->song_id() == 1);
        CHECK_FALSE(f.playback->switching());

        f.command(PlaybackState::Playing);
        f.playback->tick();
        f.advance(kEndOfSongGrace - 1ms);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
        f.advance(1ms);
        f.playback->tick();
        CHECK(f.playback->switching());
    }
    SECTION("a seek") {
        REQUIRE(f.playback->seek(100s) == CommandStatus::Ok);
        f.playback->tick();
        f.move_to(100s);
        f.advance(10s);
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK_FALSE(f.playback->switching());
    }
    SECTION("a switch to another song") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.advance(10s);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->queue().index() == 1);
        CHECK_FALSE(f.playback->switching());
    }
}

TEST_CASE("a song stuck just before its end moves on after the grace (#810)",
          "[playback][song][ended]") {
    SongFixture f({song(1), song(2)}, 0, true);
    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.move_to(199'700ms);
    f.playback->tick();

    SECTION("when the position stands still") {
        f.advance(kEndOfSongGrace - 1ms);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
        f.advance(1ms);
        f.playback->tick();
        CHECK(f.playback->switching());
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
    }
    SECTION("counted from when the position last moved") {
        f.advance(kEndOfSongGrace - 1ms);
        f.move_to(199'800ms); // a late last part
        f.playback->tick();
        f.advance(kEndOfSongGrace - 1ms);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
        f.advance(1ms);
        f.playback->tick();
        CHECK(f.playback->switching());
    }
    SECTION("but not while it's paused there") {
        f.command(PlaybackState::Paused);
        f.playback->tick();
        f.advance(10s);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK_FALSE(f.playback->switching());

        f.command(PlaybackState::Playing);
        f.playback->tick();
        f.advance(kEndOfSongGrace - 1ms);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
    }
    SECTION("and a seek there gets the whole grace") {
        f.advance(kEndOfSongGrace - 1ms);
        REQUIRE(f.playback->seek(199'600ms) == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE_FALSE(f.playback->seeking());
        f.advance(kEndOfSongGrace - 1ms);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
        f.advance(1ms);
        f.playback->tick();
        CHECK(f.playback->switching());
    }
    SECTION("a very short song at position 0 doesn't time out before playing") {
        SongFixture short_song({song(1), song(2)}, 0, true);
        PageTrack brief = track_of(1, short_song.playback->song_load()).track;
        brief.duration = 300ms;
        short_song.playback->take_song(brief);
        short_song.playback->tick();
        short_song.advance(10s);
        short_song.playback->tick();
        CHECK_FALSE(short_song.playback->switching());

        short_song.move_to(250ms);
        short_song.playback->tick();
        short_song.advance(kEndOfSongGrace);
        short_song.playback->tick();
        CHECK(short_song.playback->switching());
    }
}

TEST_CASE("a song that isn't at its end, or isn't known yet, never times out (#179)",
          "[playback][song][ended]") {
    SongFixture f({song(1), song(2)}, 0, true);

    f.advance(10s);
    f.playback->tick();
    f.advance(10s);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);

    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.move_to(199s);
    f.playback->tick();
    f.advance(10s);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);
    CHECK_FALSE(f.playback->switching());
}

TEST_CASE("a next song that can't start stops instead", "[playback][song]") {
    SongFixture f({song(1), song(2)});
    f.page_answer = CommandStatus::Failed;
    f.playback->next_or_stop();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.called("stopped_itself"));
    CHECK(f.playback->queue().index() == 0);
}

TEST_CASE("after a song stopped by itself, what comes next plays", "[playback][song]") {
    SongFixture f({song(1), song(2), song(3)});
    f.playback->stop_song();
    REQUIRE(f.audio->state() == PlaybackState::Stopped);

    SECTION("Next") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous loads it again rather than seeking") {
        f.playback->take_song(track_of(1).track);
        REQUIRE(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a pause during the switch is still a pause") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.command(PlaybackState::Paused);
        CHECK(f.playback->state() == PlaybackState::Paused);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Paused);
    }
    SECTION("its am:ended landing during the switch doesn't skip the next one") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->judge(ended_of(f.playback->song_load())) == PageVerdict::Ignore);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a stop by hand isn't by itself") {
        f.command(PlaybackState::Playing);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("nor is a stop by hand after a pause (#431)") {
        f.command(PlaybackState::Paused);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("nor is a stop by hand after a seek, which leaves it paused (#431)") {
        f.playback->take_song(track_of(1).track);
        REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.playback->state() == PlaybackState::Paused);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

TEST_CASE("Play after a song stopped by itself asks the page for it again", "[playback][song]") {
    SongFixture f({song(7)});
    f.playback->stop_song();
    f.move_to(12s);

    SECTION("at once") {
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
        f.command(PlaybackState::Paused);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested.size() == 1);
    }
    SECTION("after a pause, which doesn't forget the song is gone") {
        f.command(PlaybackState::Paused);
        CHECK(f.songs_requested.empty());
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    }
    SECTION("a song stopped by hand just plays") {
        f.command(PlaybackState::Playing);
        f.songs_requested.clear();
        f.command(PlaybackState::Stopped);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested.empty());
    }
}

TEST_CASE("Play during a seek after a song stopped by itself starts it from 0",
          "[playback][song][seek]") {
    SongFixture f({song(7)});
    f.playback->take_song(track_of(7).track);
    f.move_to(12s);
    f.playback->stop_song();
    REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
    f.calls.clear();

    SECTION("Play") {
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK_FALSE(f.playback->seeking());
        CHECK(f.audio->state() == PlaybackState::Playing);
        f.playback->tick();
        CHECK_FALSE(f.called("seeked"));
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
    SECTION("a pause leaves the seek alone, and Play after it still starts from 0") {
        f.command(PlaybackState::Paused);
        CHECK(f.playback->seeking());
        f.playback->tick();
        CHECK(f.called("seeked"));
        CHECK(f.position() == 60s);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
    }
}

TEST_CASE("a sign-in loads a preview again in full, from the start", "[playback][song][sign-in]") {
    SongFixture f({song(7), song(8)});
    PageEvent preview = track_of(7);
    preview.track.preview = true;
    f.playback->take_song(preview.track);
    REQUIRE(f.playback->length() == 30s);

    SECTION("playing") {
        f.move_to(12s);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        CHECK(f.calls == std::vector<std::string>{"prepare_page", "drop_page_events",
                                                  "sync_outputs", "tick_soon"});
        f.calls.clear();
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"show_page", "request_song", "switched"});
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
        CHECK(f.playback->song_id() == 7);
        CHECK(f.playback->queue().index() == 0);
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.playback->length() == 0us);
        REQUIRE(f.playback->judge(track_of(7, f.playback->song_load())) == PageVerdict::TakeTrack);
        f.playback->take_song(track_of(7).track);
        CHECK(f.playback->length() == 200s);
    }
    SECTION("paused stays paused") {
        f.command(PlaybackState::Paused);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
        CHECK(f.audio->state() == PlaybackState::Paused);
    }
    SECTION("stopped by hand stays stopped") {
        f.command(PlaybackState::Stopped);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("a sign-out leaves a preview alone") {
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK_FALSE(f.playback->switching());
        CHECK(f.calls.empty());
    }
    SECTION("during a seek the seek is dropped") {
        REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK_FALSE(f.playback->seeking());
        f.playback->tick();
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
}

TEST_CASE("a sign-out stops a full catalog song instead of playing on (#263)",
          "[playback][song][sign-in]") {
    SECTION("playing") {
        SongFixture f({song(7), song(8)});
        const std::uint64_t load = f.playback->song_load();
        f.playback->take_song(track_of(7).track);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.calls.empty());

        f.move_to(95s);
        CHECK(f.playback->on_signed_out());
        CHECK_FALSE(f.playback->switching());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.state_when_done == PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->state() == PlaybackState::Stopped);
        CHECK(f.playback->source() == TrackSource::Catalog);
        CHECK(f.playback->queue().size() == 2);
        CHECK(f.playback->queue().index() == 0);
        CHECK(f.songs_requested.empty());

        CHECK(f.playback->judge(track_of(7, load)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(load)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, load)) == PageVerdict::Ignore);

        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.playback->length() == 0us);
        CHECK(f.playback->seek(60s) == CommandStatus::NotSupported);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.playback->switching());
    }
    SECTION("paused") {
        SongFixture f({song(7)});
        f.playback->take_song(track_of(7).track);
        f.move_to(95s);
        f.command(PlaybackState::Paused);
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK_FALSE(f.playback->switching());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.state_when_done == PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->state() == PlaybackState::Stopped);

        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
    }
    SECTION("stopped by hand still forces reload on Play without promoting next switch") {
        SongFixture f({song(7), song(8)});
        f.playback->take_song(track_of(7).track);
        f.command(PlaybackState::Stopped);
        f.calls.clear();

        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.calls.empty());
        CHECK(f.audio->state() == PlaybackState::Stopped);

        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 8);
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("stopped by hand forces reload on Play") {
        SongFixture f({song(7)});
        f.playback->take_song(track_of(7).track);
        f.command(PlaybackState::Stopped);
        f.calls.clear();

        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.calls.empty());
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
    }
    SECTION("seeking while playing drops the seek and stops at once") {
        Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = true});
        REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
        f.finish();
        f.playback->take_song(track_of(7).track);
        REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK_FALSE(f.playback->seeking());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->state() == PlaybackState::Stopped);
        f.finish();
        CHECK_FALSE(f.called("seeked"));
    }
    SECTION("seeking while paused drops the seek and stops at once") {
        Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = true});
        REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
        f.finish();
        f.playback->take_song(track_of(7).track);
        f.command(PlaybackState::Paused);
        f.fade_out();
        REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK_FALSE(f.playback->seeking());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        f.finish();
        CHECK_FALSE(f.called("seeked"));
    }
    SECTION("seek ending in Stopped is also dropped on sign-out") {
        Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = true});
        REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
        f.finish();
        f.playback->take_song(track_of(7).track);
        REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->seeking());
        REQUIRE(f.audio->state() == PlaybackState::Paused);
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK_FALSE(f.playback->seeking());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        f.finish();
        CHECK_FALSE(f.called("seeked"));
    }
    SECTION("not yet known (before am:track) stops playback") {
        SongFixture f({song(7), song(8)});
        const std::uint64_t load = f.playback->song_load();
        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->judge(track_of(7, load)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(load)) == PageVerdict::Ignore);
    }
    SECTION("replayed song after preview stop is stopped on sign-out before am:track") {
        SongFixture f({song(7)});
        PageEvent preview = track_of(7);
        preview.track.preview = true;
        f.playback->take_song(preview.track);
        f.playback->stop_song();
        REQUIRE(f.playback->on_signed_in() == CommandStatus::Ok);
        f.command(PlaybackState::Playing);
        REQUIRE(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("signing back in after sign-out stays stopped until Play") {
        SongFixture f({song(7)});
        f.playback->take_song(track_of(7).track);
        REQUIRE(f.playback->on_signed_out());
        f.calls.clear();
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.calls.empty());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    }
}

TEST_CASE("a sign-out during a switch stops a catalog song and leaves test sources alone (#263)",
          "[playback][song][sign-in]") {
    SECTION("switching to another catalog song finishes stopped without requesting it") {
        SongFixture f({song(7), song(8), song(9)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.calls.clear();
        CHECK(f.playback->on_signed_out());
        CHECK(f.calls.empty());
        CHECK(f.playback->state() == PlaybackState::Stopped);
        f.playback->tick();
        CHECK(f.playback->song_id() == 8);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->state() == PlaybackState::Stopped);
        CHECK(f.songs_requested.empty());
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, f.playback->song_load())) ==
              PageVerdict::Ignore);

        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{8, true}});
    }
    SECTION("Play during a switch after sign-out still requests and plays the song") {
        SongFixture f({song(7), song(8)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
        CHECK(f.playback->set_state(PlaybackState::Playing));
        f.playback->tick();
        CHECK(f.playback->song_id() == 8);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{8, false}});
    }
    SECTION("Next before the stopped switch is done plays, as it does after it (#430)") {
        SongFixture f({song(7), song(8), song(9)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->state() == PlaybackState::Playing);
        f.playback->tick();
        CHECK(f.playback->song_id() == 9);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{9, false}});
    }
    SECTION("a Stop by hand after the sign-out's still carries over to Next") {
        SongFixture f({song(7), song(8), song(9)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
        f.command(PlaybackState::Playing);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("switching to a catalog song already heading to Stopped is a no-op") {
        SongFixture f({song(7), song(8)});
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK_FALSE(f.playback->on_signed_out());
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("switching from tone to a catalog song finishes stopped") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
        f.playback->tick();
        CHECK(f.playback->source() == TrackSource::Catalog);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.songs_requested.empty());
    }
    SECTION("switching from a catalog song to tone keeps playing") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        CHECK_FALSE(f.playback->on_signed_out());
        f.playback->tick();
        CHECK(f.playback->source() == TrackSource::Tone);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
}

TEST_CASE("a song not yet known loads again after a sign-in", "[playback][song][sign-in]") {
    SongFixture f({song(7)});
    CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
}

TEST_CASE("a sign-in or sign-out leaves non-catalog sources alone", "[playback][song][sign-in]") {
    SECTION("the tone") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.calls.empty());

        f.command(PlaybackState::Paused);
        f.calls.clear();
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK(f.calls.empty());
    }
    SECTION("nothing loaded") {
        Fixture f(PlaybackSetup{.first = TrackSource::None,
                                .tone_length = 0s,
                                .has_output = false,
                                .state = PlaybackState::Stopped});
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.playback->source() == TrackSource::None);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.calls.empty());
    }
    SECTION("a switch on its way to a song asks for it after the sign-in anyway") {
        SongFixture f({song(7), song(8)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.calls.clear();
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.calls.empty());
        f.playback->tick();
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{8, false}});
    }
    SECTION("a song that stopped by itself is asked for again on Play anyway") {
        SongFixture f({song(7)});
        PageEvent preview = track_of(7);
        preview.track.preview = true;
        f.playback->take_song(preview.track);
        f.playback->stop_song();
        f.calls.clear();
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.calls.empty());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    }
}

namespace {

bool page_writes(AudioPath& audio, float level) {
    std::vector<float> packet(AudioPath::kPacketFrames, level);
    const float* channels[] = {packet.data(), packet.data()};
    return audio.write_planar(channels, packet.size()) > 0;
}

} // namespace

TEST_CASE("after a switch from a song that played, the page waits for silence",
          "[playback][switch]") {
    SECTION("Next") {
        SongFixture f({song(1), song(2)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.audio->state() == PlaybackState::Playing);
        CHECK_FALSE(page_writes(*f.audio, 0.5f));
        CHECK(page_writes(*f.audio, 0.0f));
        CHECK(page_writes(*f.audio, 0.5f));
    }
    SECTION("a second Next during the switch") {
        SongFixture f({song(1), song(2), song(3)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.playback->song_id() == 3);
        CHECK_FALSE(page_writes(*f.audio, 0.5f));
    }
}

TEST_CASE("after a switch from what wasn't sending, the page is let in at once",
          "[playback][switch]") {
    SECTION("from a paused song") {
        SongFixture f({song(1), song(2)});
        f.command(PlaybackState::Paused);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        f.command(PlaybackState::Playing);
        CHECK(page_writes(*f.audio, 0.5f));
    }
    SECTION("from the tone") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.audio->state() == PlaybackState::Playing);
        CHECK(page_writes(*f.audio, 0.5f));
    }
}

namespace {
using Ids = std::vector<std::uint64_t>;
} // namespace

TEST_CASE("next_song_id is the song after the one playing, if the next item is one",
          "[playback][queue][song]") {
    SECTION("a song next") {
        SongFixture f({song(1), song(2), tone()});
        CHECK(f.playback->next_song_id() == 2);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->next_song_id() == 0);
    }
    SECTION("the tone next") {
        SongFixture f({song(1), tone()});
        CHECK(f.playback->next_song_id() == 0);
    }
    SECTION("the last item") {
        SongFixture f({song(1), song(2)}, 1);
        CHECK(f.playback->next_song_id() == 0);
    }
    SECTION("a song added after the last one") {
        SongFixture f({song(1)});
        CHECK(f.playback->next_song_id() == 0);
        const std::vector<QueueItem> more{song(3)};
        REQUIRE(f.playback->append(more) == CommandStatus::Ok);
        CHECK(f.playback->next_song_id() == 3);
    }
    SECTION("the same song twice in a row") {
        SongFixture f({song(5), song(5)});
        CHECK(f.playback->next_song_id() == 5);
    }
    SECTION("none with Repeat One: this song comes again") {
        SongFixture f({song(1), song(2)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        CHECK(f.playback->next_song_id() == 0);
        CHECK(f.next_songs == Ids{0}); // or MusicKit goes on into song 2
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->next_song_id() == 0);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        CHECK(f.playback->next_song_id() == 2);
        CHECK(f.next_songs == Ids{0, 2});
        REQUIRE(f.playback->set_repeat(RepeatMode::Off));
        CHECK(f.next_songs == Ids{0, 2});
    }
}

namespace {

std::vector<std::uint64_t> ids(const Playback& playback) {
    std::vector<std::uint64_t> all;
    for (const QueueItem& item : playback.queue().items()) {
        all.push_back(item.catalog_id);
    }
    return all;
}

std::uint32_t revision(const Fixture& f) { return f.playback->queue().revision(); }

} // namespace

TEST_CASE("an edit around the song that plays leaves it playing", "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)}, 1);
    const std::vector<QueueItem> more{song(7)};
    CHECK(f.playback->play_next(more) == CommandStatus::Ok);
    CHECK(ids(*f.playback) == Ids{1, 2, 7, 3});
    CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.playback->move_item(0, 2, revision(f)) == CommandStatus::Ok);
    CHECK(ids(*f.playback) == Ids{7, 3, 2});
    CHECK(f.playback->current_track().queue_index == 2);
    CHECK(f.playback->song_id() == 2);
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.songs_requested.empty());
}

TEST_CASE("an edit that's refused changes nothing", "[playback][queue][edit]") {
    SongFixture f({song(1), song(2)});
    const std::uint32_t now = revision(f);
    CHECK(f.playback->remove(0, now - 1) == CommandStatus::Failed);
    CHECK(f.playback->remove(2, now - 1) == CommandStatus::Failed);
    CHECK(f.playback->remove(2, now) == CommandStatus::BadRequest);
    CHECK(f.playback->move_item(0, 1, now - 1) == CommandStatus::Failed);
    CHECK(f.playback->move_item(0, 2, now) == CommandStatus::BadRequest);
    CHECK(f.playback->play_from_queue(1, now - 1) == CommandStatus::Failed);
    CHECK(f.playback->play_from_queue(2, now) == CommandStatus::BadRequest);
    const std::vector<QueueItem> many(am::common::kMaxQueueItems - 1, song(7));
    CHECK(f.playback->play_next(many) == CommandStatus::Failed);
    CHECK(ids(*f.playback) == Ids{1, 2});
    CHECK(revision(f) == now);
    CHECK(f.calls.empty());
    CHECK_FALSE(f.playback->switching());
}

TEST_CASE("play next with nothing loaded plays, as append does", "[playback][queue][edit]") {
    Fixture f({.first = TrackSource::None, .has_output = false, .state = PlaybackState::Stopped});
    const std::vector<QueueItem> items{song(1), song(2)};
    CHECK(f.playback->play_next(items) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);
    CHECK(f.playback->state() == PlaybackState::Playing);
}

TEST_CASE("removing the song that plays goes to the next one in its play state",
          "[playback][queue][edit]") {
    for (const PlaybackState state :
         {PlaybackState::Playing, PlaybackState::Paused, PlaybackState::Stopped}) {
        SongFixture f({song(1), song(2), song(3)}, 1);
        f.command(state);
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        CHECK(f.playback->switching());
        CHECK(f.playback->state() == state);
        // Until the switch is done, what plays isn't in the queue.
        CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
        f.playback->tick();
        CHECK(f.playback->song_id() == 3);
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.playback->state() == state);
    }
}

TEST_CASE("removing the song that stopped by itself doesn't start the next one",
          "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)}, 1);
    SECTION("the page couldn't play it") { f.playback->stop_song(); }
    SECTION("the user signed out") { CHECK(f.playback->on_signed_out()); }
    SECTION("the user signed out on the way to it") {
        CHECK(f.playback->play_from_queue(1, revision(f)) == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
    }
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    // Another one before the switch is done, too.
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    // Nor does a sign-in, and the page has no song that could fail and skip.
    CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.songs_requested.empty());
    // Asking for a song still plays it: nobody had asked for that Stop.
    CHECK(f.playback->play_from_queue(0, revision(f)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("removing the last song while it plays stops on the new last one",
          "[playback][queue][edit]") {
    SongFixture f({song(1), song(2)}, 1);
    CHECK(f.playback->set_repeat(RepeatMode::All)); // whatever the repeat mode
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    f.command(PlaybackState::Playing);
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{1, false}});
}

TEST_CASE("what's loaded after removing the last song while it played plays (#663)",
          "[playback][queue][edit]") {
    SongFixture f({song(1), song(2)}, 1);
    SECTION("while it plays") {}
    SECTION("while it's paused") { f.command(PlaybackState::Paused); }
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Stopped);
    SECTION("at once") {}
    SECTION("after a sign-in, which doesn't start it itself") {
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    CHECK(f.playback->load(song(3)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->song_id() == 3);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("what's loaded after removing the last song of a stopped queue stays stopped",
          "[playback][queue][edit]") {
    SongFixture f({song(1), song(2)}, 1);
    SECTION("stopped before") { f.command(PlaybackState::Stopped); }
    SECTION("played and stopped after") {
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        f.playback->tick();
        f.command(PlaybackState::Playing);
        f.command(PlaybackState::Stopped);
    }
    if (f.playback->queue().size() == 2) {
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        f.playback->tick();
    }
    CHECK(f.playback->load(song(3)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Stopped);
}

TEST_CASE("clearing the queue leaves the song that plays as it was (#677)",
          "[playback][queue][edit]") {
    for (const PlaybackState state :
         {PlaybackState::Playing, PlaybackState::Paused, PlaybackState::Stopped}) {
        SongFixture f({song(1), song(2), song(3)}, 1);
        f.command(state);
        const auto asked = f.songs_requested;
        f.playback->clear_queue();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.playback->state() == state);
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.playback->queue().size() == 1);
        CHECK(f.playback->next_song_id() == 0); // the page must not play on into song 3
        CHECK(f.songs_requested == asked);
    }
}

TEST_CASE("clearing the queue on the way to a song leaves that one (#677)",
          "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)}, 0);
    CHECK(f.playback->play_from_queue(2, revision(f)) == CommandStatus::Ok);
    f.playback->clear_queue();
    CHECK(f.playback->switching());
    CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
    f.playback->tick();
    CHECK(f.playback->song_id() == 3);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.playback->queue().size() == 1);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("removing the only song leaves nothing loaded", "[playback][queue][edit]") {
    SongFixture f({song(1)});
    CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK_FALSE(f.playback->set_state(PlaybackState::Playing)); // nothing to play

    SECTION("and stays that way") {
        f.playback->tick();
        CHECK(f.playback->source() == TrackSource::None);
        CHECK(f.called("switched"));
        const auto track = f.playback->current_track();
        CHECK(track.source == TrackSource::None);
        CHECK(track.queue_index == am::common::kNoQueueIndex);
        CHECK(track.duration_micros == 0);
        CHECK(f.playback->queue().empty());
        CHECK_FALSE(f.playback->set_state(PlaybackState::Playing));
        CHECK(f.playback->next() == CommandStatus::Failed);
        CHECK(f.playback->previous() == CommandStatus::Failed);
        CHECK(f.playback->seek(1s) == CommandStatus::NotSupported);
        CHECK(f.playback->remove(0, revision(f)) == CommandStatus::BadRequest);
        CHECK(f.playback->play_from_queue(0, revision(f)) == CommandStatus::BadRequest);
    }
    SECTION("until something is loaded, which plays as at start") {
        f.playback->tick();
        CHECK(f.playback->load(song(2)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
    SECTION("or added before the switch is done") {
        const std::vector<QueueItem> items{song(2)};
        CHECK(f.playback->append(items) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
}

TEST_CASE("a browser that won't start keeps the song from being removed",
          "[playback][queue][edit]") {
    Fixture f({.first = TrackSource::Tone, .has_output = false});
    const std::vector<QueueItem> more{song(1)};
    CHECK(f.playback->append(more) == CommandStatus::Ok);
    f.page_answer = CommandStatus::Failed;
    const std::uint32_t now = revision(f);
    CHECK(f.playback->remove(0, now) == CommandStatus::Failed);
    CHECK(f.playback->play_from_queue(1, now) == CommandStatus::Failed);
    CHECK(f.playback->queue().size() == 2);
    CHECK(f.playback->queue().index() == 0);
    CHECK(revision(f) == now);
    CHECK_FALSE(f.playback->switching());

    CHECK(f.playback->remove(1, now) == CommandStatus::Ok);
    CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok); // to nothing: no browser
}

TEST_CASE("Previous fails when the browser won't start, for a restart too (#664)",
          "[playback][queue]") {
    SongFixture f({song(1), song(2)}, 1);
    f.page_answer = CommandStatus::Failed;
    SECTION("to the song before") {}
    SECTION("to the start of a song whose length is known") {
        f.playback->take_song(track_of(2).track);
        f.move_to(10s);
    }
    const std::uint32_t now = revision(f);
    CHECK(f.playback->press_previous() == CommandStatus::Failed);
    CHECK_FALSE(f.playback->seeking());
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->queue().index() == 1);
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(revision(f) == now);
}

TEST_CASE("an edit during a switch moves where it's going", "[playback][queue][edit][switch]") {
    SongFixture f({song(1), song(2), song(3), song(4)});
    CHECK(f.playback->next() == CommandStatus::Ok); // to song 2

    SECTION("a song before it is removed") {
        CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
        CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->current_track().queue_index == 0);
    }
    SECTION("it's moved itself") {
        CHECK(f.playback->move_item(1, 3, revision(f)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->current_track().queue_index == 3);
    }
    SECTION("it's removed itself, so the switch goes to the one after") {
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 3);
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
    CHECK(f.songs_requested.size() == 1);
}

TEST_CASE("removing the song that plays drops a seek in it", "[playback][queue][edit][seek]") {
    SongFixture f({song(1), song(2)});
    f.playback->take_song(track_of(1).track);
    CHECK(f.playback->seek(30s) == CommandStatus::Ok);
    CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
    CHECK_FALSE(f.playback->seeking());
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.position() == 0us);
    CHECK(f.playback->state() == PlaybackState::Playing);
}

TEST_CASE("removing one song after another loads only the one it ends on",
          "[playback][queue][edit][settle]") {
    SongFixture f({song(1), song(2), song(3), song(4), song(5)}, 0, true);
    for (int i = 0; i < 4; ++i) {
        CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
        f.playback->tick();
        f.advance(50ms);
    }
    f.advance(am::daemon::kSettleTime);
    f.playback->tick();
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{2, false}, {5, false}});
}

TEST_CASE("play_from_queue() plays that item and leaves the queue", "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)});
    const std::uint32_t now = revision(f);
    f.command(PlaybackState::Paused);
    CHECK(f.playback->play_from_queue(2, now) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->song_id() == 3);
    CHECK(f.playback->state() == PlaybackState::Paused);             // carries over, as for Next
    CHECK(f.playback->play_from_queue(2, now) == CommandStatus::Ok); // it starts again
    f.playback->tick();
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{3, false}, {3, false}});
    CHECK(ids(*f.playback) == Ids{1, 2, 3});
    CHECK(revision(f) == now);
}

TEST_CASE("the page hears when another song is next", "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)});
    const std::vector<QueueItem> more{song(7)};
    CHECK(f.playback->play_next(more) == CommandStatus::Ok);
    CHECK(f.next_songs == Ids{7});
    CHECK(f.playback->append(more) == CommandStatus::Ok); // not next: nothing to say
    CHECK(f.playback->remove(3, revision(f)) == CommandStatus::Ok);
    CHECK(f.next_songs == Ids{7});
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    CHECK(f.next_songs == Ids{7, 2});
    CHECK(f.playback->move_item(0, 2, revision(f)) == CommandStatus::Ok); // the last now
    CHECK(f.next_songs == Ids{7, 2, 0});
    CHECK(f.playback->append(more) == CommandStatus::Ok);
    CHECK(f.next_songs == Ids{7, 2, 0, 7});

    // A switch asks for its song with the next one, so there's nothing to add.
    CHECK(f.playback->previous() == CommandStatus::Ok);
    CHECK(f.playback->remove(f.playback->queue().index() + 1, revision(f)) == CommandStatus::Ok);
    CHECK(f.next_songs.size() == 4);
    f.playback->tick();
    CHECK(f.next_songs.size() == 4);
}

TEST_CASE("shuffle keeps the song that plays, and a new queue starts with the chosen one",
          "[playback][queue][shuffle]") {
    std::vector<QueueItem> items;
    Ids original;
    for (std::uint64_t id = 1; id <= 20; ++id) {
        items.push_back(song(id));
        original.push_back(id);
    }
    SongFixture f(items, 4);
    CHECK_FALSE(f.playback->shuffled());
    CHECK_FALSE(f.playback->set_shuffle(false));
    CHECK(f.playback->set_shuffle(true));
    CHECK(f.playback->shuffled());
    CHECK(f.playback->current_track().queue_index == 4);
    CHECK(f.playback->song_id() == 5);
    CHECK_FALSE(f.playback->switching());
    CHECK(ids(*f.playback) != original);
    CHECK(f.playback->next_song_id() == f.playback->queue().at(5).catalog_id);

    CHECK(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    const std::uint64_t playing = f.playback->song_id();
    CHECK(f.playback->set_shuffle(false));
    CHECK(ids(*f.playback) == original);
    CHECK(f.playback->current_track().queue_index == playing - 1);

    CHECK(f.playback->set_shuffle(true));
    const QueueList list = list_of(items, 9);
    CHECK(f.playback->replace(list) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->song_id() == 10);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.playback->shuffled());
    CHECK(f.playback->set_shuffle(false));
    CHECK(f.playback->current_track().queue_index == 9);
}

TEST_CASE("shuffle can be set with nothing loaded", "[playback][queue][shuffle]") {
    Fixture f({.first = TrackSource::None, .has_output = false, .state = PlaybackState::Stopped});
    CHECK(f.playback->set_shuffle(true));
    CHECK(f.playback->shuffled());
    CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
}

namespace {

std::vector<QueueItem> ten_songs() {
    std::vector<QueueItem> items;
    for (std::uint64_t id = 1; id <= 10; ++id) {
        items.push_back(song(id));
    }
    return items;
}

} // namespace

TEST_CASE("a single Next loads its song at once", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 2);
    CHECK_FALSE(f.playback->settling());
}

TEST_CASE("a press after a quiet spell loads at once", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    f.advance(2s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 3);
}

TEST_CASE("ten Next presses in a second load only the song they land on", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    for (int press = 0; press < 9; ++press) {
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->queue().index() == static_cast<std::size_t>(press + 1));
        CHECK(f.playback->current_track().queue_index == static_cast<std::uint32_t>(press + 1));
        f.advance(100ms);
    }
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 2);
    CHECK(f.playback->settling());
    f.playback->tick();
    CHECK(f.songs_requested.size() == 1);

    f.advance(300ms);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 10);
    CHECK(f.playback->song_id() == 10);
    CHECK(f.playback->queue().index() == 9);
    CHECK_FALSE(f.playback->settling());
    f.playback->tick();
    CHECK(f.songs_requested.size() == 2);
    CHECK(f.playback->song_load() == f.loads_requested.back());
    CHECK(f.loads_requested.back() > f.loads_requested.front());
}

TEST_CASE("presses before the first has finished switching send one load", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    for (int press = 0; press < 9; ++press) {
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.advance(50ms);
    }
    f.playback->tick();
    f.advance(300ms);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 10);
}

TEST_CASE("Previous presses settle like Next", "[playback][settle]") {
    SongFixture f(ten_songs(), 9, true);
    f.advance(10s);
    for (int press = 0; press < 5; ++press) {
        REQUIRE(f.playback->press_previous() == CommandStatus::Ok);
        f.playback->tick();
        f.advance(100ms);
    }
    CHECK(f.playback->queue().index() == 4);
    REQUIRE(f.songs_requested.size() == 1);
    f.advance(300ms);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 5);
}

TEST_CASE("fast Next presses that wrap round with repeat on settle too",
          "[playback][settle][repeat]") {
    SongFixture f({song(1), song(2), song(3)}, 1, true);
    REQUIRE(f.playback->set_repeat(RepeatMode::All));
    f.advance(10s);
    for (int press = 0; press < 3; ++press) {
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
        f.advance(100ms);
    }
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 3);
    f.advance(300ms);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 2);
}

TEST_CASE("the old song's events are old news while a load waits to settle", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    const std::uint64_t sent = f.playback->song_load();
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->settling());
    CHECK(f.playback->song_load() != sent);
    CHECK(f.playback->judge(ended_of(sent)) == PageVerdict::Ignore);
    CHECK(f.playback->judge(error_of(PageError::Network, sent)) == PageVerdict::Ignore);
}

TEST_CASE("a song ending, Replace and Load are not settled", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    f.songs_requested.clear();

    f.playback->next_or_stop();
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 3);

    const QueueList list = list_of({song(20), song(21)}, 1);
    REQUIRE(f.playback->replace(list) == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 21);

    REQUIRE(f.playback->load({.catalog_id = 30, .source = TrackSource::Catalog, .reserved = {}}) ==
            CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 3);
    CHECK(f.songs_requested.back().first == 30);
}

TEST_CASE("a Replace while a load waits sends its own at once", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->settling());
    f.songs_requested.clear();
    REQUIRE(f.playback->replace(list_of({song(50)}, 0)) == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 50);
    CHECK_FALSE(f.playback->settling());
    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested.size() == 1);
}

TEST_CASE("a sign-out while a load waits drops it, and Play loads the song once (#432)",
          "[playback][settle][sign-in]") {
    SongFixture f({song(7), song(8), song(9)}, 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->settling());

    SECTION("playing") { REQUIRE(f.playback->on_signed_out()); }
    SECTION("stopped by hand") {
        f.command(PlaybackState::Stopped);
        REQUIRE_FALSE(f.playback->on_signed_out());
    }
    CHECK_FALSE(f.playback->settling());
    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested.empty());

    f.command(PlaybackState::Playing);
    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{9, true}});
    const std::vector<float> page(480, 0.5f);
    const std::array<const float*, 2> planar{page.data(), page.data()};
    CHECK(f.audio->write_planar(planar, page.size()) == page.size());
}

TEST_CASE("presses without a clock load every song", "[playback][settle]") {
    SongFixture f(ten_songs());
    for (int press = 0; press < 3; ++press) {
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
    }
    CHECK(f.songs_requested.size() == 3);
}

TEST_CASE("a network error reloads the page and retries the song once", "[playback][retry]") {
    SongFixture f({song(7), song(8)});
    const std::uint64_t first = f.playback->song_load();
    REQUIRE(f.playback->judge(error_of(PageError::Network, first)) == PageVerdict::Retry);
    f.playback->retry_song();
    CHECK(f.page_reloads == 1);
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 7);
    CHECK(f.calls == std::vector<std::string>{"reload_page", "request_song"});
    const std::uint64_t second = f.playback->song_load();
    CHECK(second != first);
    CHECK(f.playback->judge(error_of(PageError::Network, first)) == PageVerdict::Ignore);
    CHECK(f.playback->judge(error_of(PageError::Network, second)) ==
          PageVerdict::WaitForConnection);
    CHECK(f.page_reloads == 1);
}

TEST_CASE("a refused developer token retries the song once, from where it was",
          "[playback][retry]") {
    SongFixture f({song(7), song(8)});
    f.advance(10s);
    const std::uint64_t first = f.playback->song_load();
    REQUIRE(f.playback->judge(error_of(PageError::Token, first)) == PageVerdict::Retry);
    CHECK_FALSE(f.playback->song_retried());
    f.playback->retry_song();
    CHECK(f.playback->song_retried());
    CHECK(f.page_reloads == 1);
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 7);
    const std::uint64_t second = f.playback->song_load();
    CHECK(f.playback->judge(error_of(PageError::Token, second)) == PageVerdict::Stop);
    f.playback->stop_song();
    f.command(PlaybackState::Playing);
    CHECK_FALSE(f.playback->song_retried());
}

TEST_CASE("each song gets its own retry", "[playback][retry]") {
    SongFixture f({song(7), song(8)});
    f.playback->retry_song();
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->judge(error_of(PageError::Network, f.playback->song_load())) ==
          PageVerdict::Retry);
}

TEST_CASE("other errors are judged as before", "[playback][retry]") {
    SongFixture f({song(7)});
    const std::uint64_t load = f.playback->song_load();
    CHECK(f.playback->judge(error_of(PageError::NotFound, load)) == PageVerdict::Skip);
    CHECK(f.playback->judge(error_of(PageError::NotPlayable, load)) == PageVerdict::Skip);
    CHECK(f.playback->judge(error_of(PageError::License, load)) == PageVerdict::Stop);
    CHECK(f.playback->judge(error_of(PageError::Other, load)) == PageVerdict::Stop);
    CHECK(f.page_reloads == 0);
}

TEST_CASE("after too many requests the song stops, and nothing is asked for until Play (#825)",
          "[playback][retry][problem]") {
    SongFixture f({song(7), song(8)}, 0, true);
    f.songs_requested.clear();
    const std::uint64_t load = f.playback->song_load();
    REQUIRE(f.playback->judge(error_of(PageError::TooManyRequests, load)) == PageVerdict::Stop);
    f.playback->stop_song(am::daemon::problem_of(PageError::TooManyRequests));
    CHECK(f.playback->problem() == PlaybackProblem::ServiceFailed);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    for (int i = 0; i < 10; ++i) {
        f.advance(kPageSilence);
        f.playback->tick();
    }
    CHECK(f.songs_requested.empty());
    CHECK(f.page_reloads == 0);
    CHECK(f.playback->song_id() == 7);
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
}

TEST_CASE("a seek while a load waits to settle is refused and goes nowhere",
          "[playback][settle][seek]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    f.playback->take_song(track_of(f.playback->song_id()).track);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->settling());
    f.calls.clear();

    CHECK(f.playback->seek(60s) == CommandStatus::NotSupported);
    CHECK_FALSE(f.playback->seeking());
    CHECK(f.page_seeks.empty());
    CHECK(f.position() == 0us);

    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested.back().first == 3);
    CHECK(f.page_seeks.empty());
}

TEST_CASE("a retry asks the reloaded page to seek to the current position",
          "[playback][retry][seek]") {
    SongFixture f({song(7), song(8)});
    f.move_to(45s);
    f.playback->retry_song();
    CHECK(f.calls == std::vector<std::string>{"reload_page", "request_song", "seek_page"});
    CHECK(f.page_seeks == std::vector<microseconds>{45s});
    CHECK(f.position() == 45s);
}

TEST_CASE("a retry between two parts of the song seeks to just before the next (#810)",
          "[playback][retry][seek]") {
    SongFixture f({song(7), song(8)});
    f.move_to(40'010ms);
    f.playback->retry_song();
    CHECK(f.page_seeks == std::vector<microseconds>{39'990ms});
}

TEST_CASE("a retry that has to read the keyring first seeks after the load",
          "[playback][retry][seek]") {
    SongFixture f({song(7), song(8)});
    f.move_to(45s);
    f.page_has_token = false;
    f.playback->retry_song();
    CHECK(f.calls == std::vector<std::string>{"reload_page", "request_song"});
    f.playback->page_asked(); // the token has come, and the song was sent with it
    CHECK(f.page_seeks == std::vector<microseconds>{45s});
    f.playback->page_asked();
    CHECK(f.page_seeks.size() == 1);
}

TEST_CASE("a retry at the start of the song doesn't seek", "[playback][retry][seek]") {
    SongFixture f({song(7), song(8)});
    f.playback->retry_song();
    CHECK(f.page_seeks.empty());
}

TEST_CASE("a retry during a seek goes to the seek's target", "[playback][retry][seek]") {
    SongFixture f({song(7), song(8)});
    f.playback->take_song(track_of(7).track);
    f.move_to(10s);
    REQUIRE(f.playback->seek(95s) == CommandStatus::Ok);
    f.page_seeks.clear();
    f.playback->retry_song();
    CHECK(f.page_seeks == std::vector<microseconds>{95s});
}

namespace {

// Song 7 is paused at 0:45, and the daemon closes the page.
struct PageGoneFixture : SongFixture {
    PageGoneFixture() : SongFixture({song(7), song(8), song(9)}) {
        playback->take_song(track_of(7).track);
        move_to(45s);
        command(PlaybackState::Paused);
        playback->page_gone();
        calls.clear();
    }
};

} // namespace

TEST_CASE("Play after the page has gone loads the song once, where it was", "[playback][idle]") {
    PageGoneFixture f;
    CHECK(f.songs_requested.empty());
    f.command(PlaybackState::Playing);
    CHECK(f.calls == std::vector<std::string>{"prepare_page", "request_song", "seek_page"});
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    CHECK(f.page_seeks == std::vector<microseconds>{45s});
    CHECK(f.position() == 45s);

    f.command(PlaybackState::Paused);
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested.size() == 1);
}

TEST_CASE("Play after Stop, with the page gone, loads the song from 0", "[playback][idle]") {
    SongFixture f({song(7)});
    f.move_to(45s);
    f.command(PlaybackState::Stopped);
    f.playback->page_gone();
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    CHECK(f.page_seeks.empty());
    CHECK(f.position() == 0us);
}

TEST_CASE("with the page gone and the token still to be read, the seek comes after the load",
          "[playback][idle]") {
    PageGoneFixture f;
    f.page_has_token = false;
    f.command(PlaybackState::Playing);
    CHECK(f.page_seeks.empty());
    f.playback->page_asked();
    CHECK(f.page_seeks == std::vector<microseconds>{45s});
}

TEST_CASE("a page that can't start again stops the song", "[playback][idle]") {
    PageGoneFixture f;
    f.page_answer = CommandStatus::Failed;
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested.empty());
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.playback->problem() == PlaybackProblem::SongFailed);
    CHECK(f.called("stopped_itself"));

    f.page_answer = CommandStatus::Ok;
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
}

TEST_CASE("Play goes to where a seek went while the page was gone", "[playback][idle]") {
    PageGoneFixture f;
    REQUIRE(f.playback->seek(95s) == CommandStatus::Ok);
    SECTION("once the seek is done") { f.finish(); }
    SECTION("while the seek is under way") {}
    f.page_seeks.clear();
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    CHECK(f.page_seeks == std::vector<microseconds>{95s});
    CHECK(f.position() == 95s);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("Next with the page gone loads the next song once", "[playback][idle]") {
    PageGoneFixture f;
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{8, false}});
}

TEST_CASE("after a sign-in with the page gone, Play still loads the song",
          "[playback][idle][sign-in]") {
    PageGoneFixture f;
    REQUIRE(f.playback->on_signed_in() == CommandStatus::Ok);
    CHECK(f.songs_requested.empty());
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    CHECK(f.page_seeks == std::vector<microseconds>{45s});
}

TEST_CASE("after a sign-out with the page gone, Play loads the song from 0",
          "[playback][idle][sign-in]") {
    PageGoneFixture f;
    CHECK(f.playback->on_signed_out());
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    CHECK(f.page_seeks.empty());
    CHECK(f.position() == 0us);
}

TEST_CASE("a page that has gone isn't taken for a hung one", "[playback][idle]") {
    SongFixture f({song(7)}, 0, true);
    f.command(PlaybackState::Paused); // and the page never answered
    f.playback->page_gone();
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
}

TEST_CASE("20 fast Nexts end on the last song", "[playback][settle]") {
    std::vector<QueueItem> songs;
    for (std::uint64_t id = 1; id <= 21; ++id) {
        songs.push_back(song(id));
    }
    SongFixture f(std::move(songs), 0, true);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    const std::uint64_t early = f.playback->song_load();
    for (int press = 1; press < 20; ++press) {
        f.advance(50ms);
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
    }
    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested ==
          std::vector<std::pair<std::uint64_t, bool>>{{2, false}, {21, false}});

    PageEvent late = track_of(2);
    late.load = early;
    CHECK(f.playback->judge(late) == PageVerdict::Ignore);
    PageEvent last = track_of(21);
    last.load = f.playback->song_load();
    REQUIRE(f.playback->judge(last) == PageVerdict::TakeTrack);
    f.playback->take_song(last.track);
    CHECK(f.playback->current_track().catalog_id == 21);
    CHECK(f.playback->current_track().queue_index == 20);
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.page_reloads == 0);
}

TEST_CASE("a silent page is reloaded once, then the song stops and is tried again",
          "[playback][silent]") {
    SongFixture f({song(7), song(8)}, 0, true);
    const std::uint64_t first = f.playback->song_load();
    f.advance(kPageSilence - 1ms);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    f.advance(1ms);
    f.playback->tick();
    CHECK(f.calls == std::vector<std::string>{"page_silent", "reload_page", "request_song"});
    CHECK(f.songs_requested.back().first == 7);
    CHECK(f.playback->song_load() != first);

    f.advance(kPageSilence - 1ms);
    f.playback->tick();
    CHECK(f.playback->state() == PlaybackState::Playing);
    f.advance(1ms);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.playback->problem() == PlaybackProblem::NoConnection);
    CHECK(f.called("stopped_itself"));

    f.advance(kReconnectEvery);
    f.playback->tick();
    CHECK(f.page_reloads == 2);
    f.command(PlaybackState::Playing);
    f.playback->tick();
    CHECK(f.page_reloads == 2);
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 3);
}

TEST_CASE("skipping doesn't start a silent page's wait over", "[playback][silent]") {
    SongFixture f(ten_songs(), 0, true);
    for (int skip = 0; skip < 5; ++skip) {
        f.advance(kPageSilence / 6);
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
    }
    CHECK(f.page_reloads == 0);
    f.advance(kPageSilence / 6);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
    CHECK(f.songs_requested.back().first == 6);
}

TEST_CASE("a page that says something isn't silent", "[playback][silent]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(kPageSilence - 1ms);
    f.playback->page_heard();
    f.advance(kPageSilence - 1ms);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    f.advance(1ms);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
}

TEST_CASE("a loaded song's page may be silent", "[playback][silent]") {
    SongFixture f(ten_songs(), 0, true);
    f.playback->page_heard();
    f.playback->take_song(track_of(f.playback->song_id()).track);
    f.advance(kPageSilence * 2);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
}

TEST_CASE("waiting for the developer token isn't the page's silence", "[playback][silent]") {
    SongFixture f(ten_songs(), 0, true);
    f.playback->page_heard();
    f.playback->take_song(track_of(f.playback->song_id()).track);
    f.page_has_token = false;
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    f.advance(kPageSilence * 2);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    f.playback->page_asked();
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
}

TEST_CASE("a paused song's silent page is reloaded too", "[playback][silent]") {
    SongFixture f({song(7)}, 0, true);
    f.command(PlaybackState::Paused);
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
    CHECK(f.playback->state() == PlaybackState::Paused);
}

TEST_CASE("the page's silence doesn't count once something else plays", "[playback][silent]") {
    SongFixture f({song(7)}, 0, true);
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.playback->tick();
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    REQUIRE(f.playback->load(song(8)) == CommandStatus::Ok);
    f.playback->tick();
    f.playback->tick();
    CHECK(f.page_reloads == 0);
}

TEST_CASE("signing out while stopped ends the wait for the page", "[playback][silent]") {
    SongFixture f({song(7)}, 0, true);
    f.command(PlaybackState::Stopped);
    f.playback->on_signed_out();
    f.advance(kPageSilence);
    f.command(PlaybackState::Playing);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
}

TEST_CASE("a load that fails while stopped is asked for again on Play", "[playback][silent]") {
    SongFixture f({song(7)}, 0, true);
    f.command(PlaybackState::Stopped);
    f.advance(kPageSilence);
    f.playback->tick();
    f.advance(kPageSilence);
    f.playback->tick();
    f.calls.clear();
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.calls.empty());
    f.command(PlaybackState::Playing);
    CHECK(f.calls == std::vector<std::string>{"request_song"});
    CHECK(f.songs_requested.back() == std::pair<std::uint64_t, bool>{7, true});
}

TEST_CASE("repeat starts Off and says whether it changed", "[playback][repeat]") {
    Fixture f;
    CHECK(f.playback->repeat() == RepeatMode::Off);
    CHECK(f.playback->set_repeat(RepeatMode::All));
    CHECK(f.playback->repeat() == RepeatMode::All);
    CHECK_FALSE(f.playback->set_repeat(RepeatMode::All));
    CHECK(f.playback->set_repeat(RepeatMode::One));
    CHECK(f.playback->set_repeat(RepeatMode::Off));
    CHECK(f.playback->repeat() == RepeatMode::Off);
    CHECK(f.calls.empty());
    CHECK_FALSE(f.playback->switching());
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("repeat can be set with nothing loaded", "[playback][repeat]") {
    Fixture f(PlaybackSetup{.first = TrackSource::None,
                            .tone_length = 0s,
                            .has_output = false,
                            .state = PlaybackState::Stopped});
    CHECK(f.playback->set_repeat(RepeatMode::All));
    CHECK(f.playback->repeat() == RepeatMode::All);
    CHECK(f.calls.empty());
    CHECK(f.playback->queue().empty());
    CHECK(f.playback->state() == PlaybackState::Stopped);
    const Playback::NextPress pressed = f.playback->press_next();
    CHECK(pressed.status == CommandStatus::Failed);
    CHECK_FALSE(pressed.at_end);
    CHECK(f.playback->previous() == CommandStatus::Failed);
    REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->repeat() == RepeatMode::All);
}

TEST_CASE("a song that ends goes on to the one the page has ready without stopping (#652)",
          "[playback]") {
    SongFixture f({song(1), song(2), song(3)});
    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.move_to(200s);
    const std::uint64_t before = f.playback->song_load();

    SECTION("the audio plays on, and the page is asked for the new song at once") {
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->song_load() == before + 1);
        CHECK(f.playback->next_song_id() == 3);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{2, false}});
        CHECK(f.calls == std::vector<std::string>{"prepare_page", "request_song", "switched"});
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.playback->queue().index() == 1);
        CHECK(f.position() == 0us);
        CHECK(f.playback->length() == 0us); // until its am:track
        CHECK(f.playback->judge(ended_of(before)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(2, before + 1)) == PageVerdict::TakeTrack);
    }
    SECTION("what the page sends meanwhile isn't lost") {
        const std::array<float, 480> loud = [] {
            std::array<float, 480> samples{};
            samples.fill(0.5f);
            return samples;
        }();
        const std::array<const float*, 2> both{loud.data(), loud.data()};
        REQUIRE(f.audio->write_planar(both, loud.size()) == loud.size());
        f.playback->song_ended();
        CHECK(f.audio->write_planar(both, loud.size()) == loud.size());
    }
    SECTION("the next one after an edit of the queue counts") {
        REQUIRE(f.playback->remove(1, f.playback->queue().revision()) == CommandStatus::Ok);
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.playback->song_id() == 3);
    }
    SECTION("during a seek it's a switch") {
        REQUIRE(f.playback->seek(10s) == CommandStatus::Ok);
        f.playback->song_ended();
        CHECK(f.playback->switching());
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
    }
    SECTION("repeat One is a switch: the page has the next song ready, not this one") {
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        f.playback->song_ended();
        CHECK(f.playback->switching());
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
    }
    SECTION("a skipped song is a switch") {
        f.playback->next_or_stop();
        CHECK(f.playback->switching());
    }
}

TEST_CASE("the page isn't given the next song while it may not play on (#406)", "[playback]") {
    SongFixture f({song(1), song(2), song(3), song(4)});
    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.playback->let_page_play_on(false);
    CHECK(f.playback->next_song_id() == 2); // the page has it ready, so it plays on into it
    CHECK(f.next_songs.empty());
    f.playback->song_ended();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->song_id() == 2);
    CHECK(f.playback->next_song_id() == 0);

    f.playback->song_ended();
    CHECK(f.playback->switching()); // song 3 loads anew
    f.playback->tick();
    CHECK(f.playback->song_id() == 3);
    CHECK(f.playback->next_song_id() == 0);

    f.playback->let_page_play_on(true);
    CHECK(f.next_songs == std::vector<std::uint64_t>{4});
    f.playback->let_page_play_on(true);
    CHECK(f.next_songs.size() == 1);
}

TEST_CASE("only a song the page went on to by itself plays on (#406)", "[playback]") {
    SongFixture f({song(1), song(2), song(3)});
    std::vector<bool> plays_on;
    f.on_request = [&] { plays_on.push_back(f.playback->song_plays_on()); };
    f.playback->song_ended();
    CHECK(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    f.playback->retry_song();
    CHECK(plays_on == std::vector<bool>{true, false, false});
    CHECK_FALSE(f.playback->song_plays_on());
}

TEST_CASE("a song that ends stops when the browser can't play the next one (#652)", "[playback]") {
    SongFixture f({song(1), song(2)});
    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.page_answer = CommandStatus::Failed;
    f.playback->song_ended();
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.playback->queue().index() == 0);
    CHECK(f.songs_requested.empty());
}

TEST_CASE("a song that ends before something other than a song is a switch (#652)", "[playback]") {
    SongFixture f({song(1), tone()});
    f.playback->song_ended();
    CHECK(f.playback->switching());
    f.playback->tick();
    CHECK(f.playback->source() == TrackSource::Tone);
}

TEST_CASE("repeat Off: a song ending on the last item stops, a one-item queue too",
          "[playback][repeat]") {
    SECTION("the last of two") {
        SongFixture f({song(1), song(2)}, 1);
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.playback->queue().index() == 1);
    }
    SECTION("a queue of one") {
        SongFixture f({song(7)});
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.songs_requested.empty());
    }
    SECTION("one before the last plays the next") {
        SongFixture f({song(1), song(2)});
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
}

TEST_CASE("repeat All: after the last item the first plays", "[playback][repeat]") {
    SECTION("a song ending on the last item") {
        SongFixture f({song(1), song(2), song(3)}, 2);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        f.playback->song_ended();
        CHECK(f.playback->switching());
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{1, false}});
    }
    SECTION("before the last item it plays the next, as Off does") {
        SongFixture f({song(1), song(2), song(3)});
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
    }
    SECTION("a queue of one plays its song again") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        const std::uint64_t before = f.playback->song_load();
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 7);
        CHECK(f.playback->song_load() == before + 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a first item that can't start stops instead") {
        SongFixture f({song(1), song(2)}, 1);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        f.page_answer = CommandStatus::Failed;
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.called("stopped_itself"));
        CHECK(f.playback->queue().index() == 1);
    }
}

TEST_CASE("repeat All: Next on the last item goes to the first", "[playback][repeat]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->set_repeat(RepeatMode::All));

    SECTION("a queue of three") {
        REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 2)) == CommandStatus::Ok);
        f.finish();
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.at_end);
        CHECK_FALSE(pressed.stopped);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a queue of one starts its item again") {
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.at_end);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a first item that can't start changes nothing") {
        REQUIRE(f.playback->replace(list_of({song(1), tone()}, 1)) == CommandStatus::Ok);
        f.finish();
        f.page_answer = CommandStatus::NotSupported;
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::NotSupported);
        CHECK_FALSE(f.playback->switching());
        CHECK(f.playback->queue().index() == 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
}

TEST_CASE("repeat All: Previous early on the first item goes to the last", "[playback][repeat]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 0)) == CommandStatus::Ok);
    f.finish();
    REQUIRE(f.playback->set_repeat(RepeatMode::All));

    SECTION("3 s or less in, it wraps") {
        f.move_to(3s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 2);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("further in, it restarts the first, as in every mode") {
        f.move_to(10s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->seeking());
        CHECK_FALSE(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.position() == 0us);
    }
    SECTION("on a later item it goes back one, as Off does") {
        REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 1)) == CommandStatus::Ok);
        f.finish();
        CHECK(f.playback->previous() == CommandStatus::Ok);
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
    }
    SECTION("a queue of one restarts its item") {
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.finish();
        f.move_to(1s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->seeking());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.position() == 0us);
    }
}

TEST_CASE("repeat One: only a song that ends by itself plays again", "[playback][repeat]") {
    SECTION("a song ending plays again, before the last item and on it") {
        for (const std::uint32_t at : {0U, 1U}) {
            SongFixture f({song(1), song(2)}, at);
            REQUIRE(f.playback->set_repeat(RepeatMode::One));
            const std::uint64_t before = f.playback->song_load();
            f.playback->song_ended();
            CHECK(f.playback->switching());
            f.playback->tick();
            CHECK(f.playback->song_id() == at + 1);
            CHECK(f.playback->current_track().queue_index == at);
            CHECK(f.playback->song_load() == before + 1);
            CHECK(f.position() == 0us);
            CHECK(f.audio->state() == PlaybackState::Playing);
        }
    }
    SECTION("a queue of one") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 7);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
    }
    SECTION("Next moves on, and on the last item goes to the first, as All does") {
        SongFixture f({song(1), song(2)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.at_end);
        CHECK_FALSE(pressed.stopped);
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Next on a queue of one starts it again") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        const std::uint64_t before = f.playback->song_load();
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.stopped);
        f.playback->tick();
        CHECK(f.playback->song_id() == 7);
        CHECK(f.playback->song_load() == before + 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous goes back one, and on the first item doesn't wrap") {
        SongFixture f({song(1), song(2)}, 1);
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        REQUIRE(f.playback->previous() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        REQUIRE(f.playback->previous() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->current_track().queue_index == 0);
    }
    SECTION("a song that can't start again stops instead") {
        SongFixture f({song(1)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        f.page_answer = CommandStatus::Failed;
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.called("stopped_itself"));
    }
}

TEST_CASE("a song that can't play is skipped as with repeat Off", "[playback][repeat]") {
    SECTION("One moves on to the next") {
        SongFixture f({song(1), song(2)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        f.playback->next_or_stop();
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
    }
    SECTION("All stops on the last item") {
        SongFixture f({song(1), song(2)}, 1);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        f.playback->next_or_stop();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

TEST_CASE("the repeat mode stays when the queue changes", "[playback][repeat]") {
    SongFixture f({song(1), song(2)}, 1);
    REQUIRE(f.playback->set_repeat(RepeatMode::All));

    SECTION("replaced: the new queue wraps") {
        REQUIRE(f.playback->replace(list_of({song(5), song(6), song(7)}, 2)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->repeat() == RepeatMode::All);
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 5);
        CHECK(f.playback->current_track().queue_index == 0);
    }
    SECTION("appended to while on the last item: the new items play first") {
        const std::vector more{song(3)};
        REQUIRE(f.playback->append(more) == CommandStatus::Ok);
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 3);
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
    }
    SECTION("a load makes a queue of one, which plays again") {
        REQUIRE(f.playback->load(song(9)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->repeat() == RepeatMode::All);
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 9);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("turned Off on the last item, the song ending stops") {
        REQUIRE(f.playback->set_repeat(RepeatMode::Off));
        f.playback->song_ended();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

TEST_CASE("the tone loops whatever the repeat mode", "[playback][repeat]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = false});
    for (const RepeatMode mode : {RepeatMode::All, RepeatMode::One}) {
        (void)f.playback->set_repeat(mode);
        CHECK(f.playback->judge(ended_of(1)) == PageVerdict::Ignore);
    }
}

namespace {

PageEvent similar_of(std::uint64_t load, std::vector<std::uint64_t> songs) {
    PageEvent event = event_of(PageEventKind::Similar);
    event.load = load;
    event.songs = std::move(songs);
    return event;
}

struct AutoplayFixture : SongFixture {
    explicit AutoplayFixture(std::vector<QueueItem> items, std::uint32_t current = 0)
        : SongFixture(std::move(items), current) {
        CHECK(playback->set_autoplay(true));
    }

    // The page has loaded the song, in full or only its preview.
    void hear(bool preview = false) {
        PageEvent event = track_of(playback->song_id(), playback->song_load());
        event.track.preview = preview;
        playback->take_song(event.track);
        playback->tick();
    }

    [[nodiscard]] std::vector<am::common::AddedBy> added_by() const {
        std::vector<am::common::AddedBy> who;
        who.reserve(playback->queue().size());
        for (const QueueItem& item : playback->queue().items()) {
            who.push_back(item.added_by);
        }
        return who;
    }
};

} // namespace

TEST_CASE("autoplay asks for similar songs once, when the last song plays (#469)",
          "[playback][autoplay]") {
    using enum am::common::AddedBy;
    AutoplayFixture f({song(1), song(2)});
    f.hear();
    CHECK(f.similar_asked.empty()); // song 2 is still to come
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.similar_asked.empty()); // not loaded yet
    f.hear();
    const std::uint64_t load = f.playback->song_load();
    CHECK(f.similar_asked == Ids{load});
    f.playback->tick();
    CHECK(f.similar_asked.size() == 1);

    CHECK(f.playback->judge(similar_of(load, {7, 1, 8})) == PageVerdict::AddSimilar);
    CHECK(f.playback->judge(similar_of(load - 1, {7})) == PageVerdict::Ignore);
    f.next_songs.clear();
    CHECK(f.playback->add_similar(Ids{7, 1, 8}) == 2); // song 1 has been already
    CHECK(ids(*f.playback) == Ids{1, 2, 7, 8});
    CHECK(f.added_by() == std::vector{User, User, Autoplay, Autoplay});
    CHECK(f.next_songs == Ids{7});
    CHECK(f.playback->judge(similar_of(load, {9})) == PageVerdict::Ignore);

    // The user takes them out again, and they stay out.
    CHECK(f.playback->remove(3, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->remove(2, revision(f)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.similar_asked.size() == 1);
}

TEST_CASE("autoplay only adds to a signed-in queue that would run out", "[playback][autoplay]") {
    SECTION("it's off") {
        AutoplayFixture f({song(1)});
        CHECK(f.playback->set_autoplay(false));
        CHECK_FALSE(f.playback->set_autoplay(false));
        f.hear();
        CHECK(f.similar_asked.empty());
        CHECK(f.playback->set_autoplay(true)); // on in the middle of the last song
        f.playback->tick();
        CHECK(f.similar_asked.size() == 1);
        CHECK(f.playback->set_autoplay(false));
        CHECK(f.playback->judge(similar_of(f.playback->song_load(), {7})) == PageVerdict::Ignore);
    }
    SECTION("only the preview plays") {
        AutoplayFixture f({song(1)});
        f.hear(true);
        CHECK(f.similar_asked.empty());
    }
    SECTION("repeat is on") {
        AutoplayFixture f({song(1)});
        for (const RepeatMode mode : {RepeatMode::All, RepeatMode::One}) {
            REQUIRE(f.playback->set_repeat(mode));
            f.hear();
            CHECK(f.similar_asked.empty());
            CHECK(f.playback->judge(similar_of(f.playback->song_load(), {7})) ==
                  PageVerdict::Ignore);
        }
        REQUIRE(f.playback->set_repeat(RepeatMode::Off));
        f.playback->tick();
        CHECK(f.similar_asked.size() == 1);
    }
    SECTION("repeat goes on and off before the answer") {
        AutoplayFixture f({song(1)});
        f.hear();
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        CHECK(f.playback->judge(similar_of(f.playback->song_load(), {7})) == PageVerdict::Ignore);
        REQUIRE(f.playback->set_repeat(RepeatMode::Off));
        f.playback->tick();
        CHECK(f.similar_asked.size() == 2);
        // Once they're in, and out again, they stay out.
        CHECK(f.playback->add_similar(Ids{7}) == 1);
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        REQUIRE(f.playback->set_repeat(RepeatMode::Off));
        f.playback->tick();
        CHECK(f.similar_asked.size() == 2);
    }
    SECTION("it's paused") {
        AutoplayFixture f({song(1)});
        f.command(PlaybackState::Paused);
        f.hear();
        CHECK(f.similar_asked.empty());
        f.command(PlaybackState::Playing);
        f.playback->tick();
        CHECK(f.similar_asked.size() == 1);
    }
    SECTION("the user added a song before the answer") {
        AutoplayFixture f({song(1)});
        f.hear();
        CHECK(f.playback->append(std::vector{song(5)}) == CommandStatus::Ok);
        CHECK(f.playback->judge(similar_of(f.playback->song_load(), {7})) == PageVerdict::Ignore);
        f.playback->tick();
        CHECK(f.similar_asked.size() == 1);
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok); // and thought better of it
        f.playback->tick();
        CHECK(f.similar_asked.size() == 2);
    }
    SECTION("a tone") {
        AutoplayFixture f({tone()});
        f.playback->tick();
        CHECK(f.similar_asked.empty());
    }
}

TEST_CASE("autoplay goes round again when every similar song has been", "[playback][autoplay]") {
    AutoplayFixture f({song(1), song(2), song(3)}, 2);
    f.hear();
    CHECK(f.playback->add_similar(Ids{3}) == 0); // not the one that plays
    CHECK(f.playback->add_similar(Ids{1, 3, 2}) == 2);
    CHECK(ids(*f.playback) == Ids{1, 2, 3, 1, 2});
}

TEST_CASE("autoplay goes on from the songs it added", "[playback][autoplay]") {
    AutoplayFixture f({song(1)});
    f.hear();
    CHECK(f.playback->add_similar(Ids{7}) == 1);
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    f.hear();
    CHECK(f.playback->song_id() == 7);
    CHECK(f.similar_asked.size() == 2);
}

TEST_CASE("a client's songs are the user's, whoever it says added them", "[playback][autoplay]") {
    using enum am::common::AddedBy;
    QueueItem posing = song(2);
    posing.added_by = Autoplay;
    AutoplayFixture f({posing});
    CHECK(f.playback->append(std::vector{posing}) == CommandStatus::Ok);
    CHECK(f.playback->play_next(std::vector{posing}) == CommandStatus::Ok);
    CHECK(f.added_by() == std::vector{User, User, User});
}

namespace {

struct StationFixture : Fixture {
    explicit StationFixture(std::vector<QueueItem> items = {song(1), song(2)}, bool timed_ = false)
        : Fixture(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false},
                  timed_) {
        const QueueList list = list_of(std::move(items), 0);
        REQUIRE(playback->replace(list) == CommandStatus::Ok);
        playback->tick();
    }

    // The page's answer to the newest question.
    std::size_t answer(std::vector<std::uint64_t> songs) {
        REQUIRE_FALSE(stations_asked.empty());
        const PageEvent event = answer_to(stations_asked.back().second, std::move(songs));
        CHECK(playback->judge(event) == PageVerdict::TakeStation);
        return playback->take_station(event.songs);
    }

    static PageEvent answer_to(std::uint64_t number, std::vector<std::uint64_t> songs) {
        PageEvent event = event_of(PageEventKind::Station);
        event.load = number;
        event.songs = std::move(songs);
        return event;
    }

    // Plays station ra.1 with `songs`.
    void start(std::vector<std::uint64_t> songs) {
        REQUIRE(playback->play_station("ra.1") == CommandStatus::Ok);
        const std::size_t count = songs.size();
        const std::size_t taken = answer(std::move(songs));
        CHECK(taken == count);
        playback->tick();
    }
};

// Song 7 has played to 1:45 when the connection goes, and has failed twice.
struct OutageFixture : SongFixture {
    static constexpr microseconds kSpot = 105s;

    explicit OutageFixture(microseconds spot = kSpot)
        : SongFixture({song(7), song(8), song(9)}, 0, true) {
        advance(1s); // past the queue's own settling
        playback->take_song(track_of(7, playback->song_load()).track);
        move_to(spot);
        fail();
        fail();
        forget();
    }

    // As main_daemon.cpp does.
    void hear(PageEvent event) {
        switch (playback->judge(event)) {
        case PageVerdict::TakeTrack:
            playback->take_song(std::move(event.track));
            playback->after_state_change();
            return;
        case PageVerdict::Retry:
            playback->retry_song();
            return;
        case PageVerdict::WaitForConnection:
            playback->wait_for_connection();
            return;
        case PageVerdict::Stop:
            playback->stop_song();
            return;
        case PageVerdict::Skip:
            playback->next_or_stop();
            return;
        case PageVerdict::PlayNext:
            playback->song_ended();
            return;
        case PageVerdict::TakeStation:
            (void)playback->take_station(event.songs);
            return;
        case PageVerdict::Ignore:
        case PageVerdict::AddSimilar:
            return;
        }
    }

    void fail(PageError why = PageError::Network) { hear(error_of(why, playback->song_load())); }
    void load_works() { hear(track_of(playback->song_id(), playback->song_load())); }

    void wait(std::chrono::milliseconds time) {
        advance(time);
        playback->tick();
    }

    void forget() {
        calls.clear();
        songs_requested.clear();
        page_seeks.clear();
        page_reloads = 0;
    }

    void connection_returns() {
        wait(kReconnectEvery);
        load_works();
        playback->tick();
    }

    [[nodiscard]] bool stays_stopped() {
        forget();
        for (auto waited = 0s; waited < 2 * kReconnectLimit; waited += 1s) {
            wait(1s);
            load_works();
        }
        return songs_requested.empty() && playback->state() != PlaybackState::Playing;
    }
};

} // namespace

TEST_CASE("a station replaces the queue once its songs are there (#484)", "[playback][station]") {
    StationFixture f;
    const std::uint32_t before = revision(f);
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    REQUIRE(f.stations_asked.size() == 1);
    CHECK(f.stations_asked[0].first == "ra.1");
    f.playback->tick();
    CHECK(revision(f) == before); // nothing changes until then
    CHECK(f.playback->song_id() == 1);
    CHECK(f.stations_done.empty());

    CHECK(f.answer({7, 8, 9, 10}) == 4);
    CHECK(f.stations_done == std::vector{CommandStatus::Ok});
    CHECK(ids(*f.playback) == Ids{7, 8, 9, 10});
    CHECK(revision(f) == before + 1);
    CHECK(std::ranges::all_of(f.playback->queue().items(), [](const QueueItem& item) {
        return item.added_by == am::common::AddedBy::Station;
    }));
    CHECK(f.playback->switching());
    f.playback->tick();
    CHECK(f.playback->song_id() == 7);
    CHECK(f.stations_asked.size() == 1); // three to go
}

TEST_CASE("a station with no songs changes nothing (#484)", "[playback][station]") {
    StationFixture f;
    CHECK(f.playback->take_station(Ids{7}) == 0); // nobody asked
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    CHECK(f.answer({}) == 0);
    CHECK(f.stations_done == std::vector{CommandStatus::Failed});
    CHECK(ids(*f.playback) == Ids{1, 2});
    CHECK_FALSE(f.playback->switching());
    f.playback->tick();
    CHECK(f.stations_asked.size() == 1);
}

TEST_CASE("a station can't start without the browser (#484)", "[playback][station]") {
    SECTION("no browser") {
        StationFixture f;
        f.page_answer = CommandStatus::NotSupported;
        CHECK(f.playback->play_station("ra.1") == CommandStatus::NotSupported);
        CHECK(f.stations_asked.empty());
    }
    SECTION("nothing loaded") {
        Fixture f(PlaybackSetup{.first = TrackSource::None});
        REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
        CHECK(f.playback->take_station(Ids{7, 8}) == 2);
        f.finish();
        CHECK(f.playback->song_id() == 7);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
}

TEST_CASE("a station adds more songs before it runs out (#484)", "[playback][station]") {
    StationFixture f;
    REQUIRE(f.playback->set_repeat(RepeatMode::All)); // whatever the repeat mode
    f.start({7, 8, 9, 10});
    CHECK(f.stations_asked.size() == 1);
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.stations_asked.size() == 2);
    CHECK(f.stations_asked[1].first == "ra.1");
    f.playback->tick();
    CHECK(f.stations_asked.size() == 2); // one question at a time

    CHECK(f.playback->judge(StationFixture::answer_to(f.stations_asked[0].second, {5})) ==
          PageVerdict::Ignore);
    CHECK(f.answer({9, 11, 7}) == 2); // 9 is still to come
    CHECK(ids(*f.playback) == Ids{7, 8, 9, 10, 11, 7});
    CHECK(f.stations_done.size() == 1); // only the first songs are reported
    f.playback->tick();
    CHECK(f.stations_asked.size() == 2);

    // It has no more: asked again only once another song loads.
    REQUIRE(f.playback->play_from_queue(4, revision(f)) == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.stations_asked.size() == 3);
    CHECK(f.answer({}) == 0);
    f.playback->tick();
    CHECK(f.stations_asked.size() == 3);
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.stations_asked.size() == 4);
}

TEST_CASE("a station gets no more songs while it's paused or its song is gone (#484)",
          "[playback][station]") {
    StationFixture f;
    f.start({7, 8, 9, 10});
    REQUIRE(f.stations_asked.size() == 1);
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    SECTION("paused") { f.command(PlaybackState::Paused); }
    SECTION("stopped") { f.command(PlaybackState::Stopped); }
    f.playback->tick();
    f.playback->tick();
    REQUIRE(f.playback->state() != PlaybackState::Playing);
    CHECK(f.stations_asked.size() == 1);
    f.command(PlaybackState::Playing);
    f.playback->tick();
    f.playback->tick();
    CHECK(f.stations_asked.size() == 2);
}

TEST_CASE("a question about a station is dropped when something ends it (#484)",
          "[playback][station]") {
    StationFixture f;
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    const std::uint64_t number = f.stations_asked.back().second;
    CHECK(f.playback->asks_station(number));
    CHECK_FALSE(f.playback->asks_station(number + 1));
    SECTION("a sign-out") {
        (void)f.playback->on_signed_out();
        CHECK(f.stations_dropped == std::vector{number});
    }
    SECTION("a new queue") {
        CHECK(f.playback->replace(list_of({song(3)}, 0)) == CommandStatus::Ok);
        CHECK(f.stations_dropped == std::vector{number});
    }
    SECTION("a newer station") { // which takes its place in the page by itself
        REQUIRE(f.playback->play_station("ra.2") == CommandStatus::Ok);
        CHECK(f.playback->asks_station(f.stations_asked.back().second));
    }
    CHECK_FALSE(f.playback->asks_station(number));
}

TEST_CASE("what ends a station (#484)", "[playback][station]") {
    StationFixture f;
    f.start({7, 8});
    REQUIRE(f.stations_asked.size() == 2); // it wants more at once
    const PageEvent late = StationFixture::answer_to(f.stations_asked[1].second, {9});
    SECTION("a new queue") {
        CHECK(f.playback->replace(list_of({song(1)}, 0)) == CommandStatus::Ok);
    }
    SECTION("another song") { CHECK(f.playback->load(song(1)) == CommandStatus::Ok); }
    SECTION("clearing the queue") {
        CHECK(f.playback->append(std::vector{song(1)}) == CommandStatus::Ok);
        f.playback->clear_queue();
    }
    SECTION("a sign-out") { (void)f.playback->on_signed_out(); }
    SECTION("removing every song") {
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
    }
    CHECK(f.stations_dropped == std::vector{f.stations_asked[1].second});
    CHECK(f.playback->judge(late) == PageVerdict::Ignore);
    f.playback->tick();
    f.playback->tick();
    CHECK(f.stations_asked.size() == 2);
    CHECK(f.stations_done == std::vector{CommandStatus::Ok});
}

TEST_CASE("something newer takes the place of a station being asked for (#484)",
          "[playback][station]") {
    StationFixture f;
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    const PageEvent late = StationFixture::answer_to(f.stations_asked[0].second, {7});
    SECTION("a newer station") {
        REQUIRE(f.playback->play_station("ra.2") == CommandStatus::Ok);
        CHECK(f.stations_done == std::vector{CommandStatus::Ok}); // no error to show
        CHECK(f.playback->judge(late) == PageVerdict::Ignore);
        CHECK(f.answer({8}) == 1);
        CHECK(f.stations_done == std::vector{CommandStatus::Ok, CommandStatus::Ok});
        CHECK(ids(*f.playback) == Ids{8});
    }
    SECTION("a new queue") {
        CHECK(f.playback->replace(list_of({song(3)}, 0)) == CommandStatus::Ok);
        CHECK(f.stations_done == std::vector{CommandStatus::Ok});
        CHECK(f.playback->judge(late) == PageVerdict::Ignore);
    }
    SECTION("editing the queue without choosing a song doesn't") {
        f.playback->clear_queue();
        CHECK(f.stations_done.empty());
        CHECK(f.playback->judge(late) == PageVerdict::TakeStation);
    }
}

TEST_CASE("a later press wins over a station still being asked for (#899)", "[playback][station]") {
    StationFixture f;
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    const std::uint64_t number = f.stations_asked.back().second;
    const PageEvent late = StationFixture::answer_to(number, {7});
    // A press that did nothing changes nothing.
    CHECK(f.playback->play_from_queue(1, revision(f) + 1) == CommandStatus::Failed);
    CHECK(f.playback->asks_station(number));
    Ids queue{1, 2};
    SECTION("Play on a song of the queue") {
        CHECK(f.playback->play_from_queue(1, revision(f)) == CommandStatus::Ok);
    }
    SECTION("Next") { CHECK(f.playback->press_next().status == CommandStatus::Ok); }
    SECTION("Next on the last song, which stops") {
        CHECK(f.playback->next() == CommandStatus::Ok); // as at the end of a song
        CHECK(f.playback->asks_station(number));
        CHECK(f.playback->press_next().stopped);
    }
    SECTION("Previous") { CHECK(f.playback->press_previous() == CommandStatus::Ok); }
    SECTION("adding a song") {
        CHECK(f.playback->append(std::vector{song(5)}) == CommandStatus::Ok);
        queue = {1, 2, 5};
    }
    SECTION("adding a song to play next") {
        CHECK(f.playback->play_next(std::vector{song(5)}) == CommandStatus::Ok);
        queue = {1, 5, 2};
    }
    SECTION("adding a song to an emptied queue") {
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
        // With nothing to go to, these do nothing.
        CHECK(f.playback->press_next().status == CommandStatus::Failed);
        CHECK(f.playback->press_previous() == CommandStatus::Failed);
        CHECK(f.playback->asks_station(number));
        CHECK(f.playback->append(std::vector{song(5)}) == CommandStatus::Ok);
        queue = {5};
    }
    CHECK(f.stations_dropped == std::vector{number});
    CHECK(f.stations_done == std::vector{CommandStatus::Ok});
    CHECK(f.playback->judge(late) == PageVerdict::Ignore);
    CHECK(ids(*f.playback) == queue);
}

TEST_CASE("a station that plays goes on after songs are added (#899)", "[playback][station]") {
    StationFixture f;
    f.start({7, 8});
    REQUIRE(f.stations_asked.size() == 2); // it wants more at once
    CHECK(f.playback->append(std::vector{song(5)}) == CommandStatus::Ok);
    CHECK(f.playback->play_next(std::vector{song(6)}) == CommandStatus::Ok);
    CHECK(f.playback->press_next().status == CommandStatus::Ok);
    CHECK(f.stations_dropped.empty());
    CHECK(f.answer({9}) == 1);
    CHECK(ids(*f.playback) == Ids{7, 6, 8, 5, 9});
}

TEST_CASE("the station that plays goes on when another one fails (#484)", "[playback][station]") {
    StationFixture f;
    f.start({7, 8, 9, 10});
    REQUIRE(f.playback->play_station("ra.2") == CommandStatus::Ok);
    CHECK(f.answer({}) == 0);
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.stations_asked.back().first == "ra.1");
}

TEST_CASE("a page that never answers about a station fails it (#484)", "[playback][station]") {
    StationFixture f({song(1), song(2)}, true);
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    f.advance(am::daemon::kStationWait - 1s);
    f.playback->tick();
    CHECK(f.stations_done.empty());
    CHECK(f.stations_dropped.empty());
    f.advance(1s);
    f.playback->tick();
    CHECK(f.stations_done == std::vector{CommandStatus::Failed});
    CHECK(f.stations_dropped == std::vector{f.stations_asked[0].second});
}

TEST_CASE("an answer about a station is heard during a switch (#484)", "[playback][station]") {
    StationFixture f;
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    REQUIRE(f.playback->switching());
    CHECK(f.answer({7, 8}) == 2);
    f.playback->tick();
    CHECK(f.playback->song_id() == 7);
}

TEST_CASE("autoplay adds nothing to a station (#469, #484)", "[playback][station]") {
    StationFixture f;
    CHECK(f.playback->set_autoplay(true));
    f.start({7});
    PageEvent track = track_of(7, f.playback->song_load());
    f.playback->take_song(track.track);
    f.playback->tick();
    CHECK(f.answer({}) == 0);
    f.playback->tick();
    CHECK(f.similar_asked.empty());
}

TEST_CASE("a song the connection stopped goes on from where it was (#810)", "[playback][outage]") {
    OutageFixture f;
    CHECK(f.playback->state() == PlaybackState::Stopped);
    f.wait(kReconnectEvery - 1ms);
    CHECK(f.songs_requested.empty());
    f.wait(1ms);
    CHECK(f.calls == std::vector<std::string>{"reload_page", "request_song"});
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.playback->length() == 200s);

    f.fail();
    CHECK(f.playback->length() == 200s);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    f.wait(kReconnectEvery - 1ms);
    CHECK(f.songs_requested.size() == 1);
    f.wait(1ms);
    CHECK(f.songs_requested.size() == 2);

    f.forget();
    f.load_works();
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.page_seeks == std::vector<microseconds>{f.kSpot});
    f.playback->tick();
    CHECK(f.called("seeked"));
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.position() == f.kSpot);
    CHECK(f.songs_requested.empty());
}

TEST_CASE("a song that stopped between two parts goes on just before the next (#810)",
          "[playback][outage]") {
    const auto [spot, from] = GENERATE(table<microseconds, microseconds>(
        {{20s, 19'990ms}, {20'099ms, 19'990ms}, {20'100ms, 20'100ms}, {50ms, 50ms}}));
    OutageFixture f(spot);
    f.connection_returns();
    CHECK(f.page_seeks == std::vector{from});
    CHECK(f.position() == from);
}

TEST_CASE("a song whose page never loads offline goes on once it does (#810)",
          "[playback][outage][silent]") {
    OutageFixture f;
    f.command(PlaybackState::Playing);
    f.load_works();
    f.move_to(105s);
    f.fail(); // the page is loaded again, and says nothing
    f.wait(kPageSilence);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.playback->problem() == PlaybackProblem::NoConnection);
    f.wait(kReconnectEvery);
    f.wait(kPageSilence); // nor on the first try
    CHECK(f.playback->state() == PlaybackState::Stopped);
    f.connection_returns();
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.position() == 105s);
}

TEST_CASE("after five minutes a song the connection stopped stays stopped (#810)",
          "[playback][outage]") {
    OutageFixture f;
    SECTION("tried all along") {
        while (f.songs_requested.size() < 100) {
            const std::size_t before = f.songs_requested.size();
            f.wait(kReconnectEvery);
            if (f.songs_requested.size() == before) {
                break;
            }
            f.fail();
        }
        constexpr std::size_t kTries = kReconnectLimit / kReconnectEvery - 1;
        CHECK(f.songs_requested.size() == kTries);
    }
    SECTION("a try that was under way") {
        f.wait(kReconnectLimit - 1s);
        REQUIRE(f.songs_requested.size() == 1);
        f.advance(1s);
        f.load_works();
        CHECK(f.playback->state() == PlaybackState::Stopped);
    }
    SECTION("while the computer slept, when only the wall clock goes on") {
        f.wait(kReconnectEvery);
        REQUIRE(f.songs_requested.size() == 1);
        f.wall_clock += 8h;
        f.load_works();
        CHECK(f.playback->state() == PlaybackState::Stopped);
    }
    CHECK(f.stays_stopped());

    f.forget();
    f.command(PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
}

TEST_CASE("what the user does meanwhile keeps a song from starting by itself (#810)",
          "[playback][outage]") {
    OutageFixture f;
    const bool trying = GENERATE(false, true);
    CAPTURE(trying);
    if (trying) {
        f.wait(kReconnectEvery);
    }
    SECTION("Stop") {
        f.command(PlaybackState::Stopped);
        CHECK(f.stays_stopped());
    }
    SECTION("Pause") {
        f.command(PlaybackState::Paused);
        CHECK(f.stays_stopped());
        CHECK(f.playback->state() == PlaybackState::Paused);
    }
    SECTION("signing out") {
        (void)f.playback->on_signed_out();
        CHECK(f.stays_stopped());
    }
    SECTION("another song, then Stop") {
        REQUIRE(f.playback->play_from_queue(2, f.playback->queue().revision()) ==
                CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 9);
        f.command(PlaybackState::Stopped);
        CHECK(f.stays_stopped());
    }
    SECTION("removing the song") {
        REQUIRE(f.playback->remove(0, f.playback->queue().revision()) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.stays_stopped());
    }
    SECTION("a seek") {
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.stays_stopped());
    }
}

TEST_CASE("a station picked while there's no connection plays, not the song before (#484, #810)",
          "[playback][station][outage]") {
    OutageFixture f;
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    f.wait(kReconnectEvery); // still trying the song until the station answers
    REQUIRE(f.stations_asked.size() == 1);
    f.hear(StationFixture::answer_to(f.stations_asked[0].second, {11, 12}));
    f.playback->tick();
    CHECK(f.playback->song_id() == 11);
    f.command(PlaybackState::Stopped);
    CHECK(f.stays_stopped());
    CHECK(f.playback->song_id() == 11);
}

TEST_CASE("a station goes on after a lost connection (#484, #810)", "[playback][station][outage]") {
    OutageFixture f;
    REQUIRE(f.playback->play_station("ra.1") == CommandStatus::Ok);
    f.hear(StationFixture::answer_to(f.stations_asked[0].second, {11, 12}));
    f.playback->tick();
    f.advance(1s);
    f.load_works();
    f.move_to(OutageFixture::kSpot);
    f.fail();
    f.fail();
    REQUIRE(f.playback->state() == PlaybackState::Stopped);
    REQUIRE(f.stations_asked.size() == 2); // for more songs, before the connection went
    f.connection_returns();
    f.wait(1s);
    CHECK(f.playback->song_id() == 11);
    CHECK(f.playback->state() == PlaybackState::Playing);
    f.hear(StationFixture::answer_to(f.stations_asked[1].second, {13}));
    CHECK(f.playback->queue().size() == 3);
    f.wait(1s);
    CHECK(f.stations_asked.size() == 3); // and for more after those
    CHECK(f.stations_asked.back().first == "ra.1");
}

TEST_CASE("a pause before the song failed for good keeps it from starting (#810)",
          "[playback][outage]") {
    SongFixture f({song(7), song(8)}, 0, true);
    f.playback->retry_song();
    f.command(PlaybackState::Paused);
    REQUIRE(f.playback->judge(error_of(PageError::Network, f.playback->song_load())) ==
            PageVerdict::WaitForConnection);
    f.playback->wait_for_connection();
    f.songs_requested.clear();
    f.advance(kReconnectEvery);
    f.playback->tick();
    CHECK(f.songs_requested.empty());
    CHECK(f.playback->state() == PlaybackState::Stopped);
}

TEST_CASE("only a lost connection makes a song start by itself (#810)", "[playback][outage]") {
    OutageFixture f;
    const PageError why =
        GENERATE(PageError::Token, PageError::License, PageError::NotFound, PageError::NotPlayable,
                 PageError::TooManyRequests, PageError::Other);
    SECTION("the song stops for another reason") {
        f.wait(kReconnectEvery);
        f.load_works();
        f.playback->tick();
        if (why != PageError::NotFound && why != PageError::NotPlayable) { // those are skipped
            f.fail(why);
            CHECK(f.stays_stopped());
        }
    }
    SECTION("a try ends in one") {
        f.wait(kReconnectEvery);
        f.fail(why);
        CHECK(f.playback->song_id() == 7);
        CHECK(f.stays_stopped());
    }
}

TEST_CASE("a page that says nothing during a try counts as a failed one (#810)",
          "[playback][outage]") {
    OutageFixture f;
    f.wait(kReconnectEvery);
    f.wait(kPageSilence);
    CHECK(f.called("page_silent"));
    f.wait(kReconnectEvery);
    CHECK(f.songs_requested.size() == 2);
    f.load_works();
    CHECK(f.playback->state() == PlaybackState::Playing);
}

TEST_CASE("a song that keeps failing after it came back still ends (#810)", "[playback][outage]") {
    OutageFixture f;
    // So it also plays when the five minutes are up, which mustn't start them over.
    const auto plays_for = GENERATE(1s, 25s);
    int starts = 0;
    for (auto waited = 0s; waited < 3 * kReconnectLimit; waited += kReconnectEvery) {
        f.wait(kReconnectEvery);
        f.load_works();
        f.playback->tick();
        if (f.playback->state() == PlaybackState::Playing) {
            ++starts;
            for (auto played = 0s; played < plays_for; played += 1s) {
                f.wait(1s);
            }
            f.fail();
        }
    }
    CHECK(starts > 1);
    CHECK(f.stays_stopped());
}

TEST_CASE("a second drop later in the song gets five minutes of its own (#810)",
          "[playback][outage]") {
    OutageFixture f;
    f.wait(kReconnectLimit - 2 * kReconnectEvery);
    f.load_works();
    f.playback->tick();
    REQUIRE(f.playback->state() == PlaybackState::Playing);
    f.move_to(f.kSpot + kReconnectedAfter);
    f.wait(kReconnectedAfter);
    f.fail();
    CHECK(f.playback->state() == PlaybackState::Stopped);
    f.connection_returns();
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.position() == f.kSpot + kReconnectedAfter);
}

TEST_CASE("queue changes during a try reach the page once the song is back (#810)",
          "[playback][outage]") {
    OutageFixture f;
    f.wait(kReconnectEvery);
    f.next_songs.clear();
    REQUIRE(f.playback->remove(1, f.playback->queue().revision()) == CommandStatus::Ok);
    CHECK(f.next_songs.empty());
    f.load_works();
    CHECK(f.next_songs == std::vector<std::uint64_t>{9});
    CHECK(f.playback->state() == PlaybackState::Playing);
}

TEST_CASE("a song that waits for a token says so until the page is asked", "[playback][problem]") {
    SongFixture f({song(1), song(2)});
    f.problems.clear();
    f.playback->song_waits_for_token();
    f.playback->song_waits_for_token();
    f.playback->page_asked();
    CHECK(f.problems == std::vector{PlaybackProblem::GettingAccess, PlaybackProblem::None});
}

TEST_CASE("the reason a song stopped stays until something is played", "[playback][problem]") {
    SongFixture f({song(1), song(2)});
    f.playback->stop_song(PlaybackProblem::NoConnection);
    CHECK(f.playback->problem() == PlaybackProblem::NoConnection);
    f.playback->tick();
    CHECK(f.playback->problem() == PlaybackProblem::NoConnection);
    SECTION("the same song") { f.command(PlaybackState::Playing); }
    SECTION("the next one") { REQUIRE(f.playback->next() == CommandStatus::Ok); }
    CHECK(f.playback->problem() == PlaybackProblem::None);
}

TEST_CASE("a song that ends the queue is no problem", "[playback][problem]") {
    SongFixture f({song(1)});
    f.playback->song_ended();
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.playback->problem() == PlaybackProblem::None);
}

TEST_CASE("a good token ends only what it can fix", "[playback][problem]") {
    SongFixture f({song(1)});
    using enum PlaybackProblem;
    for (const auto problem : {NoConnection, ServiceFailed, ClockWrong, AccessRefused, NoToken}) {
        f.playback->stop_song(problem);
        f.playback->token_is_fine(false);
        CHECK(f.playback->problem() == None);
        CHECK(f.playback->state() == PlaybackState::Stopped);
    }
    for (const auto problem : {KeyringLocked, NoKeyring}) {
        f.playback->stop_song(problem);
        f.playback->token_is_fine(false);
        CHECK(f.playback->problem() == problem);
        f.playback->token_is_fine(true);
        CHECK(f.playback->problem() == None);
    }
    for (const auto problem : {SongFailed, SignInRefused}) {
        f.playback->stop_song(problem);
        f.playback->token_is_fine(true);
        CHECK(f.playback->problem() == problem);
    }
    f.playback->song_waits_for_token();
    f.playback->token_is_fine(true);
    CHECK(f.playback->problem() == GettingAccess);
}

TEST_CASE("the page's errors have a reason a user can be told", "[playback][problem]") {
    using am::daemon::problem_of;
    CHECK(problem_of(PageError::Token) == PlaybackProblem::AccessRefused);
    CHECK(problem_of(PageError::Network) == PlaybackProblem::NoConnection);
    CHECK(problem_of(PageError::License) == PlaybackProblem::SongFailed);
    CHECK(problem_of(PageError::SignIn) == PlaybackProblem::SignInRefused);
}

TEST_CASE("a refused sign-in stops the song until the user signs in or out (#300)",
          "[playback][problem]") {
    SongFixture f({song(1), song(2)});
    // Not tried again or skipped: the next song would fail too.
    REQUIRE(f.playback->judge(error_of(PageError::SignIn, f.playback->song_load())) ==
            PageVerdict::Stop);
    f.playback->stop_song(PlaybackProblem::SignInRefused);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    SECTION("signed in") {
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.playback->problem() == PlaybackProblem::None);
    }
    SECTION("signed out") {
        (void)f.playback->on_signed_out();
        CHECK(f.playback->problem() == PlaybackProblem::None);
    }
    SECTION("another problem isn't the sign-in's") {
        f.playback->stop_song(PlaybackProblem::NoConnection);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.playback->problem() == PlaybackProblem::NoConnection);
    }
}

TEST_CASE("the reason stays while the daemon tries a lost connection (#810)",
          "[playback][outage][problem]") {
    OutageFixture f;
    CHECK(f.playback->problem() == PlaybackProblem::NoConnection);
    f.problems.clear();
    f.wait(kReconnectEvery);
    f.playback->song_waits_for_token();
    f.fail();
    f.wait(kReconnectEvery);
    CHECK(f.problems.empty());

    SECTION("until the song is back") {
        f.load_works();
        CHECK(f.problems == std::vector{PlaybackProblem::None});
    }
    SECTION("until another reason") {
        f.playback->stop_song(PlaybackProblem::AccessRefused);
        CHECK(f.problems == std::vector{PlaybackProblem::AccessRefused});
    }
    SECTION("again after a token check worked but the song didn't") {
        f.playback->token_is_fine(false);
        f.fail();
        CHECK(f.problems == std::vector{PlaybackProblem::None, PlaybackProblem::NoConnection});
    }
    SECTION("after the five minutes") {
        f.wait(kReconnectLimit);
        CHECK(f.problems.empty());
    }
}

namespace {

bool heard(Fixture& f) {
    f.audio->render(f.out);
    return std::ranges::any_of(f.out, [](float sample) { return sample != 0.0f; });
}

void hear_song(Fixture& f) {
    f.playback->take_song(track_of(f.playback->song_id(), f.playback->song_load()).track);
}

} // namespace

TEST_CASE("a switch shuts the old song out until it's done", "[playback][switch]") {
    SongFixture f({song(1), song(2)});
    REQUIRE(page_writes(*f.audio, 0.5f));
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    CHECK_FALSE(page_writes(*f.audio, 0.0f));
    f.playback->tick();
    CHECK(page_writes(*f.audio, 0.0f));
}

TEST_CASE("Stop during a seek leaves the song at its start", "[playback][seek]") {
    SongFixture f({song(1)});
    hear_song(f);
    f.move_to(20s);
    REQUIRE(f.playback->seek(50s) == CommandStatus::Ok);
    f.command(PlaybackState::Stopped);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.position() == 0us);
}

TEST_CASE("the tone is heard right after a load and after a seek", "[playback][switch][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::None, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.finish();
    REQUIRE(f.audio->state() == PlaybackState::Playing);
    CHECK(heard(f));

    REQUIRE(f.playback->seek(10s) == CommandStatus::Ok);
    f.finish();
    CHECK(heard(f));
}

TEST_CASE("a new queue doesn't claim the song on its way out", "[playback][switch][queue]") {
    SongFixture f({song(1), song(2)}, 1);
    REQUIRE(f.playback->current_track().queue_index == 1);
    SECTION("Load") { REQUIRE(f.playback->load(song(3)) == CommandStatus::Ok); }
    SECTION("Replace") {
        REQUIRE(f.playback->replace(list_of({song(3), song(4)}, 0)) == CommandStatus::Ok);
    }
    CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
    f.playback->tick();
    CHECK(f.playback->current_track().queue_index == 0);
}

TEST_CASE("a Stop right after the first load holds for the next one", "[playback][switch]") {
    Fixture f(PlaybackSetup{.first = TrackSource::None, .tone_length = 0s, .has_output = false});
    REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
    f.command(PlaybackState::Stopped);
    f.playback->tick();
    REQUIRE(f.playback->load(song(2)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.audio->state() == PlaybackState::Stopped);
}

TEST_CASE("a queue with no room left refuses more and stays as it was", "[playback][queue]") {
    AutoplayFixture f(std::vector<QueueItem>(am::common::kMaxQueueItems, song(1)));
    CHECK(f.playback->append(std::array{song(2)}) == CommandStatus::Failed);
    CHECK(f.playback->add_similar(Ids{2}) == 0);
    CHECK(f.playback->queue().size() == am::common::kMaxQueueItems);
}

TEST_CASE("autoplay turned off and on asks again for the same song", "[playback][autoplay]") {
    AutoplayFixture f({song(1)});
    f.hear();
    REQUIRE(f.similar_asked.size() == 1);
    CHECK(f.playback->set_autoplay(false));
    CHECK(f.playback->set_autoplay(true));
    f.playback->tick();
    CHECK(f.similar_asked.size() == 2);
}

TEST_CASE("the page gets in only once presses have settled", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.playback->let_page_play_on(true);
    f.advance(10s);
    for (int press = 0; press < 3; ++press) {
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
    }
    REQUIRE(f.playback->settling());
    CHECK_FALSE(page_writes(*f.audio, 0.0f));
    f.calls.clear();
    f.next_songs.clear();

    f.advance(am::daemon::kSettleTime);
    f.playback->tick();
    CHECK_FALSE(f.playback->settling());
    CHECK(page_writes(*f.audio, 0.5f));
    CHECK(f.called("sync_outputs"));
    // The load said what comes next, so it isn't sent again.
    REQUIRE(f.playback->append(std::array{song(11)}) == CommandStatus::Ok);
    CHECK(f.next_songs.empty());
}

TEST_CASE("a song that ends right after a burst of presses loads the next at once",
          "[playback][settle]") {
    SongFixture f(ten_songs(), 5, true);
    (void)f.playback->set_repeat(RepeatMode::All);
    std::function<void()> press;
    SECTION("Previous") {
        press = [&f] { REQUIRE(f.playback->press_previous() == CommandStatus::Ok); };
    }
    SECTION("Remove") {
        press = [&f] {
            REQUIRE(f.playback->remove(f.playback->queue().index(), revision(f)) ==
                    CommandStatus::Ok);
        };
    }
    SECTION("a pick from the queue") {
        press = [&f] {
            const std::size_t next = f.playback->queue().index() + 1;
            REQUIRE(f.playback->play_from_queue(next, revision(f)) == CommandStatus::Ok);
        };
    }
    SECTION("Next that wraps round") {
        REQUIRE(f.playback->play_from_queue(8, revision(f)) == CommandStatus::Ok);
        press = [&f] { REQUIRE(f.playback->press_next().status == CommandStatus::Ok); };
    }
    f.advance(10s);
    for (int i = 0; i < 2; ++i) {
        press();
        f.playback->tick();
    }
    REQUIRE(f.playback->settling());

    f.songs_requested.clear();
    f.playback->next_or_stop();
    f.playback->tick();
    CHECK_FALSE(f.playback->settling());
    CHECK(f.songs_requested.size() == 1);
}
