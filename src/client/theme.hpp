#pragma once

// How am-ui looks: its colors, spacing and fonts, in one place so the views
// don't each pick their own. The usual theme is green on black, from the logo: a near-black
// background with a hint of green, pale text, and one loud color (the logo's
// mill green, docs/assets/scratter-logo.svg) used only for progress bars.
// Everything else, buttons included, stays neutral; problems are kAlert. Body text is Atkinson
// Hyperlegible, made for readability; titles use Instrument Serif.

#include <imgui.h>

#include <array>
#include <cstdint>

namespace am::client {

// The colors a theme sets.
struct Palette {
    ImVec4 deep;       // ink on a lit chip or button, which is `text`
    ImVec4 background; // the window
    ImVec4 surface;    // the panels on it
    ImVec4 raised;     // what stands out on a panel
    ImVec4 text;
    ImVec4 text_dim;
    ImVec4 accent; // progress bars
    ImVec4 accent_hover;
    ImVec4 alert; // errors
};

enum class ThemeId : std::uint8_t { Green, Midnight, Rose, Graphite, Paper };

struct Theme {
    ThemeId id = ThemeId::Green;
    const char* key = "";  // in window.ini (window_settings.hpp): never change one
    const char* name = ""; // in the settings
    Palette colors;
};

// In the order the settings list them; the first is the usual one. test_theme
// checks that text can be read on every background in each.
inline constexpr std::array<Theme, 5>
    kThemes{
        {
            {.id = ThemeId::Green,
             .key = "green",
             .name = "Green on black",
             .colors =
                 {
                     .deep = {0.043f, 0.051f, 0.043f, 1.0f},         // #0B0D0B
                     .background = {0.063f, 0.071f, 0.063f, 1.0f},   // #101210
                     .surface = {0.094f, 0.106f, 0.094f, 1.0f},      // #181B18
                     .raised = {0.137f, 0.157f, 0.137f, 1.0f},       // #232823
                     .text = {0.949f, 0.961f, 0.941f, 1.0f},         // #F2F5F0
                     .text_dim = {0.561f, 0.596f, 0.553f, 1.0f},     // #8F988D
                     .accent = {0.435f, 0.831f, 0.227f, 1.0f},       // #6FD43A
                     .accent_hover = {0.549f, 0.890f, 0.373f, 1.0f}, // #8CE35F
                     .alert = {0.898f, 0.471f, 0.420f, 1.0f},        // #E5786B
                 }},
            {.id = ThemeId::Midnight,
             .key = "midnight",
             .name = "Midnight blue",
             .colors =
                 {
                     .deep = {0.035f, 0.043f, 0.063f, 1.0f},         // #090B10
                     .background = {0.055f, 0.067f, 0.094f, 1.0f},   // #0E1118
                     .surface = {0.086f, 0.102f, 0.141f, 1.0f},      // #161A24
                     .raised = {0.133f, 0.157f, 0.224f, 1.0f},       // #222839
                     .text = {0.933f, 0.945f, 0.973f, 1.0f},         // #EEF1F8
                     .text_dim = {0.580f, 0.616f, 0.702f, 1.0f},     // #949DB3
                     .accent = {0.353f, 0.635f, 1.000f, 1.0f},       // #5AA2FF
                     .accent_hover = {0.510f, 0.725f, 1.000f, 1.0f}, // #82B9FF
                     .alert = {0.914f, 0.475f, 0.435f, 1.0f},        // #E9796F
                 }},
            {.id = ThemeId::Rose,
             .key = "rose",
             .name = "Rose",
             .colors =
                 {
                     .deep = {0.063f, 0.039f, 0.047f, 1.0f},         // #100A0C
                     .background = {0.086f, 0.063f, 0.071f, 1.0f},   // #161012
                     .surface = {0.122f, 0.090f, 0.102f, 1.0f},      // #1F171A
                     .raised = {0.184f, 0.137f, 0.157f, 1.0f},       // #2F2328
                     .text = {0.973f, 0.941f, 0.949f, 1.0f},         // #F8F0F2
                     .text_dim = {0.659f, 0.580f, 0.604f, 1.0f},     // #A8949A
                     .accent = {1.000f, 0.435f, 0.569f, 1.0f},       // #FF6F91
                     .accent_hover = {1.000f, 0.576f, 0.675f, 1.0f}, // #FF93AC
                     .alert = {0.941f, 0.569f, 0.353f, 1.0f},        // #F0915A
                 }},
            {.id = ThemeId::Graphite,
             .key = "graphite",
             .name = "Graphite",
             .colors =
                 {
                     .deep = {0.047f, 0.047f, 0.047f, 1.0f},         // #0C0C0C
                     .background = {0.071f, 0.071f, 0.071f, 1.0f},   // #121212
                     .surface = {0.102f, 0.102f, 0.102f, 1.0f},      // #1A1A1A
                     .raised = {0.157f, 0.157f, 0.157f, 1.0f},       // #282828
                     .text = {0.957f, 0.957f, 0.957f, 1.0f},         // #F4F4F4
                     .text_dim = {0.604f, 0.604f, 0.604f, 1.0f},     // #9A9A9A
                     .accent = {0.878f, 0.878f, 0.878f, 1.0f},       // #E0E0E0
                     .accent_hover = {1.000f, 1.000f, 1.000f, 1.0f}, // #FFFFFF
                     .alert = {0.898f, 0.471f, 0.420f, 1.0f},        // #E5786B
                 }},
            {.id = ThemeId::Paper,
             .key = "paper",
             .name = "Paper (light)",
             .colors =
                 {
                     .deep = {1.000f, 1.000f, 1.000f, 1.0f},         // #FFFFFF
                     .background = {0.969f, 0.965f, 0.953f, 1.0f},   // #F7F6F3
                     .surface = {0.925f, 0.918f, 0.898f, 1.0f},      // #ECEAE5
                     .raised = {0.867f, 0.855f, 0.827f, 1.0f},       // #DDDAD3
                     .text = {0.106f, 0.114f, 0.102f, 1.0f},         // #1B1D1A
                     .text_dim = {0.329f, 0.349f, 0.322f, 1.0f},     // #545952
                     .accent = {0.184f, 0.541f, 0.090f, 1.0f},       // #2F8A17
                     .accent_hover = {0.231f, 0.627f, 0.122f, 1.0f}, // #3BA01F
                     .alert = {0.702f, 0.216f, 0.165f, 1.0f},        // #B3372A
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
inline Palette current_colors = kThemes[0].colors; // use_theme() changes it
} // namespace detail

// The colors of the theme that's on. They're references, so a view that says
// kText always draws with the right one, but nothing may keep a copy between
// frames.
namespace palette {

inline constexpr const ImVec4& kDeep = detail::current_colors.deep;
inline constexpr const ImVec4& kBackground = detail::current_colors.background;
inline constexpr const ImVec4& kSurface = detail::current_colors.surface;
inline constexpr const ImVec4& kRaised = detail::current_colors.raised;
inline constexpr const ImVec4& kText = detail::current_colors.text;
inline constexpr const ImVec4& kTextDim = detail::current_colors.text_dim;
inline constexpr const ImVec4& kAccent = detail::current_colors.accent;
inline constexpr const ImVec4& kAccentHover = detail::current_colors.accent_hover;
inline constexpr const ImVec4& kAlert = detail::current_colors.alert;

} // namespace palette

// The fonts, added to ImGui by load_fonts(). Sizes are picked when a font is
// pushed (ImGui::PushFont(font, size)); kBodySize is the default.
struct Fonts {
    ImFont* body = nullptr;
    ImFont* body_bold = nullptr;
    ImFont* display = nullptr;
    ImFont* display_italic = nullptr;
};

inline constexpr float kBodySize = 17.0f;

// Adds the embedded fonts to the current ImGui context. Call once, after
// ImGui::CreateContext(). A font that fails to load is left as ImGui's own
// built-in font, so the window still opens.
Fonts load_fonts();

// Sets ImGui's colors and spacing. `scale` is the screen's content scale
// (1 on a normal screen, 2 on a high-DPI one).
void apply_style(float scale);

// Puts theme `id` on: the colors above, and ImGui's own if it has started. Not
// between ImGui::NewFrame() and ImGui::Render(), or a frame would have two.
void use_theme(ThemeId id);

} // namespace am::client
