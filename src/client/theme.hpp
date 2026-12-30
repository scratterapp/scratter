#pragma once

#include <imgui.h>

#include <array>
#include <cstdint>

namespace am::client {

struct Palette {
    ImVec4 deep;
    ImVec4 background;
    ImVec4 surface;
    ImVec4 raised;
    ImVec4 hover; // under the mouse
    ImVec4 popup; // menus and notes: never see-through
    ImVec4 text;
    ImVec4 text_dim;
    ImVec4 accent;
    ImVec4 accent_hover;
    ImVec4 alert;
};

enum class ThemeId : std::uint8_t { Sleeve, Green, Midnight, Rose, Graphite, Paper };

// SideBar has the playlists down the left and a player bar along the bottom. Sleeve has pills
// along the top and a floating player, over the colors of the cover that plays (#839).
enum class Layout : std::uint8_t { SideBar, Sleeve };

struct Theme {
    ThemeId id = ThemeId::Green;
    const char* key = ""; // In window.ini: never change one.
    const char* name = "";
    Layout layout = Layout::SideBar;
    Palette colors;
};

// The first is the usual one.
inline constexpr std::array<Theme, 6>
    kThemes{
        {
            {.id = ThemeId::Sleeve,
             .key = "sleeve",
             .name = "Sleeve (the cover's colors)",
             .layout = Layout::Sleeve,
             .colors =
                 {
                     .deep = {0.067f, 0.067f, 0.078f, 1.0f},
                     .background = {0.063f, 0.063f, 0.078f, 1.0f},
                     // See-through, over what cover_colors.hpp makes of the cover.
                     .surface = {0.047f, 0.047f, 0.067f, 0.65f},
                     .raised = {1.000f, 1.000f, 1.000f, 0.12f},
                     .hover = {1.000f, 1.000f, 1.000f, 0.07f},
                     .popup = {0.125f, 0.125f, 0.149f, 1.0f},
                     .text = {1.000f, 1.000f, 1.000f, 1.0f},
                     .text_dim = {1.000f, 1.000f, 1.000f, 0.86f},
                     .accent = {1.000f, 1.000f, 1.000f, 1.0f},
                     .accent_hover = {1.000f, 1.000f, 1.000f, 1.0f},
                     .alert = {1.000f, 0.760f, 0.720f, 1.0f},
                 }},
            {.id = ThemeId::Green,
             .key = "green",
             .name = "Green on black",
             .colors =
                 {
                     .deep = {0.043f, 0.051f, 0.043f, 1.0f},
                     .background = {0.063f, 0.071f, 0.063f, 1.0f},
                     .surface = {0.094f, 0.106f, 0.094f, 1.0f},
                     .raised = {0.137f, 0.157f, 0.137f, 1.0f},
                     .hover = {0.094f, 0.106f, 0.094f, 1.0f},
                     .popup = {0.137f, 0.157f, 0.137f, 1.0f},
                     .text = {0.949f, 0.961f, 0.941f, 1.0f},
                     .text_dim = {0.561f, 0.596f, 0.553f, 1.0f},
                     .accent = {0.435f, 0.831f, 0.227f, 1.0f},
                     .accent_hover = {0.549f, 0.890f, 0.373f, 1.0f},
                     .alert = {0.898f, 0.471f, 0.420f, 1.0f},
                 }},
            {.id = ThemeId::Midnight,
             .key = "midnight",
             .name = "Midnight blue",
             .colors =
                 {
                     .deep = {0.035f, 0.043f, 0.063f, 1.0f},
                     .background = {0.055f, 0.067f, 0.094f, 1.0f},
                     .surface = {0.086f, 0.102f, 0.141f, 1.0f},
                     .raised = {0.133f, 0.157f, 0.224f, 1.0f},
                     .hover = {0.086f, 0.102f, 0.141f, 1.0f},
                     .popup = {0.133f, 0.157f, 0.224f, 1.0f},
                     .text = {0.933f, 0.945f, 0.973f, 1.0f},
                     .text_dim = {0.580f, 0.616f, 0.702f, 1.0f},
                     .accent = {0.353f, 0.635f, 1.000f, 1.0f},
                     .accent_hover = {0.510f, 0.725f, 1.000f, 1.0f},
                     .alert = {0.914f, 0.475f, 0.435f, 1.0f},
                 }},
            {.id = ThemeId::Rose,
             .key = "rose",
             .name = "Rose",
             .colors =
                 {
                     .deep = {0.063f, 0.039f, 0.047f, 1.0f},
                     .background = {0.086f, 0.063f, 0.071f, 1.0f},
                     .surface = {0.122f, 0.090f, 0.102f, 1.0f},
                     .raised = {0.184f, 0.137f, 0.157f, 1.0f},
                     .hover = {0.122f, 0.090f, 0.102f, 1.0f},
                     .popup = {0.184f, 0.137f, 0.157f, 1.0f},
                     .text = {0.973f, 0.941f, 0.949f, 1.0f},
                     .text_dim = {0.659f, 0.580f, 0.604f, 1.0f},
                     .accent = {1.000f, 0.435f, 0.569f, 1.0f},
                     .accent_hover = {1.000f, 0.576f, 0.675f, 1.0f},
                     .alert = {0.941f, 0.569f, 0.353f, 1.0f},
                 }},
            {.id = ThemeId::Graphite,
             .key = "graphite",
             .name = "Graphite",
             .colors =
                 {
                     .deep = {0.047f, 0.047f, 0.047f, 1.0f},
                     .background = {0.071f, 0.071f, 0.071f, 1.0f},
                     .surface = {0.102f, 0.102f, 0.102f, 1.0f},
                     .raised = {0.157f, 0.157f, 0.157f, 1.0f},
                     .hover = {0.102f, 0.102f, 0.102f, 1.0f},
                     .popup = {0.157f, 0.157f, 0.157f, 1.0f},
                     .text = {0.957f, 0.957f, 0.957f, 1.0f},
                     .text_dim = {0.604f, 0.604f, 0.604f, 1.0f},
                     .accent = {0.878f, 0.878f, 0.878f, 1.0f},
                     .accent_hover = {1.000f, 1.000f, 1.000f, 1.0f},
                     .alert = {0.898f, 0.471f, 0.420f, 1.0f},
                 }},
            {.id = ThemeId::Paper,
             .key = "paper",
             .name = "Paper (light)",
             .colors =
                 {
                     .deep = {1.000f, 1.000f, 1.000f, 1.0f},
                     .background = {0.969f, 0.965f, 0.953f, 1.0f},
                     .surface = {0.925f, 0.918f, 0.898f, 1.0f},
                     .raised = {0.867f, 0.855f, 0.827f, 1.0f},
                     .hover = {0.925f, 0.918f, 0.898f, 1.0f},
                     .popup = {0.867f, 0.855f, 0.827f, 1.0f},
                     .text = {0.106f, 0.114f, 0.102f, 1.0f},
                     .text_dim = {0.329f, 0.349f, 0.322f, 1.0f},
                     .accent = {0.184f, 0.541f, 0.090f, 1.0f},
                     .accent_hover = {0.231f, 0.627f, 0.122f, 1.0f},
                     .alert = {0.702f, 0.216f, 0.165f, 1.0f},
                 }},
        }};

[[nodiscard]] constexpr const Theme& theme_of(ThemeId id) {
    for (const Theme& theme : kThemes) {
        if (theme.id == id) {
            return theme;
        }
    }
    return kThemes[0];
}

namespace detail {
// Until use_theme() puts one on.
inline Palette current_colors = theme_of(ThemeId::Green).colors;
inline Layout current_layout = Layout::SideBar;
} // namespace detail

// The current theme's.
[[nodiscard]] inline Layout layout() { return detail::current_layout; }

// References to the current theme's colors: don't keep a copy between frames.
namespace palette {

inline constexpr const ImVec4& kDeep = detail::current_colors.deep;
inline constexpr const ImVec4& kBackground = detail::current_colors.background;
inline constexpr const ImVec4& kSurface = detail::current_colors.surface;
inline constexpr const ImVec4& kRaised = detail::current_colors.raised;
inline constexpr const ImVec4& kHover = detail::current_colors.hover;
inline constexpr const ImVec4& kPopup = detail::current_colors.popup;
inline constexpr const ImVec4& kText = detail::current_colors.text;
inline constexpr const ImVec4& kTextDim = detail::current_colors.text_dim;
inline constexpr const ImVec4& kAccent = detail::current_colors.accent;
inline constexpr const ImVec4& kAccentHover = detail::current_colors.accent_hover;
inline constexpr const ImVec4& kAlert = detail::current_colors.alert;

} // namespace palette

// For a window over others, whose color may be see-through.
[[nodiscard]] constexpr ImVec4 opaque(ImVec4 color) { return {color.x, color.y, color.z, 1.0f}; }

enum class TextSize : std::uint8_t { Small, Normal, Large, Larger };

// On top of the display's scale (#683).
struct TextSizeChoice {
    TextSize id = TextSize::Normal;
    const char* key = ""; // In window.ini: never change one.
    const char* name = "";
    float factor = 1.0f;
};

inline constexpr std::array<TextSizeChoice, 4> kTextSizes{{
    {.id = TextSize::Small, .key = "small", .name = "Small", .factor = 0.9f},
    {.id = TextSize::Normal, .key = "normal", .name = "Normal", .factor = 1.0f},
    {.id = TextSize::Large, .key = "large", .name = "Large", .factor = 1.15f},
    {.id = TextSize::Larger, .key = "larger", .name = "Larger", .factor = 1.3f},
}};

[[nodiscard]] constexpr float text_factor(TextSize id) {
    for (const TextSizeChoice& size : kTextSizes) {
        if (size.id == id) {
            return size.factor;
        }
    }
    return 1.0f;
}

struct Fonts {
    ImFont* body = nullptr;
    ImFont* body_bold = nullptr;
    ImFont* display = nullptr;
    ImFont* display_italic = nullptr;
};

inline constexpr float kBodySize = 17.0f;

Fonts load_fonts();

// Sleeve's headings are in the bold sans, not the serif.
[[nodiscard]] Fonts fonts_for(const Fonts& loaded, Layout layout);

// Starts the style over, so it can be called again with another scale. Not
// between ImGui::NewFrame() and ImGui::Render().
void apply_style(float scale);

// Not between ImGui::NewFrame() and ImGui::Render().
void use_theme(ThemeId id);

} // namespace am::client
