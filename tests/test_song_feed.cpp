// SongFeed (daemon/native_player/song_feed.hpp) on the real AudioPath, with a made-up clock.

#include "daemon/native_player/song_feed.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace {

using am::audio::AudioPath;
using am::daemon::SongFeed;
using namespace std::chrono_literals;

constexpr std::uint32_t kRate = 48000;
constexpr std::size_t kQuantum = 1024; // what a sound card asks for at once

struct Fixture {
    explicit Fixture(std::uint32_t rate = kRate) : audio(std::make_unique<AudioPath>(rate)) {}

    std::size_t write(std::size_t frames = 100'000) {
        const std::span all(sound);
        return feed.write(all.first(frames), all.first(frames), now);
    }

    void render() const {
        std::vector<float> out(kQuantum * AudioPath::kChannels);
        audio->render(out);
    }

    std::unique_ptr<AudioPath> audio;
    SongFeed feed{*audio};
    std::vector<float> sound = std::vector<float>(100'000, 0.25f);
    SongFeed::Clock::time_point now{};
};

// The drift after `seconds` of a sound card taking buffers while the feed is woken every 10 ms.
float drift_after(std::uint32_t rate, int seconds) {
    Fixture f(rate);
    const auto buffer = std::chrono::nanoseconds(1'000'000'000LL * kQuantum / rate);
    auto next_buffer = f.now + buffer;
    const auto end = f.now + std::chrono::seconds(seconds);
    while (f.now < end) {
        f.write();
        f.now += 10ms;
        while (next_buffer <= f.now) {
            f.render();
            next_buffer += buffer;
        }
    }
    // It did play all that time.
    CHECK(f.audio->position_frames() > std::uint64_t{rate} * static_cast<unsigned>(seconds - 1));
    CHECK(f.audio->late_buffers() == 0);
    CHECK(f.audio->dropped_frames() == 0);
    return f.audio->drift_ppm();
}

} // namespace

TEST_CASE("the feed writes a target's worth at once, then by the clock", "[song_feed]") {
    Fixture f;
    const std::size_t target = f.audio->target_frames();
    CHECK(f.write() == target);
    CHECK(f.write() == 0);
    f.now += 10ms;
    CHECK(f.write() == kRate / 100);
}

TEST_CASE("what is due and didn't fit in one write goes with the next", "[song_feed]") {
    Fixture f;
    const std::size_t target = f.audio->target_frames();
    CHECK(f.write(100) == 100);
    CHECK(f.write() == target - 100);
}

TEST_CASE("the time a song doesn't play isn't made up afterwards", "[song_feed]") {
    Fixture f;
    f.write();
    f.feed.stop();
    f.render();
    f.now += 1h;
    // What the ring still holds counts towards the target.
    CHECK(f.write() == kQuantum);
}

TEST_CASE("a ring that ran dry is filled again at once", "[song_feed]") {
    Fixture f;
    const std::size_t target = f.audio->target_frames();
    f.write();
    for (int i = 0; i < 5; ++i) {
        f.render();
    }
    REQUIRE(f.audio->free_frames() == f.audio->capacity_frames());
    CHECK(f.write() == target);
}

TEST_CASE("after a stall the ring gets no more than a target's worth", "[song_feed]") {
    Fixture f;
    f.write();
    f.render();
    f.now += 300ms;
    CHECK(f.write() == f.audio->target_frames());
}

// [slow]: as the tone's in test_audio_path.cpp (#85).
TEST_CASE("on a 48 kHz sink the drift stays near zero", "[song_feed][slow]") {
    CHECK(std::abs(drift_after(48000, 300)) < 20.0f);
}

TEST_CASE("on a 44.1 kHz sink the drift stays near zero", "[song_feed][slow]") {
    CHECK(std::abs(drift_after(44100, 300)) < 20.0f);
}
