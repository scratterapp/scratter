// The waiting view (src/client/views/waiting_view.cpp) drawn without a window,
// the way tests/test_queue_view.cpp draws the queue: what it says for each
// state of the connection and of starting the daemon (#407), and its button.

#include "client/daemon_starter.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/waiting_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <algorithm>
#include <expected>
#include <optional>
#include <string>
#include <system_error>

using am::client::DaemonStarter;
using am::client::LinkStatus;

namespace {

// An ImGui context for one test, drawing nothing.
class Headless {
  public:
    Headless() {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {960.0f, 600.0f};
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        io.Fonts->AddFontDefault();
    }
    Headless(const Headless&) = delete;
    Headless& operator=(const Headless&) = delete;
    ~Headless() { ImGui::DestroyContext(); }
};

struct Scene {
    Scene() { state.looked = true; }

    // One frame; returns the words on it, with wrapped lines joined. ImGui
    // logs what it draws to a "clipboard" of the test's.
    std::string frame() {
        std::string text;
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = &text;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* copied) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) = copied;
        };
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::LogToClipboard();
        am::client::draw_waiting_view(fonts, state, starter);
        ImGui::LogFinish();
        ImGui::Render();
        platform.Platform_ClipboardUserData = nullptr;
        platform.Platform_SetClipboardTextFn = nullptr;

        std::ranges::replace(text, '\n', ' ');
        std::ranges::replace(text, '\r', ' ');
        const auto doubled =
            std::ranges::unique(text, [](char a, char b) { return a == ' ' && b == ' '; });
        text.erase(doubled.begin(), doubled.end());
        return text;
    }

    int launches = 0;
    std::optional<int> exit_code;
    std::error_code error;
    am::client::Fonts fonts; // all null: the built-in font at each size
    am::client::DaemonState state;
    DaemonStarter starter{[this] -> std::expected<DaemonStarter::Started, std::error_code> {
        ++launches;
        if (error) {
            return std::unexpected(error);
        }
        return DaemonStarter::Started{.exit_code = [this] { return exit_code; },
                                      .log_path = "the.log"};
    }};
};

bool says(const std::string& text, const char* part) { return text.contains(part); }

constexpr const char* kButton = "Start it again";

} // namespace

TEST_CASE("the waiting view says how the connection is doing", "[waiting_view]") {
    const Headless imgui;
    Scene scene;
    scene.state.status = LinkStatus::Connecting;
    CHECK(says(scene.frame(), "Saying hello to"));

    scene.state.status = LinkStatus::Failed;
    scene.state.error = std::make_error_code(std::errc::permission_denied);
    const std::string failed = scene.frame();
    CHECK(says(failed, "Can't reach"));
    CHECK(says(failed, scene.state.error.message().c_str()));
    CHECK_FALSE(says(failed, kButton));
}

TEST_CASE("the waiting view says how starting the daemon went", "[waiting_view]") {
    const Headless imgui;
    Scene scene;

    SECTION("under way") {
        scene.starter.follow(scene.state);
        const std::string text = scene.frame();
        CHECK(says(text, "Starting"));
        CHECK_FALSE(says(text, kButton));
    }
    SECTION("it couldn't be started") {
        scene.error = std::make_error_code(std::errc::no_such_file_or_directory);
        scene.starter.follow(scene.state);
        const std::string text = scene.frame();
        CHECK(says(text, "Couldn't start"));
        CHECK(says(text, scene.error.message().c_str()));
        CHECK(says(text, kButton));
    }
    SECTION("it stopped straight away") {
        scene.starter.follow(scene.state);
        scene.exit_code = 7;
        scene.starter.follow(scene.state);
        const std::string text = scene.frame();
        CHECK(says(text, "stopped as soon as it started"));
        CHECK(says(text, "Exit code 7. What went wrong is in the.log."));
        CHECK(says(text, kButton));
    }
}

TEST_CASE("the waiting view's button starts a daemon that stopped", "[waiting_view]") {
    const Headless imgui;
    Scene scene;
    scene.state.connection_count = 1;
    const std::string stopped = scene.frame();
    CHECK(says(stopped, "The music stopped with it."));
    CHECK_FALSE(says(stopped, "Start it in a terminal"));
    REQUIRE(says(stopped, kButton));

    // Tab to the view's only button and press it, as from the keyboard.
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    for (const ImGuiKey key : {ImGuiKey_Tab, ImGuiKey_Space}) {
        io.AddKeyEvent(key, true);
        scene.frame();
        scene.frame();
        io.AddKeyEvent(key, false);
        scene.frame();
        scene.frame();
    }
    CHECK(scene.launches == 1);
    const std::string starting = scene.frame();
    CHECK(says(starting, "Starting"));
    CHECK_FALSE(says(starting, kButton));
}

TEST_CASE("where the window can't start the daemon, it says how to", "[waiting_view]") {
    const Headless imgui;
    Scene scene;
    scene.starter = DaemonStarter{{}};
    const std::string waiting = scene.frame();
    CHECK(says(waiting, "Waiting for"));
    CHECK(says(waiting, "Start it in a terminal"));
    CHECK_FALSE(says(waiting, kButton));

    scene.state.connection_count = 1;
    const std::string stopped = scene.frame();
    CHECK(says(stopped, "The music stopped with it."));
    CHECK(says(stopped, "Start it in a terminal"));
    CHECK_FALSE(says(stopped, kButton));
}
