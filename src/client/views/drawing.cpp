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
    case Icon::ShuffleOff:
    case Icon::ShuffleOn: {
        // Two lines that swap sides, each ending in an arrowhead on the right.
        // Off is drawn dimmer, like repeat.
        const ImU32 line = icon == Icon::ShuffleOff ? to_u32(kText, alpha * 0.5f) : ink;
        const float thick = r * 0.11f;
        for (const float side : {-1.0f, 1.0f}) {
            const float from = c.y - side * r * 0.22f;
            const float to = c.y + side * r * 0.22f;
            draw.PathLineTo({c.x - r * 0.42f, from});
            draw.PathLineTo({c.x - r * 0.22f, from});
            draw.PathLineTo({c.x + r * 0.08f, to});
            draw.PathLineTo({c.x + r * 0.26f, to});
            draw.PathStroke(line, thick);
            draw.AddTriangleFilled({c.x + r * 0.22f, to - r * 0.16f}, {c.x + r * 0.46f, to},
                                   {c.x + r * 0.22f, to + r * 0.16f}, line);
        }
        break;
    }
    case Icon::AutoplayOff:
    case Icon::AutoplayOn: {
        // An infinity sign: the music doesn't end. Off is drawn dimmer, like
        // repeat.
        const ImU32 line = icon == Icon::AutoplayOff ? to_u32(kText, alpha * 0.5f) : ink;
        constexpr float kPi = 3.14159265f;
        constexpr int kPoints = 40;
        for (int i = 0; i < kPoints; ++i) {
            const float t = 2.0f * kPi * static_cast<float>(i) / static_cast<float>(kPoints);
            const float wide = r * 0.50f / (1.0f + std::sin(t) * std::sin(t));
            draw.PathLineTo(
                {c.x + wide * std::cos(t), c.y + wide * std::sin(t) * std::cos(t) * 1.15f});
        }
        draw.PathStroke(line, r * 0.11f, ImDrawFlags_Closed);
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
    case Icon::Queue: {
        // Three lines, the last one shorter and followed by a play mark: what's
        // lined up to play.
        const float thick = r * 0.12f;
        for (const float y : {-0.30f, 0.0f}) {
            draw.AddRectFilled({c.x - r * 0.38f, c.y + r * y - thick * 0.5f},
                               {c.x + r * 0.38f, c.y + r * y + thick * 0.5f}, ink, thick * 0.5f);
        }
        draw.AddRectFilled({c.x - r * 0.38f, c.y + r * 0.30f - thick * 0.5f},
                           {c.x + r * 0.02f, c.y + r * 0.30f + thick * 0.5f}, ink, thick * 0.5f);
        draw.AddTriangleFilled({c.x + r * 0.14f, c.y + r * 0.14f},
                               {c.x + r * 0.14f, c.y + r * 0.46f},
                               {c.x + r * 0.40f, c.y + r * 0.30f}, ink);
        break;
    }
    case Icon::Expand: {
        // Four corner brackets, the usual "full screen" mark.
        const float thick = r * 0.12f;
        const float reach = r * 0.38f; // from the center to each corner
        const float arm = r * 0.24f;
        for (const float sx : {-1.0f, 1.0f}) {
            for (const float sy : {-1.0f, 1.0f}) {
                const ImVec2 bend{c.x + sx * reach, c.y + sy * reach};
                draw.AddLine(bend, {bend.x - sx * arm, bend.y}, ink, thick);
                draw.AddLine(bend, {bend.x, bend.y - sy * arm}, ink, thick);
            }
        }
        break;
    }
    case Icon::Mini: {
        // A screen with a small window in its corner: the mini player.
        const float thick = r * 0.10f;
        draw.AddRect({c.x - r * 0.44f, c.y - r * 0.32f}, {c.x + r * 0.44f, c.y + r * 0.32f}, ink,
                     r * 0.06f, thick);
        draw.AddRectFilled({c.x, c.y}, {c.x + r * 0.30f, c.y + r * 0.20f}, ink, r * 0.03f);
        break;
    }
    }
    return pressed && enabled;
}

void shade_behind(const char* popup) {
    // ImGui's own (ModalWindowDimBg) fades in over about ten frames, and
    // FramePacer draws only two after the click, so it would stop part way
    // until the next event.
    if (!ImGui::IsPopupOpen(popup)) {
        return;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList& behind = *ImGui::GetWindowDrawList();
    behind.PushClipRectFullScreen();
    behind.AddRectFilled(viewport->Pos,
                         {viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y},
                         to_u32(palette::kBackground, 0.65f));
    behind.PopClipRect();
}

// Left and right of a chip's label.
constexpr float kChipPadEms = 0.9f;

void chip_beside(const char* label) {
    const float em = ImGui::GetFontSize();
    const float width = ImGui::CalcTextSize(label, nullptr, true).x + 2.0f * kChipPadEms * em;
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    const float apart = em * 0.7f;
    if (ImGui::GetItemRectMax().x + apart + width <= right) {
        ImGui::SameLine(0.0f, apart);
    }
}

bool chip(const char* label, bool lit) {
    using namespace palette;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetFrameHeight() * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        {ImGui::GetFontSize() * kChipPadEms, ImGui::GetStyle().FramePadding.y});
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

void draw_play_mark(ImDrawList& draw, ImVec2 at) {
    const float size = ImGui::GetFontSize() * 0.7f;
    draw.AddTriangleFilled({at.x, at.y - size * 0.5f}, {at.x, at.y + size * 0.5f},
                           {at.x + size * 0.85f, at.y}, to_u32(palette::kText));
}

bool draw_fitted(ImDrawList& draw, ImVec2 pos, std::string_view text, float width, ImU32 color) {
    const std::string shown = elide(text, width, [](std::string_view t) {
        return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x;
    });
    draw.AddText(ImGui::GetFont(), ImGui::GetFontSize(), pos, color, shown.data(),
                 shown.data() + shown.size());
    return shown.size() != text.size();
}

bool draw_title(ImDrawList& draw, ImVec2 pos, std::string_view title, float width, ImU32 color,
                bool explicit_words) {
    if (!explicit_words) {
        return draw_fitted(draw, pos, title, width, color);
    }
    const float em = ImGui::GetFontSize();
    const float side = em * 0.9f;
    const FittedTitle fitted = fit_title(title, width, side, em * 0.4f, [](std::string_view t) {
        return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x;
    });
    draw.AddText(ImGui::GetFont(), em, pos, color, fitted.shown.data(),
                 fitted.shown.data() + fitted.shown.size());

    const ImVec2 corner{pos.x + fitted.badge_x, pos.y + (em - side) * 0.5f};
    draw.AddRectFilled(corner, {corner.x + side, corner.y + side}, to_u32(palette::kTextDim),
                       em * 0.2f);
    const float letter_size = em * 0.72f;
    const ImVec2 letter = ImGui::GetFont()->CalcTextSizeA(letter_size, side, 0.0f, "E");
    draw.AddText(ImGui::GetFont(), letter_size,
                 {corner.x + (side - letter.x) * 0.5f, corner.y + (side - letter.y) * 0.5f},
                 to_u32(palette::kBackground), "E");
    return fitted.shown.size() != title.size();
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

bool ends_double_click() {
    return ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
           ImGui::GetIO().MouseClickedLastCount[ImGuiMouseButton_Left] > 1;
}

} // namespace am::client
