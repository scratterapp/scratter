#include "client/views/drawing.hpp"

#include "client/library.hpp"
#include "common/app_name.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace am::client {

ImU32 to_u32(ImVec4 c, float alpha) {
    return ImGui::GetColorU32(ImVec4{c.x, c.y, c.z, c.w * alpha});
}

// It's drawn with circles only: about 50 shapes, redrawn only when the frame
// is (see FramePacer), so it costs nothing while idle.
void draw_record(ImDrawList& draw, ImVec2 window_pos, ImVec2 window_size, float label_alpha) {
    using namespace palette;
    const float radius = window_size.y * 0.62f;
    const ImVec2 center{window_pos.x + window_size.x * 0.80f, window_pos.y + window_size.y * 0.56f};

    // The vinyl, a shade darker than the background.
    draw.AddCircleFilled(center, radius, to_u32({0.043f, 0.035f, 0.031f, 1.0f}), 128);

    // Grooves: thin rings, every other one a touch brighter. Where light
    // would catch them (two short arcs on opposite sides), each ring gets a
    // brighter stretch on top.
    constexpr float kPi = 3.14159265f;
    const float groove_gap = std::max(4.0f, radius / 60.0f);
    const float inner = radius * 0.40f;
    const float outer = radius * 0.97f;
    for (int ring = 0;; ++ring) {
        const float r = inner + groove_gap * static_cast<float>(ring);
        if (!(r < outer)) { // NaN too, so a broken size draws no grooves
            break;
        }
        const float alpha = (ring % 2 == 0) ? 0.035f : 0.06f;
        draw.AddCircle(center, r, to_u32(kText, alpha), 128, 1.0f);
        for (const float start : {-0.78f * kPi, 0.22f * kPi}) {
            draw.PathArcTo(center, r, start, start + 0.16f * kPi, 24);
            draw.PathStroke(to_u32(kText, alpha * 1.6f), 1.0f);
        }
    }

    // The label, in the accent color, and the spindle hole.
    draw.AddCircleFilled(center, radius * 0.34f, to_u32(kAccent, label_alpha), 96);
    draw.AddCircle(center, radius * 0.25f, to_u32(kBackground, 0.25f), 96, 1.5f);
    draw.AddCircleFilled(center, std::max(3.0f, radius * 0.022f), to_u32(kBackground), 32);
}

void draw_app_label(const Fonts& fonts) {
    std::string label{am::common::kAppName};
    std::ranges::transform(label, label.begin(), [](char c) {
        return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
    });
    ImGui::PushFont(fonts.body_bold, kBodySize * 0.82f);
    ImGui::PushStyleColor(ImGuiCol_Text, palette::kAccent);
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
    ImVec4 fill = primary ? kAccent : kRaised;
    if (hovered && enabled) {
        fill = primary ? kAccentHover : kSurface;
    }
    const ImU32 ink = to_u32(primary ? kBackground : kText, alpha);
    const ImVec2 c{corner.x + radius, corner.y + radius};
    const float r = radius;
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    draw.AddCircleFilled(c, r, to_u32(fill, alpha), 48);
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
    case Icon::RepeatOff:
    case Icon::RepeatAll:
    case Icon::RepeatOne: {
        // A loop with an arrowhead, a gap at the top where it points on. Off
        // is drawn in a dimmer ink, and One has a "1" inside the loop.
        constexpr float kPi = 3.14159265f;
        const ImU32 loop = icon == Icon::RepeatOff ? to_u32(kText, alpha * 0.5f) : ink;
        const float ring = r * 0.38f;
        const float end = kPi * 1.62f;
        draw.PathArcTo(c, ring, kPi * 0.05f, end, 24);
        draw.PathStroke(loop, r * 0.11f);
        // The arrowhead at the end of the arc, pointing along it.
        const ImVec2 radial{std::cos(end), std::sin(end)};
        const ImVec2 along{-radial.y, radial.x};
        const ImVec2 tip{c.x + radial.x * ring + along.x * r * 0.22f,
                         c.y + radial.y * ring + along.y * r * 0.22f};
        const ImVec2 wing_a{c.x + radial.x * (ring + r * 0.17f) - along.x * r * 0.04f,
                            c.y + radial.y * (ring + r * 0.17f) - along.y * r * 0.04f};
        const ImVec2 wing_b{c.x + radial.x * (ring - r * 0.17f) - along.x * r * 0.04f,
                            c.y + radial.y * (ring - r * 0.17f) - along.y * r * 0.04f};
        draw.AddTriangleFilled(wing_a, tip, wing_b, loop);
        if (icon == Icon::RepeatOne) {
            const float stem = c.x + r * 0.04f;
            draw.AddLine({stem, c.y - r * 0.17f}, {stem, c.y + r * 0.17f}, ink, r * 0.09f);
            draw.AddLine({stem, c.y - r * 0.17f}, {stem - r * 0.1f, c.y - r * 0.09f}, ink,
                         r * 0.09f);
        }
        break;
    }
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
    ImGui::PushStyleColor(ImGuiCol_Button, lit ? kAccent : kRaised);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, lit ? kAccentHover : kSurface);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, lit ? kAccentHover : kSurface);
    ImGui::PushStyleColor(ImGuiCol_Text, lit ? kBackground : kText);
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

void draw_cover(ImDrawList& draw, ImVec2 corner, float side, std::size_t which) {
    struct Colors {
        ImVec4 light;
        ImVec4 dark;
    };
    constexpr std::array kColors{
        Colors{palette::kAccent, {0.12f, 0.05f, 0.04f, 1.0f}},
        Colors{{0.85f, 0.62f, 0.32f, 1.0f}, {0.18f, 0.10f, 0.05f, 1.0f}},
        Colors{{0.42f, 0.56f, 0.48f, 1.0f}, {0.06f, 0.10f, 0.08f, 1.0f}},
        Colors{{0.28f, 0.42f, 0.56f, 1.0f}, {0.04f, 0.06f, 0.09f, 1.0f}},
        Colors{{0.62f, 0.38f, 0.58f, 1.0f}, {0.09f, 0.05f, 0.09f, 1.0f}},
    };
    const Colors& c = kColors[which % kColors.size()];
    const ImVec2 far{corner.x + side, corner.y + side};
    draw.AddRectFilledMultiColor(corner, far, to_u32(c.light), to_u32(c.dark, 0.9f), to_u32(c.dark),
                                 to_u32(c.light, 0.85f));
    const ImVec2 center{corner.x + side * 0.68f, corner.y + side * 0.62f};
    const float inner = side * 0.12f;
    const float outer = side * 0.36f;
    const float gap = std::max(2.0f, side * 0.025f);
    for (int ring = 0;; ++ring) {
        const float r = inner + gap * static_cast<float>(ring);
        if (!(r < outer)) { // NaN too, so a broken size draws no rings
            break;
        }
        draw.AddCircle(center, r, to_u32(palette::kText, 0.10f), 48, 1.0f);
    }
    draw.AddCircleFilled(center, side * 0.08f, to_u32(palette::kBackground, 0.8f), 32);
}

} // namespace am::client
