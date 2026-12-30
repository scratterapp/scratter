#pragma once

#include <imgui.h>
// The stack of open popups isn't in the public API.
#include <imgui_internal.h>

#include <utility>

namespace am::client {

// Says when a popup or dialog has opened, once. ImGui hides a new one while it measures it, so it
// takes more frames than the event that opened it buys (FramePacer::on_event()).
class PopupWatch {
  public:
    // After each frame.
    [[nodiscard]] bool opened() {
        const ImGuiContext& context = *ImGui::GetCurrentContext();
        const ImGuiID top =
            context.OpenPopupStack.empty() ? 0 : context.OpenPopupStack.back().PopupId;
        return std::exchange(top_, top) != top && top != 0;
    }

  private:
    ImGuiID top_ = 0;
};

} // namespace am::client
