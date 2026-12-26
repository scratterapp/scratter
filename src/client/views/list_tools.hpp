#pragma once

// The box that narrows a list as you type (#623, #666), and the menu that sorts
// one.

#include "client/list_sort.hpp"
#include "client/views/imgui_flags.hpp"

#include <imgui.h>

#include <array>
#include <string_view>

namespace am::client {

struct FindBox {
    std::array<char, 128> text{};
    // A new one each time it's emptied from here, or ImGui puts back the words
    // it kept for a box that just lost the keyboard.
    int id = 0;

    [[nodiscard]] std::string_view words() const { return text.data(); }
    void clear() {
        text = {};
        ++id;
    }
};

// `chord` goes to it. Escape empties it, and then gives the keyboard back.
inline void find_box(const char* hint, FindBox& box, ImGuiKeyChord chord, const char* tooltip,
                     float width) {
    if (ImGui::IsKeyChordPressed(chord) && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) {
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::SetNextItemWidth(width);
    ImGui::PushID(box.id);
    ImGui::InputTextWithHint("##find", hint, box.text.data(), box.text.size(),
                             ImGuiInputTextFlags_EscapeClearsAll);
    ImGui::PopID();
    // The chord shows ImGui's focus, which keeps the player's keys from it: done
    // here, they're the player's again (player_takes_keys()).
    if (ImGui::IsItemDeactivated() &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
         ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))) {
        ImGui::SetNavCursorVisible(false);
    }
    ImGui::SetItemTooltip("%s", tooltip);
}

[[nodiscard]] constexpr const char* sort_label(ListSort sort) noexcept {
    switch (sort) {
    case ListSort::Added:
        return "Recently added";
    case ListSort::Artist:
        return "By artist";
    case ListSort::Name:
        break;
    }
    return "By name";
}

inline void sort_menu(ListSort& sort, bool by_artist, float width) {
    ImGui::SetNextItemWidth(width);
    // The list would take the pane's wide padding with it.
    const float em = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 0.5f, em * 0.5f});
    const bool open = ImGui::BeginCombo("##sort", sort_label(sort));
    ImGui::PopStyleVar();
    if (!open) {
        return;
    }
    for (const ListSort each : {ListSort::Name, ListSort::Added, ListSort::Artist}) {
        if ((each != ListSort::Artist || by_artist) &&
            ImGui::Selectable(sort_label(each), each == sort)) {
            sort = each;
        }
    }
    ImGui::EndCombo();
}

} // namespace am::client
