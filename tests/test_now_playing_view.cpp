// The now-playing view (src/client/views/now_playing.cpp) drawn without a
// window: Dear ImGui runs headless with its built-in font, the mouse and keys
// are driven by hand, and nothing is rendered. The link points at a daemon
// that isn't there, so commands sent to it turn into a NotConnected result on
// link->state().last_result, letting tests verify what was or wasn't sent.

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/screen.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <thread>

using am::client::Command;
using am::client::NowPlayingView;
using am::client::PlayerKeys;
using am::client::Screen;

namespace {

class Headless {
  public:
    explicit Headless(ImVec2 size) {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = size;
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        io.Fonts->AddFontDefault();
    }
    Headless(const Headless&) = delete;
    Headless& operator=(const Headless&) = delete;
    ~Headless() { ImGui::DestroyContext(); }
};

struct Scene {
    Scene() {
        state.status = am::client::LinkStatus::Connected;
        state.connection_count = 1;
        state.has_playback = true;
        state.playback = am::common::PlaybackState::Playing;
        state.volume_percent = 50;
        state.has_track = true;
        state.track_source = am::common::TrackSource::Tone;
        state.track_title = "440 Hz test tone";
        state.has_auth = true;
        state.auth = am::common::AuthState::SignedIn;
        am::client::DaemonLinkOptions options;
        options.name = "no_daemon_np";
        auto started = am::client::DaemonLink::start(std::move(options), [] {});
        REQUIRE(started);
        link = std::move(*started);
    }

    void frame(PlayerKeys keys = {}) {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        view.draw(fonts, state, telemetry, *link, keys, screen);
        ImGui::Render();
    }

    void click(ImVec2 at) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at.x, at.y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    }

    void press_key(ImGuiKey key) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(key, true);
        frame();
        io.AddKeyEvent(key, false);
        frame();
    }

    // Waits briefly for a command result from the link thread.
    [[nodiscard]] std::optional<am::client::CommandResult> wait_for_command(Command command) const {
        for (int i = 0; i < 200; ++i) {
            if (const auto r = link->state().last_result; r && r->command == command) {
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return std::nullopt;
    }

    [[nodiscard]] bool sent_any_command() const {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        return link->state().last_result.has_value();
    }

    // Clicks the "Signed in" chip in the top-right corner, opening the modal.
    void open_sign_out_modal() {
        frame();
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        const float em = ImGui::GetFontSize();
        const float library_width = ImGui::CalcTextSize("Library").x + em * 1.8f;
        const float auth_width = ImGui::CalcTextSize("Signed in").x + em * 1.8f;
        const float x = size.x - em * 1.5f - library_width - em * 0.7f - auth_width * 0.5f;
        const float y = em * 1.2f + ImGui::GetFrameHeight() * 0.5f;
        click({x, y});
        REQUIRE(view.sign_out_confirm_open());
    }

    // Clicks either the Cancel or Sign out button inside the centered modal.
    void click_modal_button(bool confirm) {
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        const float em = ImGui::GetFontSize();
        const float wrap_width = std::min(em * 22.0f, std::max(em * 10.0f, size.x - em * 4.0f));
        const float content_right = size.x * 0.5f + wrap_width * 0.5f;
        const float cancel_width = ImGui::CalcTextSize("Cancel").x + em * 1.8f;
        const float confirm_width = ImGui::CalcTextSize("Sign out").x + em * 1.8f;
        const float gap = em * 0.7f;
        const float x = confirm ? content_right - confirm_width * 0.5f
                                : content_right - confirm_width - gap - cancel_width * 0.5f;
        for (int y = static_cast<int>(size.y * 0.5f);
             static_cast<float>(y) < size.y && view.sign_out_confirm_open(); y += 4) {
            click({x, static_cast<float>(y)});
        }
    }

    am::client::Fonts fonts;
    am::client::DaemonState state;
    am::client::TelemetryReader telemetry{"no_daemon_np"};
    std::unique_ptr<am::client::DaemonLink> link;
    NowPlayingView view{"software"};
    Screen screen = Screen::NowPlaying;
};

} // namespace

TEST_CASE("clicking Signed in opens confirmation modal and Cancel does not sign out",
          "[now_playing][view]") {
    for (const ImVec2 size : {ImVec2{960.0f, 600.0f}, ImVec2{640.0f, 400.0f}}) {
        const Headless imgui{size};
        Scene scene;

        scene.open_sign_out_modal();
        CHECK_FALSE(scene.sent_any_command());

        // Player keys are ignored while the confirmation dialog is up.
        scene.frame(PlayerKeys{.toggle = true, .volume_steps = 1});
        CHECK_FALSE(scene.sent_any_command());

        // Clicking behind the modal (e.g. the Library chip) is blocked.
        scene.click({size.x - 40.0f, 24.0f});
        CHECK(scene.screen == Screen::NowPlaying);
        CHECK(scene.view.sign_out_confirm_open());

        scene.click_modal_button(false);
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(scene.sent_any_command());

        // Clicking Signed in again reopens cleanly; Escape cancels it too.
        scene.open_sign_out_modal();
        scene.press_key(ImGuiKey_Escape);
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(scene.sent_any_command());
    }
}

TEST_CASE("confirming sign-out in the modal calls link.sign_out()", "[now_playing][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;

    scene.open_sign_out_modal();
    scene.click_modal_button(true);

    CHECK_FALSE(scene.view.sign_out_confirm_open());
    const auto result = scene.wait_for_command(Command::SignOut);
    REQUIRE(result.has_value());
    CHECK(result->command == Command::SignOut);
}

TEST_CASE("sign-out modal closes cleanly when auth leaves SignedIn", "[now_playing][view]") {
    const Headless imgui{{960.0f, 600.0f}};

    SECTION("another client signs out (SignedIn -> SignedOut)") {
        Scene scene;
        scene.open_sign_out_modal();

        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(scene.sent_any_command());

        // Returning to SignedIn later must not reopen the stale modal.
        scene.state.auth = am::common::AuthState::SignedIn;
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
    }

    SECTION("auth transitions to Checking or disappears") {
        Scene scene;
        scene.open_sign_out_modal();

        scene.state.auth = am::common::AuthState::Checking;
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());

        scene.state.auth = am::common::AuthState::SignedIn;
        scene.frame();
        scene.open_sign_out_modal();

        scene.state.has_auth = false;
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(scene.sent_any_command());
    }

    SECTION("daemon reconnects while modal is open") {
        Scene scene;
        scene.open_sign_out_modal();

        ++scene.state.connection_count;
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(scene.sent_any_command());
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
    }
}
