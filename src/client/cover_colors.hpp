#pragma once

// The colors behind the window in the Sleeve theme (#839): a cover's main colors, each near
// where it is on the cover, dark enough for white text. Mixed in OKLab, where equal steps
// look equal (https://bottosson.github.io/posts/oklab/).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace am::client {

struct OkLab {
    float light = 0.0f;
    float a = 0.0f;
    float b = 0.0f;

    friend bool operator==(const OkLab&, const OkLab&) = default;
};

using LinearRgb = std::array<float, 3>;

[[nodiscard]] inline OkLab to_oklab(const LinearRgb& rgb) {
    const auto [r, g, b] = rgb;
    const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    return {.light = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
            .a = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
            .b = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s};
}

// Below 0 or above 1 when no screen can show it.
[[nodiscard]] inline LinearRgb to_linear_rgb(const OkLab& color) {
    const auto cube = [](float v) { return v * v * v; };
    const float l = cube(color.light + 0.3963377774f * color.a + 0.2158037573f * color.b);
    const float m = cube(color.light - 0.1055613458f * color.a - 0.0638541728f * color.b);
    const float s = cube(color.light - 0.0894841775f * color.a - 1.2914855480f * color.b);
    return {4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s,
            -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s,
            -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s};
}

[[nodiscard]] inline float srgb_to_linear(float v) {
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

[[nodiscard]] inline float linear_to_srgb(float v) {
    const float in_range = std::clamp(v, 0.0f, 1.0f);
    return in_range <= 0.0031308f ? 12.92f * in_range
                                  : 1.055f * std::pow(in_range, 1.0f / 2.4f) - 0.055f;
}

// Where in the window each color sits, from 0 to 1 across and down.
struct ColorSpot {
    float x = 0.0f;
    float y = 0.0f;
};
inline constexpr std::array<ColorSpot, 8> kColorSpots{{{.x = 0.04f, .y = 0.08f},
                                                       {.x = 0.95f, .y = 0.10f},
                                                       {.x = 0.05f, .y = 0.92f},
                                                       {.x = 0.94f, .y = 0.90f},
                                                       {.x = 0.50f, .y = 0.02f},
                                                       {.x = 0.50f, .y = 1.00f},
                                                       {.x = 0.30f, .y = 0.50f},
                                                       {.x = 0.74f, .y = 0.50f}}};

// One for each of kColorSpots.
using CoverColors = std::array<OkLab, kColorSpots.size()>;

// How many pixels wide and high cover_colors() wants the cover.
inline constexpr std::size_t kColorSample = 40;
// Four bytes each: red, green, blue and one that isn't read.
using CoverSample = std::span<const std::uint8_t, kColorSample * kColorSample * 4>;

namespace detail {

[[nodiscard]] inline float apart_squared(const OkLab& p, const OkLab& q) {
    const float light = p.light - q.light;
    const float a = p.a - q.a;
    const float b = p.b - q.b;
    return light * light + a * a + b * b;
}

struct ColorGroups {
    std::vector<OkLab> colors;
    std::vector<std::size_t> group_of; // for each pixel

    void sort_into(std::span<const OkLab> pixels) {
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            std::size_t nearest = 0;
            for (std::size_t group = 1; group < colors.size(); ++group) {
                if (apart_squared(colors[group], pixels[i]) <
                    apart_squared(colors[nearest], pixels[i])) {
                    nearest = group;
                }
            }
            group_of[i] = nearest;
        }
    }
};

// K-means, with up to five colors: each starts at the pixel furthest from those before it.
[[nodiscard]] inline ColorGroups main_colors(std::span<const OkLab> pixels) {
    constexpr std::size_t kMostColors = 5;
    constexpr float kSameColor = 0.004f;
    constexpr int kRounds = 8;
    ColorGroups groups{.colors = {pixels[0]},
                       .group_of = std::vector<std::size_t>(pixels.size(), 0)};
    while (groups.colors.size() < kMostColors) {
        float furthest = 0.0f;
        std::size_t at = 0;
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            float nearest = apart_squared(groups.colors[0], pixels[i]);
            for (const OkLab& color : groups.colors) {
                nearest = std::min(nearest, apart_squared(color, pixels[i]));
            }
            if (nearest > furthest) {
                furthest = nearest;
                at = i;
            }
        }
        if (furthest < kSameColor) {
            break;
        }
        groups.colors.push_back(pixels[at]);
    }
    for (int round = 0; round < kRounds; ++round) {
        groups.sort_into(pixels);
        std::vector<OkLab> sums(groups.colors.size());
        std::vector<float> counts(groups.colors.size(), 0.0f);
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            OkLab& sum = sums[groups.group_of[i]];
            sum.light += pixels[i].light;
            sum.a += pixels[i].a;
            sum.b += pixels[i].b;
            counts[groups.group_of[i]] += 1.0f;
        }
        for (std::size_t group = 0; group < sums.size(); ++group) {
            if (const float count = counts[group]; count > 0.0f) {
                groups.colors[group] = {.light = sums[group].light / count,
                                        .a = sums[group].a / count,
                                        .b = sums[group].b / count};
            }
        }
    }
    return groups;
}

// Dark enough for white text, with what's light on the cover still lighter than what's dark.
[[nodiscard]] inline OkLab as_background(const OkLab& color) {
    constexpr float kLightest = 0.44f;
    const float light = kLightest * (0.36f + 0.64f * std::min(1.0f, color.light / 0.85f));
    const float chroma = std::hypot(color.a, color.b);
    if (chroma < 1e-4f) {
        return {.light = light};
    }
    // Reds look the strongest, so they get the least.
    const float hue = std::atan2(color.b, color.a);
    const float most = 0.155f - 0.035f * std::max(0.0f, std::cos(hue - 0.4f));
    const float wanted = std::min(chroma * 0.95f, most) / chroma;
    // Less color until a screen can show it. Cutting it off instead turns reds neon.
    for (int percent = 100; percent > 0; percent -= 5) {
        const float keep = wanted * static_cast<float>(percent) / 100.0f;
        const OkLab less{.light = light, .a = color.a * keep, .b = color.b * keep};
        const LinearRgb rgb = to_linear_rgb(less);
        if (std::ranges::min(rgb) >= 0.0f && std::ranges::max(rgb) <= 1.0f) {
            return less;
        }
    }
    return {.light = light};
}

} // namespace detail

// Each spot gets a color its part of the cover has much of; strong colors and ones not used
// yet go first.
[[nodiscard]] inline CoverColors cover_colors(CoverSample sample) {
    std::array<float, 256> linear{};
    for (std::size_t v = 0; v < linear.size(); ++v) {
        linear[v] = srgb_to_linear(static_cast<float>(v) / 255.0f);
    }
    std::vector<OkLab> pixels;
    pixels.reserve(kColorSample * kColorSample);
    for (std::size_t at = 0; at < sample.size(); at += 4) {
        pixels.push_back(
            to_oklab({linear[sample[at]], linear[sample[at + 1]], linear[sample[at + 2]]}));
    }
    const detail::ColorGroups groups = detail::main_colors(pixels);
    const std::size_t count = groups.colors.size();
    std::vector<float> share(count, 0.0f);
    for (const std::size_t group : groups.group_of) {
        share[group] += 1.0f / static_cast<float>(pixels.size());
    }

    constexpr auto kSide = static_cast<float>(kColorSample);
    constexpr float kReach = 0.34f;
    constexpr float kSpeck = 0.015f; // of the cover: too little to show
    CoverColors result{};
    std::vector<float> used(count, 0.0f);
    for (std::size_t spot = 0; spot < kColorSpots.size(); ++spot) {
        std::vector<float> close_by(count, 0.0f);
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            const std::size_t row = i / kColorSample;
            const float x = static_cast<float>(i % kColorSample) / kSide;
            const float y = static_cast<float>(row) / kSide;
            if (std::abs(x - kColorSpots[spot].x) < kReach &&
                std::abs(y - kColorSpots[spot].y) < kReach) {
                close_by[groups.group_of[i]] += 1.0f / (kSide * kSide * 0.25f);
            }
        }
        std::size_t best = 0;
        float most = -1.0f;
        for (std::size_t group = 0; group < count; ++group) {
            if (share[group] < kSpeck) {
                continue;
            }
            const OkLab& color = groups.colors[group];
            const float unused = used[group] > 0.0f ? 0.0f : 0.3f;
            const float worth =
                (close_by[group] + 0.16f + std::hypot(color.a, color.b) * 1.5f + unused) /
                (1.0f + used[group] * 1.1f);
            if (worth > most) {
                most = worth;
                best = group;
            }
        }
        used[best] += 1.0f;
        result[spot] = detail::as_background(groups.colors[best]);
    }
    return result;
}

// The picture to stretch over the window, four bytes a pixel: every pixel is a mix of the
// spots, the near ones most.
[[nodiscard]] inline std::vector<std::uint8_t>
backdrop_pixels(const CoverColors& colors, std::size_t width, std::size_t height) {
    constexpr float kSpread = 0.055f;
    constexpr float kAcross = 1.25f; // the window is wider than it's high
    const auto weights = [](std::size_t count, float place, float stretch) {
        std::vector<float> result(count);
        for (std::size_t i = 0; i < count; ++i) {
            const float apart =
                ((static_cast<float>(i) + 0.5f) / static_cast<float>(count) - place) * stretch;
            result[i] = std::exp(-apart * apart / kSpread);
        }
        return result;
    };
    std::array<std::vector<float>, kColorSpots.size()> across;
    std::array<std::vector<float>, kColorSpots.size()> down;
    for (std::size_t spot = 0; spot < kColorSpots.size(); ++spot) {
        across[spot] = weights(width, kColorSpots[spot].x, kAcross);
        down[spot] = weights(height, kColorSpots[spot].y, 1.0f);
    }
    std::vector<std::uint8_t> pixels;
    pixels.reserve(width * height * 4);
    std::uint32_t noise = 1;
    for (std::size_t y = 0; y < height; ++y) {
        for (std::size_t x = 0; x < width; ++x) {
            OkLab mix;
            float total = 0.0f;
            for (std::size_t spot = 0; spot < kColorSpots.size(); ++spot) {
                const float weight = across[spot][x] * down[spot][y];
                mix.light += colors[spot].light * weight;
                mix.a += colors[spot].a * weight;
                mix.b += colors[spot].b * weight;
                total += weight;
            }
            const LinearRgb rgb =
                to_linear_rgb({.light = mix.light / total, .a = mix.a / total, .b = mix.b / total});
            for (const float channel : rgb) {
                // Rounded up or down by chance, or slow changes show as bands.
                noise = noise * 1664525U + 1013904223U;
                const float chance = static_cast<float>(noise >> 16U) / 65536.0f;
                pixels.push_back(static_cast<std::uint8_t>(
                    std::min(255.0f, linear_to_srgb(channel) * 255.0f + chance)));
            }
            pixels.push_back(255);
        }
    }
    return pixels;
}

// The average along the top edge of backdrop_pixels(), for the title bar above it. From 0 to 1.
[[nodiscard]] inline std::array<float, 3> top_edge_color(std::span<const std::uint8_t> pixels,
                                                         std::size_t width) {
    std::array<float, 3> sum{};
    for (std::size_t x = 0; x < width; ++x) {
        for (std::size_t channel = 0; channel < sum.size(); ++channel) {
            sum[channel] += static_cast<float>(pixels[x * 4 + channel]);
        }
    }
    for (float& channel : sum) {
        channel /= static_cast<float>(width) * 255.0f;
    }
    return sum;
}

} // namespace am::client
