#include "client/theme.hpp"

#include "client/fonts/embedded_fonts.hpp"

#include <imgui_freetype.h>

#include <span>

namespace am::client {

namespace {

// Adds one font. With `merge`, its letters join the font added just before
// (ImFontConfig::MergeMode) instead of making a new one: ImGui looks a letter
// up in the first font, and only if that doesn't have it, in the next.
ImFont* add_font(std::span<const unsigned char> bytes, bool merge = false,
                 unsigned int loader_flags = 0) {
    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig config;
    config.MergeMode = merge;
    config.FontLoaderFlags = loader_flags;
    // The bytes live in the program for its whole run, so ImGui must not
    // free them (it would by default).
    config.FontDataOwnedByAtlas = false;
    // Merged sources pass 0.0f so they inherit the destination font's
    // reference size (including if the primary fell back to AddFontDefault()).
    // ImGui wants a non-const pointer because by default it owns the data,
    // but with FontDataOwnedByAtlas = false it only reads it.
    ImFont* font = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(bytes.data()),
                                                  static_cast<int>(bytes.size()),
                                                  merge ? 0.0f : kBodySize, &config);
    if (merge) {
        return font; // a missing fallback just means fewer letters, not a missing font
    }
    return font != nullptr ? font : io.Fonts->AddFontDefault();
}

// Atkinson Hyperlegible and Instrument Serif only have Latin letters. Track
// and playlist titles come in any language and often include emoji, so each
// font gets Noto behind it (Greek, Cyrillic, Vietnamese and the rest of Latin)
// followed by Twemoji (COLRv0 layered vector color emoji, drawn in full color
// at any size through FreeType on both Linux and Windows). ImGui (since 1.92)
// only draws a glyph the first time it's shown, so the fallback fonts cost the
// program's size (about 2.6 MB), not memory for glyphs nobody uses. Chinese,
// Japanese and Korean aren't in these; those fonts are 15 MB or more each.
ImFont* add_font_with_fallback(std::span<const unsigned char> bytes,
                               std::span<const unsigned char> fallback) {
    ImFont* font = add_font(bytes);
    add_font(fallback, true);
    add_font(embedded::twemoji(), true, ImGuiFreeTypeLoaderFlags_LoadColor);
    // Remap invisible emoji control characters to U+200B (zero-width space,
    // truly empty and zero-advance in Noto Sans and Noto Serif): Twemoji
    // gives U+FE0F and U+200D a full 1-em advance, Noto Serif draws a visible
    // placeholder outline for U+200D, and neither maps U+FE0E.
    font->AddRemapChar(0xFE0F, 0x200B);
    font->AddRemapChar(0xFE0E, 0x200B);
    font->AddRemapChar(0x200D, 0x200B);
    return font;
}

} // namespace

Fonts load_fonts() {
    // With FreeType (see src/client/CMakeLists.txt), hint lightly: line the
    // letters up with pixel rows only, so small text is sharp and keeps the
    // font's own shapes and spacing. stb_truetype ignores the flag.
    ImGui::GetIO().Fonts->FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
    Fonts fonts;
    // The first font added is ImGui's default, so body text comes first.
    // A bold or italic letter that falls through to Noto comes out upright
    // and regular; carrying a Noto for every style would double the size.
    fonts.body = add_font_with_fallback(embedded::atkinson_regular(), embedded::noto_sans());
    fonts.body_bold = add_font_with_fallback(embedded::atkinson_bold(), embedded::noto_sans());
    fonts.display =
        add_font_with_fallback(embedded::instrument_serif_regular(), embedded::noto_serif());
    fonts.display_italic =
        add_font_with_fallback(embedded::instrument_serif_italic(), embedded::noto_serif());
    return fonts;
}

namespace {

// ImGui's own colors, from the theme that's on.
void apply_colors() {
    using namespace palette;
    ImVec4* colors = ImGui::GetStyle().Colors;
    colors[ImGuiCol_Text] = kText;
    colors[ImGuiCol_TextDisabled] = kTextDim;
    colors[ImGuiCol_InputTextCursor] = kText;
    colors[ImGuiCol_WindowBg] = kBackground;
    colors[ImGuiCol_ChildBg] = kSurface;
    colors[ImGuiCol_PopupBg] = kRaised;
    colors[ImGuiCol_FrameBg] = kSurface;
    colors[ImGuiCol_FrameBgHovered] = kRaised;
    colors[ImGuiCol_FrameBgActive] = kRaised;
    colors[ImGuiCol_Button] = kRaised;
    colors[ImGuiCol_ButtonHovered] = kSurface;
    colors[ImGuiCol_ButtonActive] = kSurface;
    colors[ImGuiCol_Header] = kRaised;
    colors[ImGuiCol_HeaderHovered] = kRaised;
    colors[ImGuiCol_HeaderActive] = kRaised;
    colors[ImGuiCol_SliderGrab] = kText;
    colors[ImGuiCol_SliderGrabActive] = kTextDim;
    colors[ImGuiCol_CheckMark] = kText;
    colors[ImGuiCol_PlotHistogram] = kAccent;
    colors[ImGuiCol_PlotHistogramHovered] = kAccentHover;
    colors[ImGuiCol_ScrollbarBg] = kBackground;
    colors[ImGuiCol_ScrollbarGrab] = kRaised;
    colors[ImGuiCol_Separator] = kRaised;
    colors[ImGuiCol_NavCursor] = kText;
    colors[ImGuiCol_TextLink] = kText;
    colors[ImGuiCol_TextSelectedBg] = {kText.x, kText.y, kText.z, 0.25f};
}

} // namespace

void use_theme(ThemeId id) {
    detail::current_colors = theme_of(id).colors;
    if (ImGui::GetCurrentContext() != nullptr) {
        apply_colors();
    }
}

void apply_style(float scale) {
    using namespace palette;
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark(&style);

    // Roomy and soft: generous padding, rounded corners, no outlines.
    style.WindowPadding = {24.0f, 24.0f};
    style.FramePadding = {14.0f, 8.0f};
    style.ItemSpacing = {12.0f, 10.0f};
    style.ItemInnerSpacing = {8.0f, 6.0f};
    // Fields are near pills (FramePadding.y * 2 plus a line is about 33),
    // to sit with the round buttons and pill chips; popups and tooltips are
    // as soft.
    style.WindowRounding = 14.0f;
    style.ChildRounding = 14.0f;
    style.FrameRounding = 14.0f;
    style.PopupRounding = 14.0f;
    style.GrabRounding = 14.0f;
    style.ScrollbarRounding = 14.0f;
    style.ScrollbarSize = 10.0f;
    style.WindowBorderSize = 0.0f;
    style.FrameBorderSize = 0.0f;
    style.PopupBorderSize = 0.0f;
    style.FontSizeBase = kBodySize;
    apply_colors();

    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
}

} // namespace am::client
