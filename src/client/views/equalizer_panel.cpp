#include "client/views/equalizer_panel.hpp"

#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>

namespace am::client {

namespace {

constexpr std::array<const char*, common::kEqualizerBands> kBandNames{
    "31", "62", "125", "250", "500", "1K", "2K", "4K", "8K", "16K"};

// The sliders count in half dBs, so an arrow key moves one by one of them.
constexpr int kStep = 5;
constexpr int kMaxSteps = common::kMaxEqualizerGain / kStep;
static_assert(kMaxSteps * kStep == common::kMaxEqualizerGain);

void centered(const char* text, float left, float width, float y, ImVec4 color) {
    const float x = left + (width - ImGui::CalcTextSize(text).x) * 0.5f;
    ImGui::GetWindowDrawList()->AddText({x, y}, to_u32(color), text);
}

} // namespace

std::string gain_text(std::int16_t tenths) {
    if (tenths == 0) {
        return "0";
    }
    std::array<char, 16> text{};
    std::snprintf(text.data(), text.size(), tenths % 10 == 0 ? "%+.0f" : "%+.1f", tenths / 10.0);
    return text.data();
}

void EqualizerPanel::follow(const DaemonState& state) {
    if (asked_) {
        const bool answered = state.last_result && state.last_result->id >= *asked_;
        const bool failed = answered && state.last_result->id == *asked_ &&
                            state.last_result->outcome != CommandOutcome::Ok;
        const bool newer = answered && state.last_result->id > *asked_;
        if (state.equalizer == shown_ || failed || newer) {
            asked_.reset();
        }
    }
    if (!asked_) {
        // A slider in the user's hand stays there; the rest can still change
        // elsewhere, and mustn't be sent back as it was.
        const std::int16_t in_hand = held_ ? shown_.gains[*held_] : std::int16_t{0};
        shown_ = state.equalizer;
        if (held_) {
            shown_.gains[*held_] = in_hand;
        }
    }
}

void EqualizerPanel::draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link,
                          float width) {
    using namespace palette;
    follow(state);
    const float em = ImGui::GetFontSize();
    common::EqualizerBody wanted = shown_;

    if (chip(shown_.on != 0 ? "On###equalizer" : "Off###equalizer", shown_.on != 0)) {
        wanted.on = shown_.on != 0 ? 0 : 1;
    }
    ImGui::SetItemTooltip(shown_.on != 0 ? "Turn the equalizer off" : "Turn the equalizer on");
    ImGui::Dummy({0.0f, em * 0.2f});

    // The presets, as many to a line as fit. Picking one turns it on.
    const float left = ImGui::GetCursorScreenPos().x;
    for (std::size_t i = 0; i < kEqualizerPresets.size(); ++i) {
        const EqualizerPreset& preset = kEqualizerPresets[i];
        const float wide = ImGui::CalcTextSize(preset.name).x + em * 1.8f; // chip()'s padding
        if (i > 0) {
            ImGui::SameLine(0.0f, em * 0.5f);
            if (ImGui::GetCursorScreenPos().x + wide > left + width) {
                ImGui::NewLine();
            }
        }
        if (chip(preset.name, shown_.on != 0 && shown_.gains == preset.gains)) {
            wanted.on = 1;
            wanted.gains = preset.gains;
        }
    }
    ImGui::Dummy({0.0f, em * 0.2f});

    const float slot = std::min(width / static_cast<float>(common::kEqualizerBands), em * 2.7f);
    const float bar = slot * 0.5f;
    const float height = em * 8.0f;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    held_.reset();
    ImGui::BeginDisabled(shown_.on == 0);
    ImGui::PushFont(fonts.body, kBodySize * 0.8f);
    const float line = ImGui::GetTextLineHeight();
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, bar * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, bar * 0.5f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, kRaised);
    const ImVec4 value_color = shown_.on != 0 ? kText : kTextDim;
    for (std::size_t band = 0; band < common::kEqualizerBands; ++band) {
        const float x = at.x + slot * static_cast<float>(band);
        centered(gain_text(shown_.gains[band]).c_str(), x, slot, at.y, value_color);
        ImGui::SetCursorScreenPos({x + (slot - bar) * 0.5f, at.y + line * 1.3f});
        ImGui::PushID(static_cast<int>(band));
        const int gain = shown_.gains[band];
        int steps = (gain + (gain < 0 ? -kStep : kStep) / 2) / kStep;
        if (ImGui::VSliderInt("##gain", {bar, height}, &steps, -kMaxSteps, kMaxSteps, "",
                              ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
            wanted.gains[band] = static_cast<std::int16_t>(steps * kStep);
        }
        if (ImGui::IsItemActive()) {
            held_ = band;
        }
        ImGui::PopID();
        centered(kBandNames[band], x, slot, at.y + line * 1.6f + height, kTextDim);
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    ImGui::PopFont();
    ImGui::EndDisabled();
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy({slot * static_cast<float>(common::kEqualizerBands), height + line * 2.6f});

    if (wanted != shown_) {
        shown_ = wanted;
        asked_ = link.set_equalizer(wanted);
    }
}

} // namespace am::client
