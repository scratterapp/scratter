#pragma once

// Writes a song's sound into the AudioPath at the speed it plays (#187): a target's worth at
// once, then by the clock, as the tone is written. Topping the ring up instead would drive the
// drift controller to its clamp (#85).

#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/tone_pacer.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>

namespace am::daemon {

class SongFeed {
  public:
    using Clock = audio::TonePacer::Clock;

    explicit SongFeed(audio::AudioPath& audio) noexcept
        : audio_(audio), pacer_(audio.sample_rate_hz()) {}

    // As much of `left` and `right`, which are as long as each other, as is due at `now`. Returns
    // how many frames it took.
    std::size_t write(std::span<const float> left, std::span<const float> right,
                      Clock::time_point now) noexcept {
        const std::size_t target = audio_.target_frames();
        const std::size_t free = audio_.free_frames();
        const std::size_t held = audio_.capacity_frames() - free;
        // At the start, and after the ring ran dry, it's filled to the target at once.
        if (!pacer_.running() || held == 0) {
            pacer_.start(now);
            due_ = target - std::min(held, target);
        } else {
            // A stall isn't made up by more than a target's worth.
            due_ = std::min(due_ + pacer_.due(now), target);
        }
        const std::array<const float*, 2> channels{left.data(), right.data()};
        const std::size_t written =
            audio_.write_planar(channels, std::min({due_, free, left.size()}));
        due_ -= written;
        return written;
    }

    // Nothing falls due while the song doesn't play.
    void stop() noexcept { pacer_.stop(); }

  private:
    audio::AudioPath& audio_;
    std::size_t due_ = 0; // frames that fell due and haven't been written
    audio::TonePacer pacer_;
};

} // namespace am::daemon
