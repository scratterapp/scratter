#include "client/views/drawing.hpp"

#include "client/library.hpp"
#include "client/now_playing_text.hpp"
#include "common/app_name.hpp"

#include <algorithm>
#include <array>
#include <string>

namespace am::client {

ImU32 to_u32(ImVec4 c, float alpha) {
    return ImGui::GetColorU32(ImVec4{c.x, c.y, c.z, c.w * alpha});
}

void draw_app_label(const Fonts& fonts) {
    std::string label{am::common::kAppName};
    std::ranges::transform(label, label.begin(), [](char c) {
        return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
    });
    ImGui::PushFont(fonts.body_bold, kBodySize * 0.82f);
    ImGui::PushStyleColor(ImGuiCol_Text, palette::kTextDim);
    ImGui::TextUnformatted(label.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

bool round_button(const char* id, const char* tooltip, Icon icon, float radius, bool primary,
                  bool enabled) {
    using namespace palette;
    ImGui::BeginDisabled(!enabled);
    const ImVec2 corner = ImGui::GetCursorScreenPos();
    const bool pressed =
        ImGui::InvisibleButton(id, {radius * 2.0f, radius * 2.0f}, ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    ImGui::SetItemTooltip("%s", tooltip);
    ImGui::EndDisabled();

    const float alpha = enabled ? 1.0f : 0.35f;
    // The primary button is the text color: the accent is only for progress bars.
    const ImVec4 fill = primary ? kText : (hovered && enabled ? kSurface : kRaised);
    const float fill_alpha = primary && hovered && enabled ? 0.85f : 1.0f;
    const ImU32 ink = to_u32(primary ? kDeep : kText, alpha);
    const ImVec2 c{corner.x + radius, corner.y + radius};
    const float r = radius;
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    draw.AddCircleFilled(c, r, to_u32(fill, alpha * fill_alpha), 48);
    switch (icon) {
    case Icon::Play:
        // Nudged right of center: a triangle's weight sits toward its flat side.
        draw.AddTriangleFilled({c.x - r * 0.26f, c.y - r * 0.38f},
                               {c.x - r * 0.26f, c.y + r * 0.38f}, {c.x + r * 0.40f, c.y}, ink);
        break;
    case Icon::Pause:
        draw.AddRectFilled({c.x - r * 0.32f, c.y - r * 0.38f}, {c.x - r * 0.10f, c.y + r * 0.38f},
                           ink, r * 0.04f);
        draw.AddRectFilled({c.x + r * 0.10f, c.y - r * 0.38f}, {c.x + r * 0.32f, c.y + r * 0.38f},
                           ink, r * 0.04f);
        break;
    case Icon::Stop:
        draw.AddRectFilled({c.x - r * 0.30f, c.y - r * 0.30f}, {c.x + r * 0.30f, c.y + r * 0.30f},
                           ink, r * 0.06f);
        break;
    case Icon::Previous:
    case Icon::Next: {
        // A bar and a triangle pointing at it: |< for Previous, >| for Next.
        // The points go round the same way as Play's either way, which
        // ImGui's anti-aliased edges expect, so Previous swaps top and bottom.
        const float dir = icon == Icon::Next ? 1.0f : -1.0f;
        const float back = c.x - dir * r * 0.30f;
        draw.AddTriangleFilled({back, c.y - dir * r * 0.32f}, {back, c.y + dir * r * 0.32f},
                               {c.x + dir * r * 0.18f, c.y}, ink);
        const float bar = c.x + dir * r * 0.24f;
        draw.AddRectFilled({bar - r * 0.06f, c.y - r * 0.32f}, {bar + r * 0.06f, c.y + r * 0.32f},
                           ink, r * 0.03f);
        break;
    }
    }
    return pressed && enabled;
}

bool chip(const char* label, bool lit) {
    using namespace palette;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetFrameHeight() * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        {ImGui::GetFontSize() * 0.9f, ImGui::GetStyle().FramePadding.y});
    // Lit chips are the text color with dark ink, like the primary round button.
    const ImVec4 dimmed{kText.x, kText.y, kText.z, 0.85f};
    ImGui::PushStyleColor(ImGuiCol_Button, lit ? kText : kRaised);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, lit ? dimmed : kSurface);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, lit ? dimmed : kSurface);
    ImGui::PushStyleColor(ImGuiCol_Text, lit ? kDeep : kText);
    const bool pressed = ImGui::Button(label);
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
    return pressed;
}

void small_caps(const Fonts& fonts, const char* text, ImVec4 color) {
    ImGui::PushFont(fonts.body_bold, kBodySize * 0.72f);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

bool draw_fitted(ImDrawList& draw, ImVec2 pos, std::string_view text, float width, ImU32 color) {
    const std::string shown = elide(text, width, [](std::string_view t) {
        return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x;
    });
    draw.AddText(ImGui::GetFont(), ImGui::GetFontSize(), pos, color, shown.data(),
                 shown.data() + shown.size());
    return shown.size() != text.size();
}

float cover_rounding(float side) { return std::clamp(side * 0.05f, 3.0f, 16.0f); }

void draw_cover(ImDrawList& draw, ImVec2 corner, float side, std::size_t which) {
    struct Colors {
        ImVec4 light;
        ImVec4 dark;
    };
    constexpr std::array kColors{
        Colors{{0.40f, 0.42f, 0.40f, 1.0f}, {0.05f, 0.06f, 0.05f, 1.0f}},
        Colors{{0.85f, 0.62f, 0.32f, 1.0f}, {0.18f, 0.10f, 0.05f, 1.0f}},
        Colors{{0.42f, 0.56f, 0.48f, 1.0f}, {0.06f, 0.10f, 0.08f, 1.0f}},
        Colors{{0.28f, 0.42f, 0.56f, 1.0f}, {0.04f, 0.06f, 0.09f, 1.0f}},
        Colors{{0.62f, 0.38f, 0.58f, 1.0f}, {0.09f, 0.05f, 0.09f, 1.0f}},
    };
    const Colors& c = kColors[which % kColors.size()];
    // ImGui's four-color rectangle can't round its corners, so this draws a
    // rounded one in white and then colors each of its points along the
    // fade: light at the left edge to dark at the right, a little darker
    // lower down. The anti-aliased edge keeps its own alpha.
    const int first = draw.VtxBuffer.Size;
    draw.AddRectFilled(corner, {corner.x + side, corner.y + side}, IM_COL32_WHITE,
                       cover_rounding(side));
    for (int i = first; i < draw.VtxBuffer.Size; ++i) {
        ImDrawVert& v = draw.VtxBuffer[i];
        const float t = std::clamp(
            ((v.pos.x - corner.x) * 0.85f + (v.pos.y - corner.y) * 0.15f) / side, 0.0f, 1.0f);
        const ImVec4 mixed{
            c.light.x + (c.dark.x - c.light.x) * t, c.light.y + (c.dark.y - c.light.y) * t,
            c.light.z + (c.dark.z - c.light.z) * t, ImGui::ColorConvertU32ToFloat4(v.col).w};
        v.col = ImGui::ColorConvertFloat4ToU32(mixed);
    }
}

void SeekBar::follow(const DaemonState& state, std::uint64_t daemon_position,
                     std::uint64_t length) {
    if (!asked_ || held_) {
        return;
    }
    const bool answered = state.last_result && state.last_result->id >= asked_id_;
    const bool failed = answered && state.last_result->id == asked_id_ &&
                        state.last_result->outcome != CommandOutcome::Ok;
    const std::uint64_t apart =
        daemon_position > *asked_ ? daemon_position - *asked_ : *asked_ - daemon_position;
    const bool arrived = answered && apart < 1'000'000;
    if (failed || arrived || ImGui::GetTime() - asked_at_ > 2.0 || length == 0) {
        asked_.reset();
    }
}

void SeekBar::draw(const char* id, ImDrawList& draw, ImVec2 at, float width, float height,
                   std::uint64_t daemon_position, std::uint64_t length, DaemonLink& link) {
    using namespace palette;
    ImGui::SetCursorScreenPos(at);
    ImGui::InvisibleButton(id, {width, height});
    const bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemActive()) {
        held_ = true;
        asked_ = bar_position(ImGui::GetIO().MousePos.x, at.x, width, length);
    }
    if (ImGui::IsItemDeactivated() && held_) {
        held_ = false;
        asked_id_ = link.seek(*asked_);
        asked_at_ = ImGui::GetTime();
    }
    ImGui::SetItemTooltip("Drag to move through the track");
    const float fraction = std::clamp(
        static_cast<float>(shown(daemon_position)) / static_cast<float>(length), 0.0f, 1.0f);
    const float thick = hovered || held_ ? height * 0.3f : height * 0.2f;
    const float middle = at.y + height * 0.5f;
    draw.AddRectFilled({at.x, middle - thick * 0.5f}, {at.x + width, middle + thick * 0.5f},
                       to_u32(kRaised), thick);
    draw.AddRectFilled({at.x, middle - thick * 0.5f},
                       {at.x + width * fraction, middle + thick * 0.5f}, to_u32(kAccent), thick);
    if (hovered || held_) {
        draw.AddCircleFilled({at.x + width * fraction, middle}, height * 0.45f, to_u32(kAccent),
                             24);
    }
}

} // namespace am::client
