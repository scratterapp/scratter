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

void alert_text(const std::string& text) {
    if (text.empty()) {
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, palette::kAlert);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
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
    Shortcut{.keys = "Up, Down", .what = "Volume"},
    Shortcut{.keys = "M", .what = "Mute"},
    Shortcut{.keys = "Ctrl+F", .what = "Find a song in the open playlist, or an album"},
    Shortcut{.keys = "Ctrl+Shift+F", .what = "Find a playlist"},
    Shortcut{.keys = "Ctrl+M", .what = "Mini player, and back; the wheel over it is the volume"},
    Shortcut{.keys = "Tab", .what = "Move between buttons, then Space presses one"},
    Shortcut{.keys = "Esc", .what = "Give the keys back to the player, or leave Now playing"},
    Shortcut{.keys = "Ctrl+Q",
             .what = "Quit and stop the music. Closing the window keeps it playing"},
};

void draw_shortcuts() {
    const float what_x = ImGui::GetCursorPosX() + ImGui::GetFontSize() * 7.0f;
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
    draw_quit(state, link);
    ImGui::Dummy({0.0f, em * 0.8f});
    heading(fonts, "THEME");
    draw_themes();

    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "TEXT SIZE");
    draw_text_sizes();

    if (state.has_equalizer) {
        ImGui::Dummy({0.0f, em * 1.2f});
        heading(fonts, "EQUALIZER");
        equalizer_.draw(fonts, state, link, std::min(ImGui::GetContentRegionAvail().x, em * 27.0f));
    }

    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "APPLE ID");
    if (state.has_auth) {
        dim_text(auth_explanation(state.auth, state.auth_problem));
        ImGui::Dummy({0.0f, em * 0.3f});
        auth_chip(state, link);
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

// Beside the page's title.
void SettingsView::draw_quit(const DaemonState& state, DaemonLink& link) const {
    constexpr const char* kLabel = "Quit";
    const float wide = ImGui::CalcTextSize(kLabel).x + ImGui::GetFontSize() * 1.8f; // chip()'s
    ImGui::SameLine();
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - wide;
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right));
    if (chip(kLabel, false)) {
        link.quit();
    }
    ImGui::SetItemTooltip("Stops the music and closes the app completely (Ctrl+Q).\n"
                          "Closing the window keeps the music playing.");
    if (state.last_result && state.last_result->id > results_after_ &&
        state.last_result->command == Command::Quit) {
        alert_text(command_failure_text(*state.last_result, state.auth));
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
    alert_text(problem);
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
            draw.AddRectFilled(at, far, to_u32(picked ? kRaised : kSurface), em * 0.5f);
        }
        const Palette& colors = theme.colors;
        const ImVec2 card{at.x + em * 0.7f, at.y + em * 0.6f};
        const ImVec2 card_far{card.x + em * 3.0f, far.y - em * 0.6f};
        draw.AddRectFilled(card, card_far, to_u32(colors.background), em * 0.3f);
        draw.AddRect(card, card_far, to_u32(kTextDim, 0.5f), em * 0.3f);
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
