// Tests for am-ui's themes, embedded fonts and color emoji fallback
// (src/client/theme.cpp).
// Runs Dear ImGui headless without a window or GPU, checking that 32-bit
// codepoints and FreeType are enabled and that ASCII, non-Latin, and full-color
// emoji codepoints all resolve from the expected merged source in every font.

#include "client/theme.hpp"
#include "client/views/imgui_flags.hpp"

#include <catch2/catch_test_macros.hpp>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

// Emoji above U+FFFF (fire, musical note, faces, etc.) require 32-bit ImWchar.
static_assert(sizeof(ImWchar) == 4);
static_assert(IM_UNICODE_CODEPOINT_MAX >= 0x10FFFF);

namespace {

class HeadlessImGui {
  public:
    HeadlessImGui() {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {960.0f, 600.0f};
        io.DeltaTime = 1.0f / 60.0f;
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
    }
    HeadlessImGui(const HeadlessImGui&) = delete;
    HeadlessImGui& operator=(const HeadlessImGui&) = delete;
    ~HeadlessImGui() { ImGui::DestroyContext(); }
};

struct NamedFont {
    const char* name;
    ImFont* font;
};

struct ExpectedGlyph {
    ImWchar codepoint;
    unsigned int source_idx; // 0 = primary, 1 = Noto Sans/Serif, 2 = Twemoji
    bool colored;
};

} // namespace

TEST_CASE("load_fonts resolves ASCII, non-Latin, and color emoji glyphs in every theme font",
          "[theme][fonts]") {
    const HeadlessImGui imgui;
    const am::client::Fonts fonts = am::client::load_fonts();

    ImGui::NewFrame();

    const std::array loaded{
        NamedFont{"body", fonts.body},
        NamedFont{"body_bold", fonts.body_bold},
        NamedFont{"display", fonts.display},
        NamedFont{"display_italic", fonts.display_italic},
    };

    // Visible glyphs spanning primary ASCII (including '7', which Twemoji also
    // maps), Noto Sans/Serif fallback, BMP emoji, and supplementary-plane
    // (U+1F000+) full-color COLRv0 emoji from Twemoji.
    constexpr std::array<ExpectedGlyph, 10> kVisibleGlyphs{{
        {'A', 0, false},
        {'7', 0, false},
        {0x03B1, 1, false}, // α (Greek, Noto Sans/Serif)
        {0x0416, 1, false}, // Ж (Cyrillic, Noto Sans/Serif)
        {0x2764, 2, true},  // ❤ (heavy black heart, Twemoji)
        {0x2B50, 2, true},  // ⭐ (star, Twemoji)
        {0x1F525, 2, true}, // 🔥 (fire, Twemoji)
        {0x1F3B5, 2, true}, // 🎵 (musical note, Twemoji)
        {0x1F3B6, 2, true}, // 🎶 (multiple musical notes, Twemoji)
        {0x1F600, 2, true}, // 😀 (grinning face, Twemoji)
    }};

    for (const NamedFont& entry : loaded) {
        CAPTURE(entry.name);
        REQUIRE(entry.font != nullptr);
        ImFontBaked* baked = entry.font->GetFontBaked(am::client::kBodySize);
        REQUIRE(baked != nullptr);

        for (const ExpectedGlyph expected : kVisibleGlyphs) {
            CAPTURE(expected.codepoint);
            const ImFontGlyph* glyph = baked->FindGlyphNoFallback(expected.codepoint);
            REQUIRE(glyph != nullptr);
            CHECK(glyph->Codepoint == expected.codepoint);
            CHECK(glyph->SourceIdx == expected.source_idx);
            CHECK(glyph->Visible != 0);
            CHECK((glyph->Colored != 0) == expected.colored);
            CHECK(glyph->AdvanceX > 0.0f);
        }

        // Variation selectors (U+FE0F, U+FE0E) and ZWJ (U+200D) are remapped
        // to U+200B in Noto Sans/Serif so they stay invisible and zero-width
        // (no fallback box, no 1-em Twemoji gap, no NotoSerif placeholder).
        for (const ImWchar cp : {ImWchar{0xFE0F}, ImWchar{0xFE0E}, ImWchar{0x200D}}) {
            CAPTURE(cp);
            const ImFontGlyph* glyph = baked->FindGlyphNoFallback(cp);
            REQUIRE(glyph != nullptr);
            CHECK(glyph->Codepoint == cp);
            CHECK(glyph->SourceIdx == 1);
            CHECK(glyph->Visible == 0);
            CHECK(glyph->AdvanceX == 0.0f);
        }

        // Sanity check: an unmapped private-use codepoint still reports absent.
        CHECK(baked->FindGlyphNoFallback(0xE000) == nullptr);
    }

    // Merged color emoji must scale proportionally when display fonts are baked
    // at headline sizes (views push fonts.display up to ~4.2x kBodySize).
    ImFontBaked* display_body = fonts.display->GetFontBaked(am::client::kBodySize);
    ImFontBaked* display_large = fonts.display->GetFontBaked(am::client::kBodySize * 3.0f);
    REQUIRE(display_body != nullptr);
    REQUIRE(display_large != nullptr);
    const ImFontGlyph* small_fire = display_body->FindGlyphNoFallback(0x1F525);
    const ImFontGlyph* large_fire = display_large->FindGlyphNoFallback(0x1F525);
    REQUIRE(small_fire != nullptr);
    REQUIRE(large_fire != nullptr);
    CHECK(large_fire->Colored != 0);
    CHECK(large_fire->AdvanceX > small_fire->AdvanceX * 2.5f);

    ImGui::EndFrame();
}

TEST_CASE("emoji playlist and track names measure and draw cleanly", "[theme][fonts]") {
    const HeadlessImGui imgui;
    am::client::apply_style(1.0f);
    const am::client::Fonts fonts = am::client::load_fonts();

    ImGui::NewFrame();
    ImGui::Begin("emoji-test");

    // UTF-8 for: "Late Night 🔥🎵 ❤️‍🔥"
    constexpr const char* kTitle = "Late Night \xF0\x9F\x94\xA5\xF0\x9F\x8E\xB5 "
                                   "\xE2\x9D\xA4\xEF\xB8\x8F\xE2\x80\x8D\xF0\x9F\x94\xA5";

    for (const NamedFont& entry :
         {NamedFont{"body", fonts.body}, NamedFont{"display", fonts.display}}) {
        CAPTURE(entry.name);
        ImGui::PushFont(entry.font, am::client::kBodySize);

        const ImVec2 fire_size = ImGui::CalcTextSize("\xF0\x9F\x94\xA5");
        const ImVec2 note_size = ImGui::CalcTextSize("\xF0\x9F\x8E\xB5");
        const ImVec2 heart_bare = ImGui::CalcTextSize("\xE2\x9D\xA4");
        const ImVec2 heart_vs16 = ImGui::CalcTextSize("\xE2\x9D\xA4\xEF\xB8\x8F");
        const ImVec2 heart_and_fire = ImGui::CalcTextSize("\xE2\x9D\xA4\xF0\x9F\x94\xA5");
        const ImVec2 heart_on_fire =
            ImGui::CalcTextSize("\xE2\x9D\xA4\xEF\xB8\x8F\xE2\x80\x8D\xF0\x9F\x94\xA5");
        CHECK(fire_size.x > 0.0f);
        CHECK(note_size.x > 0.0f);
        CHECK(heart_bare.x > 0.0f);
        // U+FE0F and U+200D add zero advance width (no gaps or boxes).
        CHECK(heart_vs16.x == heart_bare.x);
        CHECK(heart_on_fire.x == heart_and_fire.x);

        ImGui::TextUnformatted(kTitle);
        ImGui::PopFont();
    }

    ImGui::End();
    ImGui::Render();
}

namespace {

// WCAG 2's contrast between two colors, 1 to 21.
float luminance(ImVec4 c) {
    const auto channel = [](float v) {
        return v <= 0.03928f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * channel(c.x) + 0.7152f * channel(c.y) + 0.0722f * channel(c.z);
}
float contrast(ImVec4 a, ImVec4 b) {
    const float la = luminance(a);
    const float lb = luminance(b);
    return (std::max(la, lb) + 0.05f) / (std::min(la, lb) + 0.05f);
}

} // namespace

TEST_CASE("text can be read in every theme (#470)", "[theme]") {
    CHECK(contrast({0, 0, 0, 1}, {1, 1, 1, 1}) > 20.9f); // the sum itself
    for (const am::client::Theme& theme : am::client::kThemes) {
        CAPTURE(theme.key);
        const am::client::Palette& p = theme.colors;
        // 4.5 to 1 is WCAG AA, what docs/release-checklist.md asks for.
        for (const ImVec4 behind : {p.background, p.surface, p.raised}) {
            CAPTURE(behind.x);
            CHECK(contrast(p.text, behind) >= 4.5f);
            CHECK(contrast(p.text_dim, behind) >= 4.5f);
            // Progress bars aren't text: 3 to 1.
            CHECK(contrast(p.accent, behind) >= 3.0f);
        }
        CHECK(contrast(p.alert, p.background) >= 4.5f);
        CHECK(contrast(p.alert, p.surface) >= 4.5f);
        CHECK(contrast(p.deep, p.text) >= 4.5f); // a lit chip
    }
}

TEST_CASE("every theme has its own key and name (#470)", "[theme]") {
    for (const am::client::Theme& theme : am::client::kThemes) {
        CHECK(&am::client::theme_of(theme.id) == &theme);
        CHECK(std::ranges::count_if(am::client::kThemes, [&](const am::client::Theme& other) {
                  return std::string_view{other.key} == theme.key ||
                         std::string_view{other.name} == theme.name;
              }) == 1);
    }
}

TEST_CASE("a theme put on changes the colors the views and ImGui draw with (#470)", "[theme]") {
    const HeadlessImGui imgui;
    am::client::apply_style(1.0f);
    const float padding = ImGui::GetStyle().WindowPadding.x;
    const am::client::Theme& paper = am::client::theme_of(am::client::ThemeId::Paper);
    am::client::use_theme(paper.id);
    CHECK(am::client::palette::kText.x == paper.colors.text.x);
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x == paper.colors.background.x);
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_InputTextCursor].x == paper.colors.text.x);
    CHECK(ImGui::GetStyle().WindowPadding.x == padding); // only the colors
    am::client::use_theme(am::client::kThemes[0].id);
    CHECK(am::client::palette::kText.x == am::client::kThemes[0].colors.text.x);
}
