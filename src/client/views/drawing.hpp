#pragma once

// Drawing the views share: the small app name over the title, the stand-in
// covers, and the round buttons, chips and small capitals.

#include "client/theme.hpp"

#include <imgui.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace am::client {

// A theme color as ImGui's packed form, with its alpha multiplied by `alpha`.
ImU32 to_u32(ImVec4 c, float alpha = 1.0f);

// "SCRATTER" in small bold capitals and the dim text color, at the cursor.
void draw_app_label(const Fonts& fonts);

enum class Icon : std::uint8_t {
    Play,
    Pause,
    Previous,
    Next,
    RepeatOff,
    RepeatAll,
    RepeatOne,
    ShuffleOff,
    ShuffleOn,
    AutoplayOff,
    AutoplayOn,
    Queue,
    Expand,
    Mini
};

// A round button with an icon drawn on it. ImGui's own buttons are text in a
// box; a player wants big round ones. It's an InvisibleButton underneath, so
// clicks, keyboard focus (Tab) and the tooltip all work like any other item.
// `primary` fills it with the text color. Returns true when clicked.
bool round_button(const char* id, const char* tooltip, Icon icon, float radius, bool primary,
                  bool enabled);

// The shade behind a modal question called `popup`: the window's background
// two thirds covering, drawn at full strength at once. Call it before the
// question's BeginPopupModal(), with ImGuiCol_ModalWindowDimBg transparent.
void shade_behind(const char* popup);

// A pill-shaped button, filled with the text color when `lit`.
bool chip(const char* label, bool lit);

// Puts the chip drawn next, `label`, beside the item just drawn, or under it when
// there's no room.
void chip_beside(const char* label);

// `text` at `pos` in the font pushed now, cut short with "…" to fit `width`.
// Returns true when it had to be cut, so the caller can offer the whole of it
// in a tooltip.
bool draw_fitted(ImDrawList& draw, ImVec2 pos, std::string_view text, float width, ImU32 color);

// A song's title, as draw_fitted(), with a small "E" after it when the song has
// explicit words.
bool draw_title(ImDrawList& draw, ImVec2 pos, std::string_view title, float width, ImU32 color,
                bool explicit_words);

// The small mark on the song that plays, where a list has the song's number. `at`
// is the middle of its left edge.
void draw_play_mark(ImDrawList& draw, ImVec2 at);

// How round a cover's corners are for a square `side` across, the same for
// real covers and the stand-in.
[[nodiscard]] float cover_rounding(float side);

// Stand-in artwork while a real cover loads, or when there's none (#320): a
// square with rounded corners in a gradient, a different pair of colors for
// each `which`, so playlists and search results are told apart at a glance.
void draw_cover(ImDrawList& draw, ImVec2 corner, float side, std::size_t which);

// Whether the mouse was just let go for a double-click's second time.
[[nodiscard]] bool ends_double_click();

// A word in small bold capitals, like the "VOL" label beside the volume.
void small_caps(const Fonts& fonts, const char* text, ImVec4 color);

} // namespace am::client
