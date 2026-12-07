// Tests for am-ui's embedded fonts and emoji fallback (src/client/theme.cpp).
// Runs Dear ImGui headless without a window or GPU, checking that 32-bit
// codepoints are enabled and that ASCII, non-Latin, and emoji codepoints all
// resolve to real glyphs in every loaded font.

#include "client/theme.hpp"
#include "client/views/imgui_flags.hpp"

#include <catch2/catch_test_macros.hpp>
#include <imgui.h>

#include <array>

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

} // namespace

TEST_CASE("load_fonts resolves ASCII, non-Latin, and emoji glyphs in every theme font",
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

    // Visible glyphs spanning ASCII, Noto Sans/Serif fallback, BMP emoji, and
    // supplementary-plane (U+1F000+) emoji from Noto Emoji.
    constexpr std::array<ImWchar, 10> kVisibleCodepoints{
        'A',     '7',
        0x03A9,  // Ω (Greek, Noto Sans/Serif)
        0x0416,  // Ж (Cyrillic, Noto Sans/Serif)
        0x2764,  // ❤ (heavy black heart, Noto Emoji)
        0x2B50,  // ⭐ (star, Noto Emoji)
        0x1F525, // 🔥 (fire, Noto Emoji)
        0x1F3B5, // 🎵 (musical note, Noto Emoji)
        0x1F3B6, // 🎶 (multiple musical notes, Noto Emoji)
        0x1F600, // 😀 (grinning face, Noto Emoji)
    };

    for (const NamedFont& entry : loaded) {
        CAPTURE(entry.name);
        REQUIRE(entry.font != nullptr);
        ImFontBaked* baked = entry.font->GetFontBaked(am::client::kBodySize);
        REQUIRE(baked != nullptr);

        for (const ImWchar cp : kVisibleCodepoints) {
            CAPTURE(cp);
            const ImFontGlyph* glyph = baked->FindGlyphNoFallback(cp);
            REQUIRE(glyph != nullptr);
            CHECK(glyph->Codepoint == cp);
            CHECK(glyph->Visible != 0);
            CHECK(glyph->AdvanceX > 0.0f);
        }

        // Variation Selector-16 (U+FE0F, paired with U+2764 in ❤️) and ZWJ
        // (U+200D) must resolve to zero-width glyphs instead of fallback boxes.
        for (const ImWchar cp : {ImWchar{0xFE0F}, ImWchar{0x200D}}) {
            CAPTURE(cp);
            const ImFontGlyph* glyph = baked->FindGlyphNoFallback(cp);
            REQUIRE(glyph != nullptr);
            CHECK(glyph->Codepoint == cp);
            CHECK(glyph->AdvanceX == 0.0f);
        }

        // Sanity check: an unmapped private-use codepoint still reports absent.
        CHECK(baked->FindGlyphNoFallback(0xE000) == nullptr);
    }

    ImGui::EndFrame();
}

TEST_CASE("emoji playlist and track names measure and draw cleanly", "[theme][fonts]") {
    const HeadlessImGui imgui;
    am::client::apply_style(1.0f);
    const am::client::Fonts fonts = am::client::load_fonts();

    ImGui::NewFrame();
    ImGui::Begin("emoji-test");
    ImGui::PushFont(fonts.body, am::client::kBodySize);

    // UTF-8 for: "Late Night 🔥🎵 ❤️"
    constexpr const char* kTitle =
        "Late Night \xF0\x9F\x94\xA5\xF0\x9F\x8E\xB5 \xE2\x9D\xA4\xEF\xB8\x8F";
    const ImVec2 fire_size = ImGui::CalcTextSize("\xF0\x9F\x94\xA5");
    const ImVec2 note_size = ImGui::CalcTextSize("\xF0\x9F\x8E\xB5");
    const ImVec2 heart_bare = ImGui::CalcTextSize("\xE2\x9D\xA4");
    const ImVec2 heart_vs16 = ImGui::CalcTextSize("\xE2\x9D\xA4\xEF\xB8\x8F");
    CHECK(fire_size.x > 0.0f);
    CHECK(note_size.x > 0.0f);
    CHECK(heart_bare.x > 0.0f);
    // U+FE0F after U+2764 adds zero advance width (no replacement box).
    CHECK(heart_vs16.x == heart_bare.x);

    ImGui::TextUnformatted(kTitle);
    ImGui::PopFont();
    ImGui::End();
    ImGui::Render();
}
