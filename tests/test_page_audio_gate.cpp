// What CEF's audio does to the position and the sound while songs load (#712), with AudioPath and
// the packets PageClient (cef_host.cpp) would pass on.

#include "daemon/cef_host/page_audio_gate.hpp"

#include "daemon/audio_engine/audio_path.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace {

using am::audio::AudioPath;
using am::audio::Silence;
using am::common::PlaybackState;
using am::daemon::PageAudioGate;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;

constexpr std::uint32_t kRate = 48000;
constexpr std::size_t kPacket = AudioPath::kPacketFrames;
constexpr float kOldSong = 0.3F;
constexpr float kNewSong = 0.4F;

PageEvent event_of(PageEventKind kind) {
    PageEvent event;
    event.kind = kind;
    return event;
}

PageEvent state_event(PlaybackState state) {
    PageEvent event = event_of(PageEventKind::State);
    event.state = state;
    return event;
}

struct Page {
    std::unique_ptr<AudioPath> audio = std::make_unique<AudioPath>(kRate);
    PageAudioGate gate;
    std::vector<float> out = std::vector<float>(kPacket * AudioPath::kChannels);

    Page() { gate.page_shows(false); }

    void says(PlaybackState state) { gate.on_event(state_event(state)); }

    // Sends `packets` and plays as much. Returns the frames that got in.
    std::size_t sends(float level, int packets = 1) {
        const std::vector<float> samples(kPacket, level);
        const std::array<const float*, AudioPath::kChannels> channels{samples.data(),
                                                                      samples.data()};
        std::size_t written = 0;
        for (int i = 0; i < packets; ++i) {
            written += audio->write_planar(channels, kPacket,
                                           gate.lets_silence_in() ? Silence::Keep : Silence::Skip);
            audio->render(out);
        }
        return written;
    }

    // As Playback lets the page back in after a switch, and PageClient after a seek.
    void waits_for_silence(std::uint64_t position = 0) const {
        audio->let_page_write(false);
        audio->let_page_write_after_silence();
        audio->set_position_frames(position);
    }
};

} // namespace

TEST_CASE("silence is let in only while the player page says it plays", "[page_audio_gate]") {
    PageAudioGate gate;
    CHECK_FALSE(gate.lets_silence_in());
    gate.page_shows(false);
    CHECK_FALSE(gate.lets_silence_in());

    for (const auto kind : {PageEventKind::Ready, PageEventKind::Track, PageEventKind::Ended,
                            PageEventKind::Error, PageEventKind::Similar, PageEventKind::SignIn,
                            PageEventKind::SignInPage, PageEventKind::UserToken}) {
        gate.on_event(event_of(kind));
        CHECK_FALSE(gate.lets_silence_in());
    }
    for (const auto state :
         {PlaybackState::Buffering, PlaybackState::Paused, PlaybackState::Stopped}) {
        gate.on_event(state_event(PlaybackState::Playing));
        CHECK(gate.lets_silence_in());
        gate.on_event(state_event(state));
        CHECK_FALSE(gate.lets_silence_in());
    }
}

TEST_CASE("am:ended doesn't keep silence out, for songs that join", "[page_audio_gate]") {
    PageAudioGate gate;
    gate.page_shows(false);
    gate.on_event(state_event(PlaybackState::Playing));
    gate.on_event(event_of(PageEventKind::Ended));
    CHECK(gate.lets_silence_in());
}

TEST_CASE("a film's silence is let in once its page shows, not while the player page leaves",
          "[page_audio_gate]") {
    PageAudioGate gate;
    gate.page_leaves();
    CHECK_FALSE(gate.lets_silence_in());
    gate.page_shows(true);
    CHECK(gate.lets_silence_in());

    gate.page_leaves();
    CHECK_FALSE(gate.lets_silence_in());
    gate.page_shows(false);
    CHECK_FALSE(gate.lets_silence_in());
    gate.on_event(state_event(PlaybackState::Playing));
    CHECK(gate.lets_silence_in());

    gate.page_leaves();
    CHECK_FALSE(gate.lets_silence_in());
    gate.page_shows(true);
    CHECK(gate.lets_silence_in());
}

TEST_CASE("a song that loads for a while starts at 0:00, with its first packet",
          "[page_audio_gate]") {
    Page page;
    page.waits_for_silence();
    page.says(PlaybackState::Buffering);
    CHECK(page.sends(kOldSong, 8) == 0); // about 80 ms
    CHECK(page.sends(0.0F, 50) == 0);
    CHECK(page.audio->position_frames() == 0);

    page.says(PlaybackState::Playing);
    CHECK(page.sends(kNewSong) == kPacket);
}

TEST_CASE("the old song's last sound stays out when the new one says it plays before that",
          "[page_audio_gate]") {
    Page page;
    page.waits_for_silence();
    CHECK(page.sends(kOldSong, 2) == 0);
    page.says(PlaybackState::Playing);
    CHECK(page.sends(kOldSong, 6) == 0);
    CHECK(page.sends(0.0F) == kPacket);
    CHECK(page.sends(kNewSong) == kPacket);
}

TEST_CASE("sound that comes before the page says it plays isn't lost", "[page_audio_gate]") {
    Page page;
    page.waits_for_silence();
    page.says(PlaybackState::Buffering);
    CHECK(page.sends(0.0F, 3) == 0);
    CHECK(page.sends(kNewSong, 3) == 3 * kPacket);
}

TEST_CASE("sound that comes after the page says it stopped isn't lost", "[page_audio_gate]") {
    Page page;
    page.says(PlaybackState::Playing);
    CHECK(page.sends(kOldSong, 20) == 20 * kPacket);
    page.says(PlaybackState::Buffering);
    CHECK(page.sends(kOldSong, 8) == 8 * kPacket);
    CHECK(page.sends(0.0F, 50) == 0);
}

TEST_CASE("a silent start of a song counts as the song", "[page_audio_gate]") {
    Page page;
    page.says(PlaybackState::Playing);
    CHECK(page.sends(0.0F, 20) == 20 * kPacket);
    CHECK(page.audio->position_frames() > 0);
}

TEST_CASE("a seek that loads the song again keeps its position meanwhile", "[page_audio_gate]") {
    constexpr std::uint64_t kTarget = std::uint64_t{kRate} * 60;
    Page page;
    page.says(PlaybackState::Playing);
    page.audio->set_state(PlaybackState::Paused);
    page.sends(kOldSong, 4);
    page.says(PlaybackState::Paused);
    page.waits_for_silence(kTarget);
    page.audio->set_state(PlaybackState::Playing);

    CHECK(page.sends(kOldSong, 4) == 0);
    CHECK(page.sends(0.0F, 50) == 0);
    CHECK(page.audio->position_frames() == kTarget);

    page.says(PlaybackState::Playing);
    CHECK(page.sends(kNewSong) == kPacket);
}

TEST_CASE("a reload or renderer crash keeps silence out until the page plays again",
          "[page_audio_gate]") {
    Page page;
    page.says(PlaybackState::Playing);
    CHECK(page.gate.lets_silence_in());

    page.gate.page_leaves();
    CHECK_FALSE(page.gate.lets_silence_in());
    CHECK(page.sends(0.0F, 20) == 0);
    CHECK(page.audio->position_frames() == 0);

    page.gate.page_shows(false);
    CHECK_FALSE(page.gate.lets_silence_in());
    CHECK(page.sends(0.0F, 20) == 0);
    CHECK(page.audio->position_frames() == 0);

    page.says(PlaybackState::Playing);
    CHECK(page.gate.lets_silence_in());
    CHECK(page.sends(kNewSong) == kPacket);

    page.gate.page_shows(true);
    CHECK(page.gate.lets_silence_in());
    page.gate.page_leaves();
    CHECK_FALSE(page.gate.lets_silence_in());
    page.gate.page_shows(true);
    CHECK(page.gate.lets_silence_in());
}

TEST_CASE("Silence::Skip handles zero-frame, partial, and non-audible packets",
          "[page_audio_gate]") {
    Page page;
    page.waits_for_silence();

    const std::array<float, 1> zero{0.0F};
    const std::array<const float*, AudioPath::kChannels> zero_channels{zero.data(), zero.data()};
    CHECK(page.audio->write_planar(zero_channels, 0, Silence::Skip) == 0);
    // A zero-frame packet must not end the wait for silence.
    CHECK(page.sends(kOldSong) == 0);
    // A real silent packet ends the wait while still being skipped.
    CHECK(page.sends(0.0F) == 0);

    // Partial packet with sound on one channel is written.
    constexpr std::size_t kPartial = 17;
    std::array<float, kPartial> left{};
    std::array<float, kPartial> right{};
    right[kPartial - 1] = kNewSong;
    const std::array<const float*, AudioPath::kChannels> partial{left.data(), right.data()};
    CHECK(page.audio->write_planar(partial, kPartial, Silence::Skip) == kPartial);

    // Denormal and NaN packets count as silent and are skipped.
    const std::array<float, 4> denormal{std::numeric_limits<float>::denorm_min(), 0.0F, 0.0F, 0.0F};
    const std::array<const float*, AudioPath::kChannels> denormal_channels{denormal.data(),
                                                                           denormal.data()};
    CHECK(page.audio->write_planar(denormal_channels, denormal.size(), Silence::Skip) == 0);

    const std::array<float, 4> nans{std::numeric_limits<float>::quiet_NaN(), 0.0F, 0.0F, 0.0F};
    const std::array<const float*, AudioPath::kChannels> nan_channels{nans.data(), nans.data()};
    CHECK(page.audio->write_planar(nan_channels, nans.size(), Silence::Skip) == 0);
}
