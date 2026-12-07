// The now-playing view (src/client/views/now_playing.cpp) drawn without a
// window: Dear ImGui runs headless with its built-in font, the mouse and keys
// are driven by hand, and nothing is rendered. The link points at a daemon
// that isn't there, so commands sent to it turn into a NotConnected result on
// link->state().last_result, letting tests verify what was or wasn't sent.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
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
using am::client::RequestId;
using am::client::Screen;

namespace {

// Matches am-ui's keyboard navigation flag and layout padding/border metrics
// without loading the embedded TTF fonts.
class Headless {
  public:
    explicit Headless(ImVec2 size) {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = size;
        io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        io.Fonts->AddFontDefault();

        ImGuiStyle& style = ImGui::GetStyle();
        style.WindowPadding = {24.0f, 24.0f};
        style.FramePadding = {14.0f, 8.0f};
        style.ItemSpacing = {12.0f, 10.0f};
        style.WindowBorderSize = 0.0f;
        style.PopupBorderSize = 0.0f;
        style.FontSizeBase = am::client::kBodySize;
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

    // Simulates switching away from NowPlaying (e.g. daemon disconnected) and
    // calling dismiss_sign_out_modal() inside a frame that does not draw it.
    void dismiss_while_hidden() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        view.dismiss_sign_out_modal();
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

    // Waits up to 5 s (matching test_library_view.cpp) for a new command result.
    [[nodiscard]] std::optional<am::client::CommandResult> wait_for_command(Command command) {
        for (int i = 0; i < 500; ++i) {
            if (const auto r = link->state().last_result;
                r && r->id > last_seen_id_ && r->command == command) {
                last_seen_id_ = r->id;
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::nullopt;
    }

    [[nodiscard]] bool sent_new_command() {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        const auto r = link->state().last_result;
        if (r && r->id > last_seen_id_) {
            last_seen_id_ = r->id;
            return true;
        }
        return false;
    }

    [[nodiscard]] ImVec2 library_chip_center() const {
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        const float em = ImGui::GetFontSize();
        const float library_width = ImGui::CalcTextSize("Library").x + em * 1.8f;
        return {size.x - em * 1.5f - library_width * 0.5f,
                em * 1.2f + ImGui::GetFrameHeight() * 0.5f};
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
        REQUIRE_FALSE(view.sign_out_confirm_open());
    }

    am::client::Fonts fonts;
    am::client::DaemonState state;
    am::client::TelemetryReader telemetry{"no_daemon_np"};
    std::unique_ptr<am::client::DaemonLink> link;
    NowPlayingView view{"software"};
    Screen screen = Screen::NowPlaying;
    RequestId last_seen_id_ = 0;
};

} // namespace

TEST_CASE("clicking Signed in opens confirmation modal and Cancel does not sign out",
          "[now_playing][view]") {
    for (const ImVec2 size : {ImVec2{960.0f, 600.0f}, ImVec2{640.0f, 400.0f}}) {
        const Headless imgui{size};
        Scene scene;

        scene.open_sign_out_modal();
        CHECK_FALSE(scene.sent_new_command());

        // Player keys are ignored while the confirmation dialog is up.
        scene.frame(PlayerKeys{.toggle = true, .volume_steps = 1});
        CHECK_FALSE(scene.sent_new_command());

        // Clicking behind the modal (the Library chip) is blocked.
        scene.click(scene.library_chip_center());
        CHECK(scene.screen == Screen::NowPlaying);
        CHECK(scene.view.sign_out_confirm_open());

        scene.click_modal_button(false);
        CHECK_FALSE(scene.sent_new_command());

        // Clicking Signed in again reopens cleanly; Escape cancels it too.
        scene.open_sign_out_modal();
        scene.press_key(ImGuiKey_Escape);
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(scene.sent_new_command());
    }
}

TEST_CASE("confirming sign-out in the modal calls link.sign_out()", "[now_playing][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;

    scene.open_sign_out_modal();
    scene.click_modal_button(true);

    const auto result = scene.wait_for_command(Command::SignOut);
    REQUIRE(result.has_value());
    CHECK(result->command == Command::SignOut);
}

TEST_CASE("keyboard navigation in the sign-out modal defaults to Cancel and can confirm",
          "[now_playing][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;

    // Opening via mouse leaves keyboard nav hidden; the first Tab wakes focus
    // on the default-focused Cancel button, so Space cancels safely.
    scene.open_sign_out_modal();
    scene.press_key(ImGuiKey_Tab);
    scene.press_key(ImGuiKey_Space);
    CHECK_FALSE(scene.view.sign_out_confirm_open());
    CHECK_FALSE(scene.sent_new_command());

    // Tabbing once more moves focus from Cancel to Sign out; Space confirms.
    scene.open_sign_out_modal();
    scene.press_key(ImGuiKey_Tab);
    scene.press_key(ImGuiKey_Tab);
    scene.press_key(ImGuiKey_Space);
    CHECK_FALSE(scene.view.sign_out_confirm_open());
    const auto result = scene.wait_for_command(Command::SignOut);
    REQUIRE(result.has_value());
    CHECK(result->command == Command::SignOut);
}

TEST_CASE("sign-out modal closes cleanly when auth leaves SignedIn or view hides",
          "[now_playing][view]") {
    const Headless imgui{{960.0f, 600.0f}};

    SECTION("another client signs out (SignedIn -> SignedOut)") {
        Scene scene;
        scene.open_sign_out_modal();

        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(scene.sent_new_command());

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
        CHECK_FALSE(scene.sent_new_command());
    }

    SECTION("daemon reconnects while modal is open") {
        Scene scene;
        scene.open_sign_out_modal();

        ++scene.state.connection_count;
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(scene.sent_new_command());
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
    }

    SECTION("daemon disconnects and main_client dismisses hidden modal") {
        Scene scene;
        scene.open_sign_out_modal();

        scene.dismiss_while_hidden();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
        CHECK_FALSE(ImGui::IsPopupOpen(
            nullptr, am::client::flags(ImGuiPopupFlags_AnyPopupId, ImGuiPopupFlags_AnyPopupLevel)));
        CHECK_FALSE(scene.sent_new_command());

        // Calling dismiss again while already closed is a no-op, and drawing
        // NowPlayingView again later must not reopen the modal.
        scene.dismiss_while_hidden();
        scene.frame();
        CHECK_FALSE(scene.view.sign_out_confirm_open());
    }
}
