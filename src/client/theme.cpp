#include "client/theme.hpp"

#include "client/fonts/embedded_fonts.hpp"

#include <imgui_freetype.h>

#include <span>

namespace am::client {

namespace {

ImFont* add_font(std::span<const unsigned char> bytes, bool merge = false,
                 unsigned int loader_flags = 0) {
    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig config;
    config.MergeMode = merge;
    config.FontLoaderFlags = loader_flags;
    // The bytes are static, so ImGui must not free them.
    config.FontDataOwnedByAtlas = false;
    // Merged fonts pass 0.0f to inherit the destination's size. ImGui only reads the data.
    ImFont* font = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(bytes.data()),
                                                  static_cast<int>(bytes.size()),
                                                  merge ? 0.0f : kBodySize, &config);
    if (merge) {
        return font;
    }
    return font != nullptr ? font : io.Fonts->AddFontDefault();
}

// Noto and Twemoji back up the Latin-only fonts. No CJK: those fonts are 15 MB or more each.
ImFont* add_font_with_fallback(std::span<const unsigned char> bytes,
                               std::span<const unsigned char> fallback) {
    ImFont* font = add_font(bytes);
    add_font(fallback, true);
    add_font(embedded::twemoji(), true, ImGuiFreeTypeLoaderFlags_LoadColor);
    // Twemoji gives U+FE0F and U+200D a full advance and Noto Serif draws U+200D, so remap them to
    // the empty U+200B.
    font->AddRemapChar(0xFE0F, 0x200B);
    font->AddRemapChar(0xFE0E, 0x200B);
    font->AddRemapChar(0x200D, 0x200B);
    return font;
}

} // namespace

Fonts load_fonts() {
    ImGui::GetIO().Fonts->FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
    Fonts fonts;
    // The first font added is ImGui's default.
    fonts.body = add_font_with_fallback(embedded::atkinson_regular(), embedded::noto_sans());
    fonts.body_bold = add_font_with_fallback(embedded::atkinson_bold(), embedded::noto_sans());
    fonts.display =
        add_font_with_fallback(embedded::instrument_serif_regular(), embedded::noto_serif());
    fonts.display_italic =
        add_font_with_fallback(embedded::instrument_serif_italic(), embedded::noto_serif());
    return fonts;
}

Fonts fonts_for(const Fonts& loaded, Layout layout) {
    Fonts fonts = loaded;
    if (layout == Layout::Sleeve) {
        fonts.display = loaded.body_bold;
        fonts.display_italic = loaded.body;
    }
    return fonts;
}

namespace {

void apply_colors() {
    using namespace palette;
    ImVec4* colors = ImGui::GetStyle().Colors;
    colors[ImGuiCol_Text] = kText;
    colors[ImGuiCol_TextDisabled] = kTextDim;
    colors[ImGuiCol_InputTextCursor] = kText;
    // Sleeve's windows show the backdrop (views/backdrop.hpp) through.
    const ImVec4 window = layout() == Layout::Sleeve ? ImVec4{} : kBackground;
    colors[ImGuiCol_WindowBg] = window;
    colors[ImGuiCol_ChildBg] = kSurface;
    colors[ImGuiCol_PopupBg] = kPopup;
    colors[ImGuiCol_FrameBg] = kSurface;
    colors[ImGuiCol_FrameBgHovered] = kRaised;
    colors[ImGuiCol_FrameBgActive] = kRaised;
    colors[ImGuiCol_Button] = kRaised;
    colors[ImGuiCol_ButtonHovered] = kHover;
    colors[ImGuiCol_ButtonActive] = kHover;
    colors[ImGuiCol_Header] = kRaised;
    colors[ImGuiCol_HeaderHovered] = kRaised;
    colors[ImGuiCol_HeaderActive] = kRaised;
    colors[ImGuiCol_SliderGrab] = kText;
    colors[ImGuiCol_SliderGrabActive] = kTextDim;
    colors[ImGuiCol_CheckMark] = kText;
    colors[ImGuiCol_PlotHistogram] = kAccent;
    colors[ImGuiCol_PlotHistogramHovered] = kAccentHover;
    colors[ImGuiCol_ScrollbarBg] = window;
    colors[ImGuiCol_ScrollbarGrab] = kRaised;
    colors[ImGuiCol_Separator] = kRaised;
    colors[ImGuiCol_NavCursor] = kText;
    colors[ImGuiCol_TextLink] = kText;
    colors[ImGuiCol_TextSelectedBg] = {kText.x, kText.y, kText.z, 0.25f};
}

} // namespace

void use_theme(ThemeId id) {
    detail::current_colors = theme_of(id).colors;
    detail::current_layout = theme_of(id).layout;
    if (ImGui::GetCurrentContext() != nullptr) {
        apply_colors();
    }
}

void apply_style(float scale) {
    using namespace palette;
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle{}; // or ScaleAllSizes would scale what an earlier call scaled
    ImGui::StyleColorsDark(&style);

    style.WindowPadding = {24.0f, 24.0f};
    style.FramePadding = {14.0f, 8.0f};
    style.ItemSpacing = {12.0f, 10.0f};
    style.ItemInnerSpacing = {8.0f, 6.0f};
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
