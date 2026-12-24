#include "client/views/auth_chip.hpp"

#include "client/now_playing_text.hpp"
#include "client/theme.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"

#include <imgui.h>

#include <string>

namespace am::client {

namespace {

constexpr const char* kConfirmSignOut = "##confirm sign out";

const char* chip_label(const DaemonState& state) {
    return state.auth == common::AuthState::SignedOut ? "Sign in"
                                                      : auth_label(state.auth, state.auth_problem);
}

} // namespace

float auth_chip_width(const DaemonState& state) {
    return ImGui::CalcTextSize(chip_label(state)).x + ImGui::GetFontSize() * 1.8f;
}

void auth_chip(const DaemonState& state, DaemonLink& link) {
    const bool signed_in = state.auth == common::AuthState::SignedIn;
    const bool signed_out = state.auth == common::AuthState::SignedOut;
    const bool refused = keyring_refused(state.auth, state.auth_problem);
    if (chip(chip_label(state), signed_in)) {
        if (signed_out) {
            link.sign_in();
        } else if (signed_in) {
            ImGui::OpenPopup(kConfirmSignOut);
        } else if (refused) {
            link.check_sign_in();
        }
    }
    const std::string tip = std::string(auth_explanation(state.auth, state.auth_problem)) +
                            (signed_out  ? " Click to sign in."
                             : signed_in ? " Click to sign out."
                             : refused   ? " Click to ask the keyring again."
                                         : "");
    ImGui::SetItemTooltip("%s", tip.c_str());
}

void confirm_sign_out(const DaemonState& state, DaemonLink& link, bool new_connection) {
    using namespace palette;
    // The shade behind the question, the background's color two thirds
    // covering, drawn at full strength at once. ImGui's
    // own (ModalWindowDimBg) fades in over about ten frames, and FramePacer
    // draws only two after the click, so it would stop part way until the
    // next event.
    if (ImGui::IsPopupOpen(kConfirmSignOut)) {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImDrawList& behind = *ImGui::GetWindowDrawList();
        behind.PushClipRectFullScreen();
        behind.AddRectFilled(
            viewport->Pos, {viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y},
            to_u32(kBackground, 0.65f));
        behind.PopClipRect();
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, {0.5f, 0.5f});
    constexpr ImGuiWindowFlags kQuestionFlags =
        flags(ImGuiWindowFlags_NoTitleBar, ImGuiWindowFlags_AlwaysAutoResize,
              ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoSavedSettings);
    // A step darker than the popup's usual kRaised, so the Cancel chip
    // (kRaised) shows on it.
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kSurface);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4{}); // the shade above instead
    const bool open = ImGui::BeginPopupModal(kConfirmSignOut, nullptr, kQuestionFlags);
    ImGui::PopStyleColor(2);
    if (!open) {
        return;
    }
    const bool still_applies =
        state.has_auth && state.auth == common::AuthState::SignedIn && !new_connection;
    ImGui::TextUnformatted("Sign out of Apple Music?");
    // What sign-out does: the daemon stops a full song (#263), forgets the
    // saved sign-in and empties the library.
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 22.0f);
    ImGui::TextUnformatted("A full song playing now stops. The saved sign-in is removed and "
                           "the playlists are emptied until you sign in again.");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::Dummy({0.0f, ImGui::GetFontSize() * 0.4f});
    if (chip("Cancel", false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) || !still_applies) {
        ImGui::CloseCurrentPopup();
    }
    // From the keyboard, Enter or space answers Cancel until the arrows move on.
    ImGui::SetItemDefaultFocus();
    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.7f);
    if (chip("Sign out", true) && still_applies) {
        link.sign_out();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace am::client
