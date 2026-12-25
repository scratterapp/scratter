#pragma once

// The settings pane (#464): which theme the window has (#470), the equalizer
// (#422), the Apple ID, and the version. The library view draws it in its middle pane while
// "Settings" is open in the side bar.
//
// For the theme it only says what was picked. main_client.cpp puts it on before the next
// frame, so no frame has two themes, and saves it (client/window_settings.hpp).

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/equalizer_panel.hpp"

#include <cstdint>
#include <string>
#include <utility>

namespace am::client {

class SettingsView {
  public:
    // `version` is the app's, for About. `repo_url` is where its source is,
    // for the links there; empty for none.
    SettingsView(ThemeId theme, std::string version, std::string repo_url = {})
        : theme_(theme), version_(std::move(version)), repo_url_(std::move(repo_url)) {}

    // Draws into the current ImGui window, from the cursor down. Call between
    // ImGui::NewFrame() and ImGui::Render().
    void draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link);

    // The theme picked.
    [[nodiscard]] ThemeId theme() const { return theme_; }

    [[nodiscard]] const EqualizerPanel& equalizer() const { return equalizer_; }

  private:
    void draw_themes();
    void draw_auth_problems(const DaemonState& state) const;

    ThemeId theme_;
    EqualizerPanel equalizer_;
    std::string version_;
    std::string repo_url_;
    std::uint64_t seen_connection_ = 0; // a new one closes the sign-out question
    RequestId results_after_ = 0;       // the newest answer from before that connection
};

} // namespace am::client
