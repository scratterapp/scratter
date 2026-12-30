// A dialog has to be on the screen by the time the window goes back to sleep.

#include "client/frame_pacer.hpp"
#include "client/popup_watch.hpp"
#include "client/views/imgui_flags.hpp"

#include <catch2/catch_test_macros.hpp>
#include <imgui.h>
#include <imgui_internal.h>

#include <cstdint>

using am::client::FramePacer;
using am::client::PopupWatch;

namespace {

class Window {
  public:
    Window() {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {960.0f, 600.0f};
        io.DeltaTime = 1.0f / 60.0f;
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        settle();
    }
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;
    ~Window() { ImGui::DestroyContext(); }

    // As main_client.cpp does: draws until nothing asks for another frame.
    void settle() {
        for (int frame = 0; frame < 20 && pacer.should_draw(now); ++frame) {
            draw();
            pacer.on_frame_drawn(now);
            if (popups.opened()) {
                pacer.on_event();
                ++times_opened;
            }
            now += 16;
        }
        CHECK_FALSE(pacer.should_draw(now));
    }

    void mouse(bool down) {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, down);
        pacer.on_event();
        settle();
    }

    [[nodiscard]] static bool dialog_shown() {
        const ImGuiContext& context = *ImGui::GetCurrentContext();
        const ImGuiWindow* window =
            context.OpenPopupStack.empty() ? nullptr : context.OpenPopupStack.back().Window;
        return window != nullptr && window->WasActive && !window->Hidden;
    }

    int times_opened = 0;
    bool close = false;

  private:
    // The dialog comes first, so it begins the frame after the click, like Save's (#725).
    void draw() const {
        ImGui::NewFrame();
        if (ImGui::BeginPopupModal("dialog", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("A question");
            if (close) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        ImGui::SetNextWindowPos({0.0f, 0.0f});
        ImGui::SetNextWindowSize({200.0f, 200.0f});
        ImGui::Begin("window", nullptr, ImGuiWindowFlags_NoDecoration);
        const bool clicked = ImGui::Button("Ask", {180.0f, 180.0f});
        ImGui::End();
        if (clicked) {
            ImGui::OpenPopup("dialog");
        }
        ImGui::Render();
    }

    FramePacer pacer;
    PopupWatch popups;
    std::uint64_t now = 0;
};

} // namespace

TEST_CASE("a dialog opened by a click shows before the window sleeps again (#866)",
          "[frame_pacer]") {
    Window window;
    CHECK(window.times_opened == 0);
    ImGui::GetIO().AddMousePosEvent(100.0f, 100.0f);
    window.mouse(true);
    CHECK_FALSE(Window::dialog_shown());
    window.mouse(false);
    CHECK(Window::dialog_shown());
    CHECK(window.times_opened == 1); // it asks once, or the window would never sleep

    window.close = true;
    window.mouse(false);
    CHECK_FALSE(Window::dialog_shown());
    CHECK(window.times_opened == 1);
}
