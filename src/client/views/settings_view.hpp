#pragma once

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
    SettingsView(ThemeId theme, std::string version, std::string repo_url = {})
        : theme_(theme), version_(std::move(version)), repo_url_(std::move(repo_url)) {}

    void draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link);

    [[nodiscard]] ThemeId theme() const { return theme_; }

    [[nodiscard]] const EqualizerPanel& equalizer() const { return equalizer_; }

  private:
    void draw_themes();
    void draw_auth_problems(const DaemonState& state) const;

    ThemeId theme_;
    EqualizerPanel equalizer_;
    std::string version_;
    std::string repo_url_;
    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;
};

} // namespace am::client
