// The daemon's half of seek_pauses.test.js: Playback, AudioPath and PageSession, wired together as
// main_daemon.cpp does, on a clock that only moves when the test says so. Reads one command per
// line, and answers each with the scripts for the page and then what is heard.

#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/sine_generator.hpp"
#include "daemon/cef_host/page_scripts.hpp"
#include "daemon/cef_host/page_session.hpp"
#include "daemon/playback.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::audio::AudioPath;
using am::common::CommandStatus;
using am::common::PlaybackState;
using am::common::QueueItem;
using am::common::TrackSource;
using am::daemon::PageEvent;
using am::daemon::PageVerdict;
using am::daemon::Playback;

constexpr std::uint32_t kRate = 48000;
// The daemon's tick while something plays.
constexpr std::chrono::milliseconds kStep = 10ms;
constexpr std::size_t kStepFrames = kRate / 100;

struct FakeBrowser {
    std::vector<PageEvent> events;

    static void run(const std::string& script) { std::printf("js %s\n", script.c_str()); }
    static void navigate(const std::string& url) { std::printf("navigate %s\n", url.c_str()); }
    static void reload(const std::string& url) { std::printf("reload %s\n", url.c_str()); }
    void hand_over(PageEvent event) { events.push_back(std::move(event)); }
};

class Driver {
  public:
    Driver() {
        playback_.emplace(*audio_, sine_,
                          am::daemon::PlaybackSetup{.first = TrackSource::None, .has_output = true},
                          hooks());
        (void)page_.opening(am::daemon::kPlayerUrl);
        page_.set_setup(am::daemon::configure_script("developer-token").value_or(""));
        page_.set_user_token(am::daemon::user_token_script("user-token").value_or(""));
        page_.page_loaded(am::daemon::kPlayerUrl, clock_);
    }

    [[nodiscard]] bool command(const std::string& line) {
        std::istringstream in(line);
        std::string name;
        in >> name;
        CommandStatus status = CommandStatus::Ok;
        if (name == "queue") {
            am::common::QueueList list{};
            for (std::uint64_t id = 0; in >> id;) {
                list.items.push_back(
                    QueueItem{.catalog_id = id, .source = TrackSource::Catalog, .reserved = {}});
            }
            status = playback_->replace(list);
            publish();
        } else if (name == "seek") {
            std::int64_t millis = 0;
            in >> millis;
            status = playback_->seek(std::chrono::milliseconds{millis});
            publish();
        } else if (name == "play" || name == "pause") {
            if (playback_->set_state(name == "play" ? PlaybackState::Playing
                                                    : PlaybackState::Paused)) {
                publish();
            }
        } else if (name == "repeat-one") {
            (void)playback_->set_repeat(am::common::RepeatMode::One);
        } else if (name.starts_with("am:")) {
            std::string event = line;
            page_.page_line(event);
            for (PageEvent& each : std::exchange(browser_.events, {})) {
                on_page_event(each);
            }
        } else if (name == "step") {
            float level = 0.0f;
            in >> level;
            step(level);
        } else {
            return false;
        }
        std::printf("done %s %s %.6f %lld %llu\n", status == CommandStatus::Ok ? "ok" : "refused",
                    playback_->state() == PlaybackState::Playing  ? "playing"
                    : playback_->state() == PlaybackState::Paused ? "paused"
                                                                  : "stopped",
                    static_cast<double>(heard_),
                    static_cast<long long>(audio_->position_micros() / 1000),
                    static_cast<unsigned long long>(playback_->song_id()));
        return std::fflush(stdout) == 0;
    }

  private:
    am::daemon::PlaybackHooks hooks() {
        return {
            .prepare_page = [](TrackSource) { return CommandStatus::Ok; },
            .drop_page_events = [this] { browser_.events.clear(); },
            .show_page = [this](TrackSource) { page_.show_player(); },
            .request_song =
                [this](std::uint64_t id, std::uint64_t load, bool) {
                    page_.load_song(
                        am::daemon::load_song_script(id, load, playback_->next_song_id()));
                    playback_->page_asked();
                },
            .next_song_changed =
                [this](std::uint64_t next) {
                    page_.set_next_song(am::daemon::load_song_script(playback_->song_id(),
                                                                     playback_->song_load(), next),
                                        am::daemon::next_song_script(next));
                },
            .find_similar = nullptr,
            .ask_station = nullptr,
            .drop_station = nullptr,
            .station_done = nullptr,
            .seek_page =
                [this](std::chrono::microseconds to) { page_.seek(am::daemon::seek_script(to)); },
            .sync_outputs = [this] { sync_outputs(); },
            .tick_soon = nullptr,
            .switched = [this] { sync_outputs(); },
            .seeked = [this] { sync_outputs(); },
            .stopped_itself = [this] { publish(); },
            .reload_page = [this] { page_.reload_now(); },
            .page_silent = nullptr,
            .problem_changed = nullptr,
            .now = [this] { return clock_; },
            .wall_now = nullptr,
        };
    }

    void sync_outputs() {
        const bool page_plays =
            am::daemon::uses_page(playback_->source()) && !playback_->settling();
        const PlaybackState state = page_plays ? audio_->state() : PlaybackState::Stopped;
        if (page_state_ == state) {
            return;
        }
        page_state_ = state;
        page_.set_state_script(state == PlaybackState::Playing  ? "amPlay()"
                               : state == PlaybackState::Paused ? "amPause()"
                                                                : "amStop()");
    }

    void publish() {
        playback_->after_state_change();
        sync_outputs();
    }

    void on_page_event(PageEvent& event) {
        playback_->page_heard();
        switch (playback_->judge(event)) {
        case PageVerdict::Ignore:
            return;
        case PageVerdict::TakeTrack:
            playback_->take_song(std::move(event.track));
            publish();
            return;
        case PageVerdict::PlayNext:
            playback_->song_ended();
            return;
        case PageVerdict::Skip:
            playback_->next_or_stop();
            return;
        case PageVerdict::Retry:
            playback_->retry_song();
            return;
        case PageVerdict::Stop:
            playback_->stop_song();
            return;
        case PageVerdict::WaitForConnection:
            playback_->wait_for_connection();
            return;
        case PageVerdict::AddSimilar: // nothing here turns autoplay on, or asks for a station
        case PageVerdict::TakeStation:
            return;
        }
    }

    // One tick's worth of the page's sound, `level` throughout, or none at 0.
    void step(float level) {
        if (level != 0.0f) {
            std::array<float, kStepFrames> samples{};
            samples.fill(level);
            const std::array<const float*, AudioPath::kChannels> channels{samples.data(),
                                                                          samples.data()};
            (void)audio_->write_planar(channels, kStepFrames);
        }
        std::array<float, kStepFrames * AudioPath::kChannels> out{};
        audio_->render(out);
        heard_ = out.back();
        clock_ += kStep;
        playback_->tick();
    }

    std::chrono::steady_clock::time_point clock_{1h};
    std::unique_ptr<AudioPath> audio_ = std::make_unique<AudioPath>(kRate);
    am::audio::SineGenerator sine_{kRate};
    FakeBrowser browser_;
    am::daemon::PageSession<FakeBrowser> page_{browser_};
    std::optional<PlaybackState> page_state_;
    std::optional<Playback> playback_;
    float heard_ = 0.0f;
};

} // namespace

int main() {
    Driver driver;
    for (std::string line; std::getline(std::cin, line);) {
        if (!driver.command(line)) {
            std::fprintf(stderr, "seek_driver: can't do \"%s\"\n", line.c_str());
            return 1;
        }
    }
    return 0;
}
