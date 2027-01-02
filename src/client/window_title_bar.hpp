#pragma once

// Keeps the window's title bar in the color of what's under it.

#include "title_bar.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>

namespace am::client {

[[nodiscard]] inline pal::TitleBarColor title_bar_color(const ImVec4& color) {
    const auto byte = [](float v) {
        return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
    };
    return {.red = byte(color.x), .green = byte(color.y), .blue = byte(color.z)};
}

class TitleBar {
  public:
    // Cheap to call every frame: it only asks the system when a color has changed.
    void follow(SDL_Window* window, const ImVec4& background, const ImVec4& text) {
        const std::pair wanted{title_bar_color(background), title_bar_color(text)};
        if (shown_ == wanted) {
            return;
        }
        shown_ = wanted;
        void* const native = SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                    SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
        matches_ = pal::set_title_bar_colors(native, wanted.first, wanted.second).has_value();
    }

    // False where the desktop picks the title bar's color itself.
    [[nodiscard]] bool matches() const { return matches_; }

    // The system went light or dark, and SDL put the title bar along with it.
    void system_theme_changed() { shown_.reset(); }

  private:
    std::optional<std::pair<pal::TitleBarColor, pal::TitleBarColor>> shown_;
    bool matches_ = false;
};

} // namespace am::client
