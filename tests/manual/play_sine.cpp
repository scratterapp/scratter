// Plays a sine through the ring and sink and counts underruns (#19, #14); needs speakers, so not in
// ctest.

#include "audio_sink.hpp"
#include "common/spsc_ring_buffer.hpp"
#include "realtime.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <numbers>
#include <span>
#include <string_view>
#include <system_error>
#include <thread>

namespace {

constexpr std::size_t kCapacityFrames = 16384;
constexpr std::size_t kTargetFrames = 4096;
constexpr std::size_t kPacketFrames = 512;
constexpr std::uint32_t kSampleRate = 48000;
constexpr float kFrequency = 440.0f;
constexpr float kVolume = 0.2f;

using RingBuffer = am::common::LockFreeSpscAudioBuffer<float, kCapacityFrames, 2>;

struct SineGenerator {
    float phase = 0.0f;
    float step = 2.0f * std::numbers::pi_v<float> * kFrequency / static_cast<float>(kSampleRate);

    void fill(std::span<float> out) {
        for (std::size_t i = 0; i + 1 < out.size(); i += 2) {
            const float sample = kVolume * std::sin(phase);
            out[i] = sample;
            out[i + 1] = sample;
            phase += step;
            if (phase >= 2.0f * std::numbers::pi_v<float>) {
                phase -= 2.0f * std::numbers::pi_v<float>;
            }
        }
    }
};

std::size_t top_up(RingBuffer& ring, SineGenerator& sine) {
    auto space = ring.reserve_write(kCapacityFrames);
    const std::size_t filled = kCapacityFrames - space.frames_reserved;
    if (filled >= kTargetFrames) {
        return 0;
    }
    const std::size_t frames = std::min(kTargetFrames - filled, kPacketFrames);
    const std::size_t first = std::min(frames * 2, space.first.size());
    sine.fill(space.first.first(first));
    sine.fill(space.second.first(frames * 2 - first));
    ring.commit_write(frames);
    return frames;
}

} // namespace

int main(int argc, char** argv) {
    int seconds = 10;
    if (argc > 1) {
        const std::string_view arg = argv[1];
        const auto [end, error] = std::from_chars(arg.data(), arg.data() + arg.size(), seconds);
        if (error != std::errc{} || end != arg.data() + arg.size() || seconds < 1) {
            std::fprintf(stderr, "usage: %s [seconds]\n", argv[0]);
            return 2;
        }
    }

    auto ring = std::make_unique<RingBuffer>();
    const std::span<const std::byte> ring_bytes(reinterpret_cast<const std::byte*>(ring.get()),
                                                sizeof(RingBuffer));
    if (auto locked = am::pal::lock_memory(ring_bytes); !locked) {
        std::printf("warning: couldn't lock the ring buffer in RAM: %s\n",
                    locked.error().message().c_str());
    }

    SineGenerator sine;
    while (top_up(*ring, sine) > 0) {
    }

    std::atomic<std::size_t> late{0};
    std::atomic<std::size_t> buffers{0};

    auto sink = am::pal::AudioSink::open(
        {.sample_rate_hz = kSampleRate, .channels = 2}, [&](std::span<float> out) noexcept {
            const std::size_t wanted = out.size() / 2;
            auto in = ring->reserve_read(wanted);
            std::ranges::copy(in.first, out.begin());
            std::ranges::copy(in.second,
                              out.begin() + static_cast<std::ptrdiff_t>(in.first.size()));
            ring->commit_read(in.frames_reserved);
            if (in.frames_reserved < wanted) {
                std::ranges::fill(out.subspan(in.frames_reserved * 2), 0.0f);
                late.fetch_add(1, std::memory_order_relaxed);
            }
            buffers.fetch_add(1, std::memory_order_relaxed);
        });
    if (!sink) {
        std::printf("couldn't open the audio sink: %s\n", sink.error().message().c_str());
        return 1;
    }
    std::printf("playing %g Hz at %u Hz for %d s\n", static_cast<double>(kFrequency),
                sink->format().sample_rate_hz, seconds);

    if (auto started = sink->start(); !started) {
        std::printf("couldn't start: %s\n", started.error().message().c_str());
        return 1;
    }

    const auto started_at = std::chrono::steady_clock::now();
    const auto end = started_at + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < end) {
        while (top_up(*ring, sine) > 0) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    if (auto stopped = sink->stop(); !stopped) {
        std::printf("couldn't stop: %s\n", stopped.error().message().c_str());
    }
    const std::chrono::duration<double> played = std::chrono::steady_clock::now() - started_at;
    (void)am::pal::unlock_memory(ring_bytes);

    std::printf("%.1f s played, %zu buffers, %zu late\n", played.count(), buffers.load(),
                late.load());
    return late.load() == 0 ? 0 : 2;
}
