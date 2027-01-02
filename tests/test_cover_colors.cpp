// The colors behind the window in the Sleeve theme (src/client/cover_colors.hpp).

#include "client/cover_colors.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

using am::client::backdrop_pixels;
using am::client::cover_colors;
using am::client::CoverColors;
using am::client::CoverSample;
using am::client::kColorSample;
using am::client::LinearRgb;
using am::client::OkLab;
using am::client::top_edge_color;

namespace {

using Rgb = std::array<std::uint8_t, 3>;

CoverColors colors_of(const std::function<Rgb(std::size_t x, std::size_t y)>& pixel) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t y = 0; y < kColorSample; ++y) {
        for (std::size_t x = 0; x < kColorSample; ++x) {
            const Rgb rgb = pixel(x, y);
            bytes.insert(bytes.end(), {rgb[0], rgb[1], rgb[2], 255});
        }
    }
    return cover_colors(CoverSample{bytes});
}

CoverColors plain(Rgb rgb) {
    return colors_of([rgb](std::size_t, std::size_t) { return rgb; });
}

float luminance(const LinearRgb& rgb) {
    return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}

} // namespace

TEST_CASE("colors go to OKLab and back", "[cover_colors]") {
    for (const LinearRgb rgb : {LinearRgb{1, 1, 1}, LinearRgb{0, 0, 0}, LinearRgb{0.8f, 0.1f, 0.3f},
                                LinearRgb{0.0f, 0.5f, 1.0f}}) {
        const LinearRgb back = am::client::to_linear_rgb(am::client::to_oklab(rgb));
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(std::abs(back[i] - rgb[i]) < 0.001f);
        }
    }
    const OkLab white = am::client::to_oklab({1, 1, 1});
    CHECK(std::abs(white.light - 1.0f) < 0.001f);
    CHECK(std::abs(white.a) < 0.001f);
    CHECK(std::abs(am::client::linear_to_srgb(am::client::srgb_to_linear(0.5f)) - 0.5f) < 0.001f);
}

TEST_CASE("white text and dimmed text can be read on any cover's colors (#839)", "[cover_colors]") {
    // WCAG AA (docs/release-checklist.md), on the brightest part and on a lit row there: the
    // Sleeve palette's text_dim and raised (theme.hpp).
    constexpr float kDim = 0.86f;
    constexpr float kRaised = 0.12f;
    constexpr std::array<std::uint8_t, 4> kLevels{0, 90, 180, 255};
    float brightest = 0.0f;
    for (const std::uint8_t r : kLevels) {
        for (const std::uint8_t g : kLevels) {
            for (const std::uint8_t b : kLevels) {
                CAPTURE(int{r}, int{g}, int{b});
                for (const OkLab& color : plain({r, g, b})) {
                    const LinearRgb rgb = am::client::to_linear_rgb(color);
                    CHECK(std::ranges::min(rgb) >= -0.0001f); // a screen can show it
                    CHECK(std::ranges::max(rgb) <= 1.0f);
                    brightest = std::max(brightest, luminance(rgb));
                    const auto over = [&](const LinearRgb& under, float alpha) {
                        LinearRgb mixed{};
                        for (std::size_t i = 0; i < 3; ++i) {
                            const float shown = am::client::linear_to_srgb(under[i]);
                            mixed[i] = am::client::srgb_to_linear(shown + (1.0f - shown) * alpha);
                        }
                        return mixed;
                    };
                    const LinearRgb lit = over(rgb, kRaised);
                    const float text = luminance(over(lit, kDim));
                    CHECK((text + 0.05f) / (luminance(lit) + 0.05f) >= 4.5f);
                }
            }
        }
    }
    CHECK(brightest > 0.05f); // and it isn't just black
}

TEST_CASE("each side of the window gets that side of the cover (#839)", "[cover_colors]") {
    const CoverColors colors = colors_of([](std::size_t x, std::size_t) {
        return x < kColorSample / 2 ? Rgb{200, 40, 30} : Rgb{30, 60, 200};
    });
    // The first four spots: upper left, upper right, lower left, lower right.
    CHECK(colors[0].a > 0.05f);
    CHECK(colors[2].a > 0.05f);
    CHECK(colors[1].b < -0.05f);
    CHECK(colors[3].b < -0.05f);

    const std::vector<std::uint8_t> pixels = backdrop_pixels(colors, 32, 20);
    REQUIRE(pixels.size() == 32U * 20U * 4U);
    const std::size_t middle = 10U * 32U * 4U;
    CHECK(pixels[middle] > pixels[middle + 2]);                       // red on the left
    CHECK(pixels[middle + 31U * 4U] < pixels[middle + 31U * 4U + 2]); // blue on the right
    CHECK(pixels[3] == 255);
}

TEST_CASE("light covers give lighter colors than dark ones, and gray stays gray (#839)",
          "[cover_colors]") {
    const CoverColors black = plain({0, 0, 0});
    const CoverColors white = plain({255, 255, 255});
    for (std::size_t i = 0; i < black.size(); ++i) {
        CHECK(black[i].light < white[i].light);
        CHECK(black[i].light > 0.1f);
        CHECK(std::hypot(white[i].a, white[i].b) < 0.001f);
    }
    CHECK(plain({90, 20, 160}) == plain({90, 20, 160}));
    CHECK(backdrop_pixels(white, 16, 10) == backdrop_pixels(white, 16, 10));
}

TEST_CASE("a speck of another color isn't taken for a main one (#839)", "[cover_colors]") {
    const CoverColors with_speck = colors_of([](std::size_t x, std::size_t y) {
        return x < 3 && y < 3 ? Rgb{255, 0, 0} : Rgb{40, 90, 60};
    });
    for (const OkLab& color : with_speck) {
        CHECK(color.a < 0.0f); // all green
    }
}

TEST_CASE("the top edge's color is the average of the first row alone", "[cover_colors]") {
    const std::vector<std::uint8_t> pixels{0,   51, 255, 255, 102, 51, 255, 255, // the top
                                           255, 0,  0,   255, 255, 0,  0,   255};
    const auto [red, green, blue] = top_edge_color(pixels, 2);
    CHECK(std::abs(red - 0.2f) < 1e-5f);
    CHECK(std::abs(green - 0.2f) < 1e-5f);
    CHECK(std::abs(blue - 1.0f) < 1e-5f);
}
