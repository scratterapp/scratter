#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/seek_bar.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <cstdint>
#include <memory>
#include <utility>

using am::client::Command;
using am::client::CommandOutcome;
using am::client::CommandResult;
using am::client::DaemonState;
using am::client::SeekBar;

namespace {

constexpr std::uint64_t kLength = 200'000'000;
constexpr ImVec2 kBarAt{20.0f, 20.0f};
constexpr float kBarWidth = 400.0f;
constexpr float kBarHeight = 16.0f;
constexpr ImVec2 kMiddle{kBarAt.x + kBarWidth * 0.5f, kBarAt.y + kBarHeight * 0.5f};
constexpr std::uint64_t kHalfway = kLength / 2;

class Scene {
  public:
    Scene() {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {480.0f, 120.0f};
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        io.Fonts->AddFontDefault();
        am::client::DaemonLinkOptions options;
        options.name = "no_daemon_seek_bar";
        auto started = am::client::DaemonLink::start(std::move(options), [] {});
        REQUIRE(started);
        link = std::move(*started);
        state.status = am::client::LinkStatus::Connected;
        state.connection_count = 1;
    }
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;
    ~Scene() { ImGui::DestroyContext(); }

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0.0f, 0.0f});
        ImGui::SetNextWindowSize({480.0f, 120.0f});
        ImGui::Begin("bar", nullptr,
                     am::client::flags(ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove));
        bar.follow(state, position, kLength);
        bar.draw("##position", *ImGui::GetWindowDrawList(), kBarAt, kBarWidth, kBarHeight, position,
                 kLength, *link);
        ImGui::End();
        ImGui::Render();
    }

    void click_middle() {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(kMiddle.x, kMiddle.y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    }

    DaemonState state;
    std::uint64_t position = 0;
    SeekBar bar;
    std::unique_ptr<am::client::DaemonLink> link;
};

} // namespace

TEST_CASE("a click on the bar holds its place until the daemon is there", "[seek_bar]") {
    Scene scene;
    scene.frame();
    CHECK_FALSE(scene.bar.asked());
    scene.click_middle();
    REQUIRE(scene.bar.asked());
    CHECK(scene.bar.shown(0) == kHalfway);

    scene.frame();
    CHECK(scene.bar.asked());

    scene.state.last_result = CommandResult{1, Command::Seek, CommandOutcome::Ok};
    scene.frame();
    CHECK(scene.bar.asked());
    scene.position = kHalfway;
    scene.frame();
    CHECK_FALSE(scene.bar.asked());
}

TEST_CASE("a result from before a reconnect doesn't end a pending seek", "[seek_bar]") {
    Scene scene;
    scene.state.last_result = CommandResult{5, Command::Pause, CommandOutcome::Ok};
    scene.state.connection_count = 2;
    scene.frame();
    scene.position = kHalfway;
    scene.click_middle();
    REQUIRE(scene.bar.asked());
    scene.frame();
    CHECK(scene.bar.asked());

    scene.state.last_result = CommandResult{6, Command::Seek, CommandOutcome::Ok};
    scene.frame();
    CHECK_FALSE(scene.bar.asked());
}
