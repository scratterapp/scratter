#include "client/views/volume_input.hpp"

#include "client/views/drawing.hpp"

#include <imgui.h>

#include <cmath>

namespace am::client {

bool draw_volume_label(const Fonts& fonts, bool muted) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::PushFont(fonts.body_bold, kBodySize * 0.72f);
    const ImVec2 size = ImGui::CalcTextSize("VOL");
    ImGui::PopFont();
    // A little taller than the letters, so it's easy to hit.
    const float edge = em * 0.3f;
    ImGui::SetCursorScreenPos({at.x, at.y - edge});
    const bool clicked = ImGui::InvisibleButton("##mute", {size.x, size.y + edge * 2.0f});
    const bool hovered = ImGui::IsItemHovered();
    ImGui::SetItemTooltip(muted ? "Unmute (M)" : "Mute (M)");
    ImGui::SetCursorScreenPos(at);
    small_caps(fonts, "VOL", hovered ? kText : kTextDim);
    if (muted) {
        const float middle = at.y + size.y * 0.5f;
        ImGui::GetWindowDrawList()->AddLine({at.x - em * 0.1f, middle},
                                            {at.x + size.x + em * 0.1f, middle}, to_u32(kText),
                                            em * 0.1f);
    }
    return clicked;
}

int wheel_steps(float& turned) {
    if (!ImGui::IsItemHovered()) {
        turned = 0.0f;
        return 0;
    }
    ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
    turned += ImGui::GetIO().MouseWheel;
    const float whole = std::trunc(turned);
    turned -= whole;
    return static_cast<int>(whole);
}

} // namespace am::client
