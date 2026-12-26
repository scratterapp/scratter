// CPU cost of one spectrum update (#40): spectrum_fft [updates]

#include "bench_args.hpp"
#include "daemon/audio_engine/spectrum.hpp"
#include "daemon/audio_engine/sine_generator.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <vector>

namespace {

using am::audio::SpectrumAnalyzer;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kSampleRate = 48000;
constexpr std::size_t kNewSamples = kSampleRate * SpectrumAnalyzer::kUpdateMillis / 1000;

} // namespace

int main(int argc, char** argv) {
    const std::optional<long> arg = am::bench::positive_arg_or(argc, argv, 20000L);
    if (!arg) {
        std::fprintf(stderr, "usage: %s [updates]\n", argv[0]);
        return 2;
    }
    const long updates = *arg;

    am::audio::SineGenerator sine(kSampleRate);
    std::vector<float> stereo(kNewSamples * 2);
    sine.fill(stereo);
    std::vector<float> mono(kNewSamples);
    for (std::size_t i = 0; i < kNewSamples; ++i) {
        mono[i] = (stereo[2 * i] + stereo[2 * i + 1]) * 0.5f;
    }

    const auto analyzer = std::make_unique<SpectrumAnalyzer>(kSampleRate);
    // Printed, so the work isn't optimized away.
    double checksum = 0.0;
    const auto started = Clock::now();
    for (long u = 0; u < updates; ++u) {
        analyzer->push(mono);
        analyzer->analyze();
        checksum += static_cast<double>(analyzer->bands()[static_cast<std::size_t>(u) % 64]);
    }
    const std::chrono::duration<double, std::micro> took = Clock::now() - started;

    const double each = took.count() / static_cast<double>(updates);
    const double per_second = 1000.0 / SpectrumAnalyzer::kUpdateMillis;
    std::printf("%ld updates took %.1f ms: %.2f us each, %.3f%% of one core at %.0f a second\n",
                updates, took.count() / 1000.0, each, each * per_second / 1e4, per_second);
    std::printf("checksum %.3f\n", checksum);
    return 0;
}
