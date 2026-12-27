#include "daemon/cef_host/page_audio_gate.hpp"

#include "daemon/audio_engine/audio_path.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace {

using am::audio::AudioPath;
using am::common::PlaybackState;
using am::daemon::PageAudioGate;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;

constexpr std::uint32_t kRate = 48000;
constexpr std::size_t kBufferFrames = 512;

PageEvent state_event(PlaybackState state) {
    PageEvent event;
    event.kind = PageEventKind::State;
    event.state = state;
    return event;
}

PageEvent event_of(PageEventKind kind) {
    PageEvent event;
    event.kind = kind;
    return event;
}

// Mirrors PageClient::OnAudioStreamPacket().
std::size_t deliver(PageAudioGate& gate, AudioPath& audio, float level, std::size_t frames) {
    const auto action = gate.packet();
    if (action == PageAudioGate::Packet::Drop) {
        return 0;
    }
    if (action == PageAudioGate::Packet::WriteFresh) {
        audio.page_stream_started();
    }
    const std::vector<float> samples(frames, level);
    const std::array<const float*, AudioPath::kChannels> channels{samples.data(), samples.data()};
    return audio.write_planar(channels, frames);
}

void render_buffers(AudioPath& audio, int count) {
    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    for (int i = 0; i < count; ++i) {
        audio.render(out);
    }
}

} // namespace

TEST_CASE("the player page starts closed until am:state playing arrives", "[page_audio_gate]") {
    PageAudioGate gate;
    CHECK(gate.packet() == PageAudioGate::Packet::Drop);

    gate.on_page(true);
    CHECK(gate.packet() == PageAudioGate::Packet::Drop);

    for (const auto kind : {PageEventKind::Ready, PageEventKind::Track, PageEventKind::Ended,
                            PageEventKind::Error, PageEventKind::Similar, PageEventKind::SignIn,
                            PageEventKind::SignInPage, PageEventKind::UserToken}) {
        gate.on_event(event_of(kind));
        CHECK(gate.packet() == PageAudioGate::Packet::Drop);
    }

    gate.on_event(state_event(PlaybackState::Buffering));
    CHECK(gate.packet() == PageAudioGate::Packet::Drop);
    gate.on_event(state_event(PlaybackState::Paused));
    CHECK(gate.packet() == PageAudioGate::Packet::Drop);
    gate.on_event(state_event(PlaybackState::Stopped));
    CHECK(gate.packet() == PageAudioGate::Packet::Drop);

    gate.on_event(state_event(PlaybackState::Playing));
    CHECK(gate.packet() == PageAudioGate::Packet::WriteFresh);
    CHECK(gate.packet() == PageAudioGate::Packet::Write);
    // Repeated playing events do not reset the silence wait again.
    gate.on_event(state_event(PlaybackState::Playing));
    CHECK(gate.packet() == PageAudioGate::Packet::Write);
}

TEST_CASE("am:ended keeps the gate open for a gapless transition", "[page_audio_gate]") {
    PageAudioGate gate;
    gate.on_page(true);
    gate.on_event(state_event(PlaybackState::Playing));
    REQUIRE(gate.packet() == PageAudioGate::Packet::WriteFresh);

    gate.on_event(event_of(PageEventKind::Ended));
    CHECK(gate.packet() == PageAudioGate::Packet::Write);
}

TEST_CASE("test films stay open and switching back to the player closes the gate",
          "[page_audio_gate]") {
    PageAudioGate gate;
    gate.on_page(false);
    CHECK(gate.packet() == PageAudioGate::Packet::WriteFresh);
    CHECK(gate.packet() == PageAudioGate::Packet::Write);

    gate.on_page(true);
    CHECK(gate.packet() == PageAudioGate::Packet::Drop);
}

TEST_CASE("silence sent while a song loads does not advance position", "[page_audio_gate]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    PageAudioGate gate;
    gate.on_page(true);

    // Switch from a playing song: AudioPath waits for silence, then the page reloads.
    audio->let_page_write(false);
    audio->let_page_write_after_silence();
    audio->set_position_frames(0);
    audio->set_state(PlaybackState::Playing);

    constexpr int kLoadBuffers = 50; // ~533 ms of silent packets during load
    for (int i = 0; i < kLoadBuffers; ++i) {
        CHECK(deliver(gate, *audio, 0.0f, kBufferFrames) == 0);
        render_buffers(*audio, 1);
    }
    CHECK(audio->position_frames() == 0);

    // Once the page starts playing, the first loud packet goes straight in without losing 250 ms.
    gate.on_event(state_event(PlaybackState::Playing));
    CHECK(deliver(gate, *audio, 0.4f, kBufferFrames) == kBufferFrames);
}

TEST_CASE("a silent intro after am:state playing still advances position", "[page_audio_gate]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    PageAudioGate gate;
    gate.on_page(true);
    gate.on_event(state_event(PlaybackState::Playing));
    audio->set_position_frames(0);
    audio->set_state(PlaybackState::Playing);

    constexpr int kIntroBuffers = 20;
    for (int i = 0; i < kIntroBuffers; ++i) {
        CHECK(deliver(gate, *audio, 0.0f, kBufferFrames) == kBufferFrames);
        render_buffers(*audio, 1);
    }
    CHECK(audio->position_frames() > 0);
}

TEST_CASE("silence sent during a reload seek keeps position at the target", "[page_audio_gate]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    PageAudioGate gate;
    gate.on_page(true);
    gate.on_event(state_event(PlaybackState::Playing));
    REQUIRE(gate.packet() == PageAudioGate::Packet::WriteFresh);

    // Seek pauses, drops old sound, and sets the target position while the page reloads.
    gate.on_event(state_event(PlaybackState::Paused));
    audio->let_page_write(false);
    audio->let_page_write_after_silence();
    constexpr std::uint64_t kTarget = std::uint64_t{kRate} * 60;
    audio->set_position_frames(kTarget);
    audio->set_state(PlaybackState::Playing);

    for (int i = 0; i < 50; ++i) {
        CHECK(deliver(gate, *audio, 0.0f, kBufferFrames) == 0);
        render_buffers(*audio, 1);
    }
    CHECK(audio->position_frames() == kTarget);

    gate.on_event(state_event(PlaybackState::Playing));
    CHECK(deliver(gate, *audio, 0.4f, kBufferFrames) == kBufferFrames);
}
