#include "client/views/settings_view.hpp"

#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>

namespace am::client {

void SettingsView::draw(const Fonts& fonts) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Settings");
    ImGui::PopFont();
    ImGui::Dummy({0.0f, em * 0.8f});
    small_caps(fonts, "THEME", kTextDim);
    ImGui::Dummy({0.0f, em * 0.2f});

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

        // Up to the tick, picked or not, so a name isn't cut by a click.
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

} // namespace am::client
