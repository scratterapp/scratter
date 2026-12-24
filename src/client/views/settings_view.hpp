#pragma once

// The settings pane (#464): for now, which theme the window has (#470). The
// library view draws it in its middle pane while "Settings" is open in the side
// bar.
//
// It only says what was picked. main_client.cpp puts it on before the next
// frame, so no frame has two themes, and saves it (client/window_settings.hpp).

#include "client/theme.hpp"

namespace am::client {

class SettingsView {
  public:
    explicit SettingsView(ThemeId theme) : theme_(theme) {}

    // Draws into the current ImGui window, from the cursor down. Call between
    // ImGui::NewFrame() and ImGui::Render().
    void draw(const Fonts& fonts);

    // The theme picked.
    [[nodiscard]] ThemeId theme() const { return theme_; }

  private:
    ThemeId theme_;
};

} // namespace am::client
