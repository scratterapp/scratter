#pragma once

#include "client/daemon_link.hpp"
#include "client/sign_in_page.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/equalizer_panel.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <system_error>
#include <utility>

namespace am::client {

// Starting the daemon at login (#444), and how to change it. Without them, or where the platform
// has no such thing, Settings doesn't show it.
struct LoginStart {
    std::function<std::expected<bool, std::error_code>()> enabled;
    std::function<std::expected<void, std::error_code>(bool on)> set;
};

class SettingsView {
  public:
    SettingsView(ThemeId theme, std::string version, std::string repo_url = {},
                 TextSize text_size = TextSize::Normal)
        : theme_(theme), text_size_(text_size), version_(std::move(version)),
          repo_url_(std::move(repo_url)) {}

    // Outlives this. Without one, signing in has no Copy address.
    void set_sign_in_page(SignInPage* page) { sign_in_page_ = page; }
    void set_login_start(LoginStart login_start) { login_start_ = std::move(login_start); }

    void draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link);

    [[nodiscard]] ThemeId theme() const { return theme_; }
    [[nodiscard]] TextSize text_size() const { return text_size_; }

    [[nodiscard]] const EqualizerPanel& equalizer() const { return equalizer_; }

  private:
    void draw_themes();
    void draw_text_sizes();
    void draw_login_start(const Fonts& fonts);
    void read_login_start();
    void draw_auth_problems(const DaemonState& state) const;

    ThemeId theme_;
    TextSize text_size_;
    EqualizerPanel equalizer_;
    std::string version_;
    std::string repo_url_;
    SignInPage* sign_in_page_ = nullptr;
    LoginStart login_start_;
    std::expected<bool, std::error_code> starts_at_login_ = false;
    std::error_code login_start_problem_; // the last change didn't work
    int login_start_frame_ = -1;          // the last one it was drawn in
    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;
};

} // namespace am::client
