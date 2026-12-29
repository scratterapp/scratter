#pragma once

#include "client/theme.hpp"

#include <imgui.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace am::client {

ImU32 to_u32(ImVec4 c, float alpha = 1.0f);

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
    Mini,
    Left,
    Right
};

// InvisibleButton underneath for clicks, Tab nav, and tooltips.
bool round_button(const char* id, const char* tooltip, Icon icon, float radius, bool primary,
                  bool enabled);

// Call before BeginPopupModal with transparent ModalWindowDimBg.
void shade_behind(const char* popup);

bool chip(const char* label, bool lit);

void chip_beside(const char* label);

// Elides with "…"; returns true if truncated.
bool draw_fitted(ImDrawList& draw, ImVec2 pos, std::string_view text, float width, ImU32 color);

bool draw_title(ImDrawList& draw, ImVec2 pos, std::string_view title, float width, ImU32 color,
                bool explicit_words);

void draw_play_mark(ImDrawList& draw, ImVec2 at);

[[nodiscard]] float cover_rounding(float side);

// Deterministic gradient stand-in while real artwork loads (#320).
void draw_cover(ImDrawList& draw, ImVec2 corner, float side, std::size_t which,
                std::optional<float> rounding = std::nullopt);

[[nodiscard]] bool ends_double_click();

void small_caps(const Fonts& fonts, const char* text, ImVec4 color);

} // namespace am::client
