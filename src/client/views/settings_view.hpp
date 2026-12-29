#pragma once

#include "client/daemon_link.hpp"
#include "client/sign_in_page.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/equalizer_panel.hpp"

#include <cstdint>
#include <string>
#include <utility>

namespace am::client {

class SettingsView {
  public:
    SettingsView(ThemeId theme, std::string version, std::string repo_url = {},
                 TextSize text_size = TextSize::Normal)
        : theme_(theme), text_size_(text_size), version_(std::move(version)),
          repo_url_(std::move(repo_url)) {}

    // Outlives this. Without one, signing in has no Copy address.
    void set_sign_in_page(SignInPage* page) { sign_in_page_ = page; }

    void draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link);

    [[nodiscard]] ThemeId theme() const { return theme_; }
    [[nodiscard]] TextSize text_size() const { return text_size_; }

    [[nodiscard]] const EqualizerPanel& equalizer() const { return equalizer_; }

  private:
    void draw_themes();
    void draw_text_sizes();
    void draw_auth_problems(const DaemonState& state) const;

    ThemeId theme_;
    TextSize text_size_;
    EqualizerPanel equalizer_;
    std::string version_;
    std::string repo_url_;
    SignInPage* sign_in_page_ = nullptr;
    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;
};

} // namespace am::client
