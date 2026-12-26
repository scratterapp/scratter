#pragma once

#include "common/telemetry_shm.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>

namespace am::client {

// The range the strip shows. Over the full 96 dB every bar looked about as tall as the next; loud
// masters run about 10 dB hotter than the test film, hence the headroom.
inline constexpr float kSpectrumBottomDb = -66.0f;
inline constexpr float kSpectrumTopDb = -6.0f;

[[nodiscard]] constexpr float bar_fraction(float db) noexcept {
    return std::clamp((db - kSpectrumBottomDb) / (kSpectrumTopDb - kSpectrumBottomDb), 0.0f, 1.0f);
}

static_assert(bar_fraction(kSpectrumBottomDb) == 0.0f);
static_assert(bar_fraction(-96.0f) == 0.0f);
static_assert(bar_fraction(-36.0f) == 0.5f);
static_assert(bar_fraction(kSpectrumTopDb) == 1.0f);
static_assert(bar_fraction(0.0f) == 1.0f);

[[nodiscard]] constexpr bool
spectrum_at_rest(const std::array<float, common::kFftBandCount>& bands_db) noexcept {
    return std::ranges::all_of(bands_db, [](float db) { return bar_fraction(db) == 0.0f; });
}

static_assert([] {
    std::array<float, common::kFftBandCount> quiet{};
    quiet.fill(-96.0f);
    return spectrum_at_rest(quiet);
}());
static_assert([] {
    std::array<float, common::kFftBandCount> faint{};
    faint.fill(kSpectrumBottomDb - 1.0f);
    return spectrum_at_rest(faint);
}());
static_assert([] {
    std::array<float, common::kFftBandCount> one{};
    one.fill(-96.0f);
    one[10] = -30.0f;
    return !spectrum_at_rest(one);
}());

void draw_spectrum(ImDrawList& draw, ImVec2 min, ImVec2 max,
                   const std::array<float, common::kFftBandCount>& bands_db, float alpha = 1.0f);

} // namespace am::client
