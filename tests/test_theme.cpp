#include "client/theme.hpp"
#include "client/views/imgui_flags.hpp"

#include <catch2/catch_test_macros.hpp>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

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
    unsigned int source_idx;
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

    constexpr std::array<ExpectedGlyph, 10> kVisibleGlyphs{{
        {'A', 0, false},
        {'7', 0, false},
        {0x03B1, 1, false}, // α (Greek, Noto Sans/Serif)
        {0x0416, 1, false}, // Ж (Cyrillic, Noto Sans/Serif)
        {0x2764, 2, true},
        {0x2B50, 2, true},
        {0x1F525, 2, true},
        {0x1F3B5, 2, true},
        {0x1F3B6, 2, true},
        {0x1F600, 2, true},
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

        for (const ImWchar cp : {ImWchar{0xFE0F}, ImWchar{0xFE0E}, ImWchar{0x200D}}) {
            CAPTURE(cp);
            const ImFontGlyph* glyph = baked->FindGlyphNoFallback(cp);
            REQUIRE(glyph != nullptr);
            CHECK(glyph->Codepoint == cp);
            CHECK(glyph->SourceIdx == 1);
            CHECK(glyph->Visible == 0);
            CHECK(glyph->AdvanceX == 0.0f);
        }

        CHECK(baked->FindGlyphNoFallback(0xE000) == nullptr);
    }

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
        CHECK(heart_vs16.x == heart_bare.x);
        CHECK(heart_on_fire.x == heart_and_fire.x);

        ImGui::TextUnformatted(kTitle);
        ImGui::PopFont();
    }

    ImGui::End();
    ImGui::Render();
}

namespace {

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
// What `top`, maybe see-through, looks like on `under`.
ImVec4 over(ImVec4 top, ImVec4 under) {
    const auto mix = [&](float a, float b) { return b + (a - b) * top.w; };
    return {mix(top.x, under.x), mix(top.y, under.y), mix(top.z, under.z), 1.0f};
}

} // namespace

TEST_CASE("text can be read in every theme (#470)", "[theme]") {
    CHECK(contrast({0, 0, 0, 1}, {1, 1, 1, 1}) > 20.9f);
    for (const am::client::Theme& theme : am::client::kThemes) {
        CAPTURE(theme.key);
        const am::client::Palette& p = theme.colors;
        // WCAG AA (docs/release-checklist.md). Over a cover's colors: test_cover_colors.cpp.
        const ImVec4 surface = over(p.surface, p.background);
        for (const ImVec4 behind : {p.background, surface, over(p.raised, p.background),
                                    over(p.hover, p.background), p.popup}) {
            CAPTURE(behind.x);
            CHECK(contrast(p.text, behind) >= 4.5f);
            CHECK(contrast(over(p.text_dim, behind), behind) >= 4.5f);
            CHECK(contrast(p.accent, behind) >= 3.0f);
        }
        CHECK(contrast(p.alert, p.background) >= 4.5f);
        CHECK(contrast(p.alert, surface) >= 4.5f);
        CHECK(contrast(p.deep, p.text) >= 4.5f);
        CHECK(p.background.w == 1.0f);
        CHECK(p.popup.w == 1.0f);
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
    CHECK(ImGui::GetStyle().WindowPadding.x == padding);
    am::client::use_theme(am::client::kThemes[0].id);
    CHECK(am::client::palette::kText.x == am::client::kThemes[0].colors.text.x);
}

TEST_CASE("Sleeve is the usual theme, lets the backdrop through and has no serif (#839)",
          "[theme]") {
    using am::client::Layout;
    const HeadlessImGui imgui;
    CHECK(am::client::kThemes[0].id == am::client::ThemeId::Sleeve);
    am::client::apply_style(1.0f);
    CHECK(am::client::layout() == Layout::SideBar); // until a theme is put on
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].w == 1.0f);

    am::client::use_theme(am::client::ThemeId::Sleeve);
    CHECK(am::client::layout() == Layout::Sleeve);
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].w == 0.0f);
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_PopupBg].w == 1.0f);
    CHECK(am::client::opaque(am::client::palette::kSurface).w == 1.0f);

    const am::client::Fonts loaded = am::client::load_fonts();
    const am::client::Fonts sleeve = am::client::fonts_for(loaded, Layout::Sleeve);
    CHECK(sleeve.display == loaded.body_bold);
    CHECK(sleeve.display_italic == loaded.body);
    CHECK(am::client::fonts_for(loaded, Layout::SideBar).display == loaded.display);

    am::client::use_theme(am::client::ThemeId::Green);
    CHECK(am::client::layout() == Layout::SideBar);
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].w == 1.0f);
}

TEST_CASE("the style put on again doesn't scale what was scaled (#683)", "[theme]") {
    const HeadlessImGui imgui;
    am::client::apply_style(1.0f);
    const ImGuiStyle usual = ImGui::GetStyle();
    am::client::apply_style(1.3f);
    am::client::apply_style(1.3f);
    CHECK(ImGui::GetStyle().FontScaleDpi == 1.3f);
    CHECK(ImGui::GetStyle().FontSizeBase == am::client::kBodySize);
    am::client::apply_style(1.0f);
    const ImGuiStyle& again = ImGui::GetStyle();
    CHECK(again.WindowPadding.x == usual.WindowPadding.x);
    CHECK(again.ScrollbarSize == usual.ScrollbarSize);
    // Ones apply_style leaves alone, too.
    CHECK(again.CellPadding.x == usual.CellPadding.x);
    CHECK(again.IndentSpacing == usual.IndentSpacing);
    CHECK(again.GrabMinSize == usual.GrabMinSize);
}

TEST_CASE("the text sizes go up from small to larger (#683)", "[theme]") {
    using am::client::TextSize;
    CHECK(am::client::text_factor(TextSize::Normal) == 1.0f);
    CHECK(am::client::text_factor(TextSize::Small) < 1.0f);
    CHECK(am::client::text_factor(TextSize::Large) > 1.0f);
    CHECK(am::client::text_factor(TextSize::Larger) > am::client::text_factor(TextSize::Large));
}
