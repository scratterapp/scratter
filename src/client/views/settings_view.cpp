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

} // namespace

void SettingsView::draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link) {
    const float em = ImGui::GetFontSize();
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Settings");
    ImGui::PopFont();
    ImGui::Dummy({0.0f, em * 0.8f});
    heading(fonts, "THEME");
    draw_themes();

    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "APPLE ID");
    if (state.has_auth) {
        dim_text(auth_explanation(state.auth, state.auth_problem));
        ImGui::Dummy({0.0f, em * 0.3f});
        auth_chip(state, link);
    } else {
        dim_text("Checking Apple ID sign-in\xE2\x80\xA6");
    }

    ImGui::Dummy({0.0f, em * 1.2f});
    heading(fonts, "ABOUT");
    const std::string about = std::string{common::kAppName} + " " + version_;
    ImGui::TextUnformatted(about.c_str());
    dim_text("An unofficial player for Apple Music. Not made by or connected with Apple.");
    if (!repo_url_.empty()) {
        ImGui::Dummy({0.0f, em * 0.3f});
        // Open in the browser; hovering one shows its address.
        ImGui::TextLinkOpenURL("Privacy", (repo_url_ + "/blob/main/PRIVACY.md").c_str());
        ImGui::SameLine(0.0f, em * 1.2f);
        ImGui::TextLinkOpenURL("License", (repo_url_ + "/blob/main/LICENSE").c_str());
    }

    const bool new_connection = state.connection_count != seen_connection_;
    seen_connection_ = state.connection_count;
    confirm_sign_out(state, link, new_connection); // last: its shade goes over the rest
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
        // A small picture of it: its background, with its text and its accent.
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

        draw.AddText({card_far.x + em * 0.9f, at.y + (row.y - em) * 0.5f}, to_u32(kText),
                     theme.name);
        if (picked) {
            const ImVec2 mark{far.x - em * 1.7f, at.y + row.y * 0.5f};
            const std::array<ImVec2, 3> tick{{{mark.x, mark.y},
                                              {mark.x + em * 0.25f, mark.y + em * 0.25f},
                                              {mark.x + em * 0.75f, mark.y - em * 0.3f}}};
            draw.AddPolyline(tick.data(), static_cast<int>(tick.size()), to_u32(kText), em * 0.12f);
        }
    }
}

} // namespace am::client
