#pragma once

// How am-ui looks: its colors, spacing and fonts, in one place so the views
// don't each pick their own. Green on black, from the logo: a near-black
// background with a hint of green, pale text, and one loud color (the logo's
// mill green, docs/assets/scratter-logo.svg) used only for progress bars.
// Everything else, buttons included, stays neutral; problems are kAlert. Body text is Atkinson
// Hyperlegible, made for readability; titles use Instrument Serif.

#include <imgui.h>

namespace am::client {

namespace palette {

inline constexpr ImVec4 kDeep{0.043f, 0.051f, 0.043f, 1.0f};        // #0B0D0B, below the background
inline constexpr ImVec4 kBackground{0.063f, 0.071f, 0.063f, 1.0f};  // #101210
inline constexpr ImVec4 kSurface{0.094f, 0.106f, 0.094f, 1.0f};     // #181B18
inline constexpr ImVec4 kRaised{0.137f, 0.157f, 0.137f, 1.0f};      // #232823
inline constexpr ImVec4 kText{0.949f, 0.961f, 0.941f, 1.0f};        // #F2F5F0
inline constexpr ImVec4 kTextDim{0.561f, 0.596f, 0.553f, 1.0f};     // #8F988D
inline constexpr ImVec4 kAccent{0.435f, 0.831f, 0.227f, 1.0f};      // #6FD43A
inline constexpr ImVec4 kAccentHover{0.549f, 0.890f, 0.373f, 1.0f}; // #8CE35F
inline constexpr ImVec4 kAlert{0.898f, 0.471f, 0.420f, 1.0f};       // #E5786B, errors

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

} // namespace am::client
