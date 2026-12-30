#include "client/views/settings_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/auth_chip.hpp"
#include "client/views/drawing.hpp"
#include "common/app_name.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>

namespace am::client {

namespace {

void heading(const Fonts& fonts, const char* text) {
    small_caps(fonts, text, palette::kTextDim);
    ImGui::Dummy({0.0f, ImGui::GetFontSize() * 0.2f});
}

void dim_text(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette::kTextDim);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

// What the keys do (take_player_key() in main_client.cpp, and ImGui's own).
struct Shortcut {
    const char* keys;
    const char* what;
};
constexpr std::array kShortcuts{
    Shortcut{.keys = "Space", .what = "Play or pause"},
    Shortcut{.keys = "Left, Right", .what = "Previous or next song"},
    Shortcut{.keys = "Shift+Left, Right", .what = "10 seconds back or forward"},
    Shortcut{.keys = "Up, Down", .what = "Volume"},
    Shortcut{.keys = "M", .what = "Mute"},
    Shortcut{.keys = "S, R", .what = "Shuffle, repeat"},
    Shortcut{.keys = "Q", .what = "Show or hide the queue"},
    Shortcut{.keys = "Ctrl+F", .what = "Find a song in the open playlist, or an album"},
    Shortcut{.keys = "Ctrl+Shift+F", .what = "Find a playlist"},
    Shortcut{.keys = "Ctrl+1 to 5", .what = "Home, Search, Albums, Songs and Settings"},
    Shortcut{.keys = "Ctrl+M", .what = "Mini player, and back; the wheel over it is the volume"},
    Shortcut{.keys = "Tab", .what = "Move between buttons, then Space presses one"},
    Shortcut{.keys = "Esc", .what = "Give the keys back to the player, or leave Now playing"},
    Shortcut{.keys = "Ctrl+Q", .what = "Quit and stop the music"},
};

void draw_shortcuts() {
    const float what_x = ImGui::GetCursorPosX() + ImGui::GetFontSize() * 8.5f;
    for (const Shortcut& shortcut : kShortcuts) {
        ImGui::TextUnformatted(shortcut.keys);
        ImGui::SameLine(what_x);
        dim_text(shortcut.what);
    }
}

} // namespace

void SettingsView::draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link) {
    const bool new_connection = state.connection_count != seen_connection_;
    if (new_connection) {
        seen_connection_ = state.connection_count;
        results_after_ = state.last_result ? state.last_result->id : 0;
    }
    const float em = ImGui::GetFontSize();
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Settings");
    ImGui::PopFont();
    ImGui::Dummy({0.0f, em * 0.8f});
    heading(fonts, "THEME");
    draw_themes();

    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "TEXT SIZE");
    draw_text_sizes();

    draw_login_start(fonts);

    if (state.has_equalizer) {
        ImGui::Dummy({0.0f, em * 1.2f});
        heading(fonts, "EQUALIZER");
        equalizer_.draw(fonts, state, link, std::min(ImGui::GetContentRegionAvail().x, em * 27.0f));
    }

    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "APPLE ID");
    if (state.has_auth) {
        if (state.auth == common::AuthState::SigningIn && sign_in_page_ != nullptr) {
            sign_in_help(*sign_in_page_, state, link);
        } else {
            dim_text(auth_explanation(state.auth, state.auth_problem));
            ImGui::Dummy({0.0f, em * 0.3f});
            auth_chip(state, link);
        }
        draw_auth_problems(state);
    } else {
        dim_text("Checking Apple ID sign-in\xE2\x80\xA6");
    }

    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "KEYBOARD");
    draw_shortcuts();

    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "ABOUT");
    const std::string about = std::string{common::kAppName} + " " + version_;
    ImGui::TextUnformatted(about.c_str());
    dim_text("An unofficial player for Apple Music. Not made by or connected with Apple.");
    if (!repo_url_.empty()) {
        ImGui::Dummy({0.0f, em * 0.3f});
        ImGui::TextLinkOpenURL("Privacy", (repo_url_ + "/blob/main/PRIVACY.md").c_str());
        ImGui::SameLine(0.0f, em * 1.2f);
        ImGui::TextLinkOpenURL("License", (repo_url_ + "/blob/main/LICENSE").c_str());
    }

    confirm_sign_out(state, link, new_connection);
}

void SettingsView::read_login_start() { starts_at_login_ = login_start_.enabled(); }

void SettingsView::draw_login_start(const Fonts& fonts) {
    if (!login_start_.enabled || !login_start_.set) {
        return;
    }
    // Read each time the page opens: the user can also switch it off outside the app.
    if (login_start_frame_ != ImGui::GetFrameCount() - 1) {
        login_start_problem_ = {};
        read_login_start();
    }
    login_start_frame_ = ImGui::GetFrameCount();
    if (!starts_at_login_ && starts_at_login_.error() == std::errc::function_not_supported) {
        return;
    }
    const float em = ImGui::GetFontSize();
    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "START AT LOGIN");
    dim_text("Starts the player in the background when you log in to this computer. The window "
             "stays closed, and nothing plays by itself.");
    ImGui::Dummy({0.0f, em * 0.3f});
    ImGui::PushID("login start");
    for (const bool on : {true, false}) {
        if (chip(on ? "On" : "Off", starts_at_login_ == on)) {
            const auto changed = login_start_.set(on);
            login_start_problem_ = changed ? std::error_code{} : changed.error();
            read_login_start();
        }
        ImGui::SameLine(0.0f, em * 0.5f);
    }
    ImGui::NewLine();
    ImGui::PopID();
    const std::error_code problem =
        starts_at_login_ ? login_start_problem_ : starts_at_login_.error();
    if (problem) {
        const std::string text =
            (starts_at_login_ ? "Couldn't change it: " : "Couldn't check it: ") + problem.message();
        ImGui::PushStyleColor(ImGuiCol_Text, palette::kAlert);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
}

void SettingsView::draw_auth_problems(const DaemonState& state) const {
    std::string problem;
    if (state.auth_problem != common::AuthProblem::None &&
        !keyring_refused(state.auth, state.auth_problem)) {
        problem = auth_problem_text(state.auth_problem);
    }
    if (state.last_result && state.last_result->id > results_after_) {
        const Command asked = state.last_result->command;
        if (asked == Command::SignIn || asked == Command::SignOut ||
            asked == Command::CheckSignIn) {
            const std::string failure = command_failure_text(*state.last_result, state.auth);
            if (!problem.empty() && !failure.empty()) {
                problem += '\n';
            }
            problem += failure;
        }
    }
    if (problem.empty()) {
        return;
    }
    ImGui::Dummy({0.0f, ImGui::GetFontSize() * 0.3f});
    ImGui::PushStyleColor(ImGuiCol_Text, palette::kAlert);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(problem.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

void SettingsView::draw_themes() {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const ImVec2 row{std::min(ImGui::GetContentRegionAvail().x, em * 26.0f), em * 3.0f};
    for (const Theme& theme : kThemes) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const ImVec2 far{at.x + row.x, at.y + row.y};
        if (ImGui::InvisibleButton(theme.key, row, ImGuiButtonFlags_EnableNav)) {
            theme_ = theme.id;
        }
        const bool picked = theme_ == theme.id;
        if (picked || ImGui::IsItemHovered()) {
            draw.AddRectFilled(at, far, to_u32(picked ? kRaised : kHover), em * 0.5f);
        }
        const Palette& colors = theme.colors;
        const ImVec2 card{at.x + em * 0.7f, at.y + em * 0.6f};
        const ImVec2 card_far{card.x + em * 3.0f, far.y - em * 0.6f};
        if (theme.layout == Layout::Sleeve) { // a made-up cover's
            draw.AddRectFilledMultiColor(card, card_far, IM_COL32(94, 45, 52, 255),
                                         IM_COL32(128, 62, 28, 255), IM_COL32(52, 34, 78, 255),
                                         IM_COL32(74, 38, 62, 255));
        } else {
            draw.AddRectFilled(card, card_far, to_u32(colors.background), em * 0.3f);
        }
        draw.AddRect(card, card_far, to_u32(kTextDim, 0.5f),
                     theme.layout == Layout::Sleeve ? 0.0f : em * 0.3f);
        const float middle = (card.y + card_far.y) * 0.5f;
        draw.AddRectFilled({card.x + em * 0.5f, middle - em * 0.35f},
                           {card.x + em * 1.9f, middle - em * 0.15f}, to_u32(colors.text));
        draw.AddRectFilled({card.x + em * 0.5f, middle + em * 0.15f},
                           {card.x + em * 2.5f, middle + em * 0.35f}, to_u32(colors.accent));

        const float name_x = card_far.x + em * 0.9f;
        draw_fitted(draw, {name_x, at.y + (row.y - em) * 0.5f}, theme.name,
                    far.x - em * 2.2f - name_x, to_u32(kText));
        if (picked) {
            const ImVec2 mark{far.x - em * 1.7f, at.y + row.y * 0.5f};
            const std::array<ImVec2, 3> tick{{{mark.x, mark.y},
                                              {mark.x + em * 0.25f, mark.y + em * 0.25f},
                                              {mark.x + em * 0.75f, mark.y - em * 0.3f}}};
            draw.AddPolyline(tick.data(), static_cast<int>(tick.size()), to_u32(kText), em * 0.12f);
        }
    }
}

void SettingsView::draw_text_sizes() {
    const float em = ImGui::GetFontSize();
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    for (const TextSizeChoice& size : kTextSizes) {
        if (size.id != kTextSizes[0].id) {
            ImGui::SameLine(0.0f, em * 0.5f);
            // As many to a line as fit.
            const float wide = ImGui::CalcTextSize(size.name).x + em * 1.8f; // chip()'s padding
            if (ImGui::GetCursorScreenPos().x + wide > right) {
                ImGui::NewLine();
            }
        }
        if (chip(size.name, text_size_ == size.id)) {
            text_size_ = size.id;
        }
    }
}

} // namespace am::client
