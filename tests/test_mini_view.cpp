// The mini player (src/client/views/mini_view.cpp) drawn without a window, like
// test_now_playing_view.cpp. The link points at a daemon that isn't there, so
// each command comes back NotConnected, which says it was sent.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/mini_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h> // what's under the mouse

#include <chrono>
#include <memory>
#include <optional>
#include <thread>

using am::client::Command;

namespace {

class Headless {
  public:
    explicit Headless(ImVec2 size) {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = size;
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
        io.Fonts->AddFontDefault();
    }
    Headless(const Headless&) = delete;
    Headless& operator=(const Headless&) = delete;
    ~Headless() { ImGui::DestroyContext(); }
};

struct Scene {
    explicit Scene(ImVec2 window = {400.0f, 160.0f}) : size(window), imgui(window) {
        state.status = am::client::LinkStatus::Connected;
        state.has_playback = true;
        state.playback = am::common::PlaybackState::Playing;
        state.volume_percent = 40;
        state.has_track = true;
        state.track_source = am::common::TrackSource::Tone;
        state.track_title = "A title far too long for a window this small to hold in one line";
        state.track_artist = "Tessellate";
        state.track_duration_micros = 263'000'000;
        state.position_micros = 83'000'000;
        am::client::DaemonLinkOptions options;
        options.name = "no_daemon_mini";
        auto started = am::client::DaemonLink::start(std::move(options), [] {});
        REQUIRE(started);
        link = std::move(*started);
    }

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        chord = chord || am::client::mini_chord_pressed();
        back = view.draw(fonts, state, telemetry, *link, keys, connected) || back;
        keys = {};
        ImGui::Render();
    }

    // Somewhere the mouse is over `id`, or nowhere when nothing answers to it.
    [[nodiscard]] std::optional<ImVec2> find(const char* id) {
        frame();
        const ImGuiID wanted = ImGui::FindWindowByName("mini player")->GetID(id);
        for (int y = 3; y < static_cast<int>(size.y); y += 6) {
            for (int x = 3; x < static_cast<int>(size.x); x += 6) {
                const ImVec2 at{static_cast<float>(x), static_cast<float>(y)};
                ImGui::GetIO().AddMousePosEvent(at.x, at.y);
                frame();
                if (ImGui::GetCurrentContext()->HoveredIdPreviousFrame == wanted) {
                    return at;
                }
            }
        }
        return std::nullopt;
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

    void press(ImGuiKey key) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(key, true);
        frame();
        io.AddKeyEvent(key, false);
        frame();
    }

    // Whether `command` was the last one sent, waiting for its answer.
    [[nodiscard]] bool sent(Command command) const {
        for (int i = 0; i < 200; ++i) {
            if (const auto r = link->state().last_result; r && r->command == command) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

    ImVec2 size;
    Headless imgui;
    am::client::Fonts fonts; // all null: the built-in font at each size
    am::client::DaemonState state;
    am::client::PlayerKeys keys;
    am::client::TelemetryReader telemetry{"no_daemon_mini"};
    std::unique_ptr<am::client::DaemonLink> link;
    am::client::MiniView view;
    bool connected = true;
    bool back = false;
    bool chord = false;
};

} // namespace

TEST_CASE("the mini player's buttons work the player (#672)", "[mini_view]") {
    Scene scene;
    for (const auto& [id, command] :
         {std::pair{"##previous", Command::Previous}, std::pair{"##playpause", Command::Pause},
          std::pair{"##next", Command::Next}}) {
        CAPTURE(id);
        const auto at = scene.find(id);
        REQUIRE(at.has_value());
        scene.click(*at);
        CHECK(scene.sent(command));
    }
    CHECK_FALSE(scene.back);
}

TEST_CASE("its own button and Escape ask for the big window (#672)", "[mini_view]") {
    Scene scene;
    scene.frame();
    CHECK_FALSE(scene.back);
    scene.press(ImGuiKey_Escape);
    CHECK(scene.back);

    scene.back = false;
    const auto at = scene.find("##full window");
    REQUIRE(at.has_value());
    CHECK_FALSE(scene.back);
    scene.click(*at);
    CHECK(scene.back);
}

TEST_CASE("Escape on the mini position bar drops the drag and stays mini (#672)", "[mini_view]") {
    Scene scene;
    const auto at = scene.find("##position");
    REQUIRE(at.has_value());
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    scene.frame();
    scene.frame();
    // Ctrl+M would leave the bar held in a view that's no longer drawn.
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    scene.press(ImGuiKey_M);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CHECK_FALSE(scene.chord);
    scene.press(ImGuiKey_Escape);
    CHECK_FALSE(scene.back);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    scene.frame();
    CHECK_FALSE(scene.sent(Command::Seek));
}

TEST_CASE("Ctrl+M is the mini player's, and M alone isn't (#672)", "[mini_view]") {
    Scene scene;
    scene.press(ImGuiKey_M);
    CHECK_FALSE(scene.chord);
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
    scene.press(ImGuiKey_M);
    CHECK(scene.chord);
}

TEST_CASE("the player's keys work while mini (#672)", "[mini_view]") {
    Scene scene;
    scene.keys.toggle = true;
    scene.frame();
    CHECK(scene.sent(Command::Toggle));
    scene.keys.next_presses = 1;
    scene.frame();
    CHECK(scene.sent(Command::Next));
    scene.keys.previous_presses = 1;
    scene.frame();
    CHECK(scene.sent(Command::Previous));
    scene.keys.volume_steps = 1;
    scene.frame();
    CHECK(scene.sent(Command::SetVolume));
    scene.keys.skips = -1; // Shift+Left (#747)
    scene.frame();
    CHECK(scene.sent(Command::Seek));
    CHECK(scene.view.seek_bar().shown(0) == scene.state.position_micros - 10'000'000);
}

TEST_CASE("the wheel over the mini player changes the volume, which shows a while (#749)",
          "[mini_view]") {
    Scene scene;
    scene.frame();
    CHECK_FALSE(scene.view.volume_shown());
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(200.0f, 20.0f);
    io.AddMouseWheelEvent(0.0f, 0.5f); // a touchpad's part of a step
    scene.frame();
    CHECK_FALSE(scene.view.volume_shown());
    io.AddMouseWheelEvent(0.0f, 0.5f);
    scene.frame();
    CHECK(scene.sent(Command::SetVolume));
    CHECK(scene.view.volume_shown());
    const auto wait = [&] {
        for (int i = 0; i < 120; ++i) {
            scene.frame();
        }
    };
    wait();
    CHECK_FALSE(scene.view.volume_shown());

    SECTION("also when something else changed it, and muted") {
        scene.state.volume_percent = 0;
        scene.frame();
        CHECK(scene.view.volume_shown());
    }
    SECTION("not one changed while it wasn't drawn") {
        ImGui::NewFrame();
        ImGui::Render();
        scene.state.volume_percent = 70;
        scene.frame();
        CHECK_FALSE(scene.view.volume_shown());
    }
    SECTION("not without the daemon") {
        scene.connected = false;
        io.AddMouseWheelEvent(0.0f, 1.0f);
        scene.frame();
        CHECK_FALSE(scene.view.volume_shown());
    }
}

TEST_CASE("without the daemon the mini player only offers the way back (#672)", "[mini_view]") {
    Scene scene;
    scene.connected = false;
    const auto at = scene.find("##playpause");
    if (at) {
        scene.click(*at);
    }
    scene.keys.toggle = true;
    scene.frame();
    CHECK_FALSE(scene.link->state().last_result.has_value());
    scene.press(ImGuiKey_Escape);
    CHECK(scene.back);
}

TEST_CASE("the mini player fits its smallest, default and a large size (#672)", "[mini_view]") {
    for (const ImVec2 size :
         {ImVec2{320.0f, 140.0f}, ImVec2{400.0f, 160.0f}, ImVec2{700.0f, 420.0f}}) {
        CAPTURE(size.x, size.y);
        Scene scene{size};
        for (const char* id :
             {"##full window", "##previous", "##playpause", "##next", "##position"}) {
            CAPTURE(id);
            CHECK(scene.find(id).has_value());
        }
        // Nothing is laid out past the edges.
        const ImGuiWindow* window = ImGui::FindWindowByName("mini player");
        CHECK(window->DC.CursorMaxPos.x <= size.x);
        CHECK(window->DC.CursorMaxPos.y <= size.y);
    }
}
