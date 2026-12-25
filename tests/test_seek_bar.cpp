// The position bar (src/client/views/seek_bar.cpp) on its own, in a headless
// Dear ImGui (see tests/test_now_playing_view.cpp). The daemon state is
// written by hand, so the tests decide which answers have come in.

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
// Halfway along the bar, and the point in the track that stands for.
constexpr ImVec2 kMiddle{kBarAt.x + kBarWidth * 0.5f, kBarAt.y + kBarHeight * 0.5f};
constexpr std::uint64_t kHalfway = kLength / 2;

// One window with one bar in it, a click on the bar at a time.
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

    // A click in the middle of the bar: down, up, which sends one seek to
    // halfway.
    void click_middle() {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(kMiddle.x, kMiddle.y);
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

    DaemonState state;
    std::uint64_t position = 0; // where the daemon says playback is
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

    // The daemon is still at the old place: the bar stays where it was put.
    scene.frame();
    CHECK(scene.bar.asked());

    // Its answer comes in, and then its position gets there.
    scene.state.last_result = CommandResult{1, Command::Seek, CommandOutcome::Ok};
    scene.frame();
    CHECK(scene.bar.asked()); // the answer alone isn't the position
    scene.position = kHalfway;
    scene.frame();
    CHECK_FALSE(scene.bar.asked());
}

TEST_CASE("a result from before a reconnect doesn't end a pending seek", "[seek_bar]") {
    Scene scene;
    // The old connection's last answer, then a new connection, which the
    // bar sees before the click.
    scene.state.last_result = CommandResult{5, Command::Pause, CommandOutcome::Ok};
    scene.state.connection_count = 2;
    scene.frame();
    // The daemon's position is already where the click will ask for, so
    // only the answer is missing.
    scene.position = kHalfway;
    scene.click_middle();
    REQUIRE(scene.bar.asked());
    scene.frame();
    CHECK(scene.bar.asked()); // the old answer (5) isn't the answer to this seek

    // An answer newer than that one is.
    scene.state.last_result = CommandResult{6, Command::Seek, CommandOutcome::Ok};
    scene.frame();
    CHECK_FALSE(scene.bar.asked());
}

TEST_CASE("space takes the bar, the arrows move it and space lets go", "[seek_bar]") {
    Scene scene;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    // Where the mouse is doesn't matter.
    io.AddMousePosEvent(kMiddle.x, kMiddle.y);
    scene.position = kLength / 4;
    scene.frame();
    scene.press(ImGuiKey_Tab);
    CHECK_FALSE(scene.bar.asked());
    scene.press(ImGuiKey_Space);
    scene.press(ImGuiKey_RightArrow);
    scene.press(ImGuiKey_RightArrow);
    const std::uint64_t right = scene.bar.shown(0);
    CHECK(right > kLength / 4);
    CHECK(right < kHalfway);
    scene.press(ImGuiKey_LeftArrow);
    CHECK(scene.bar.shown(0) < right);
    CHECK(scene.bar.shown(0) > kLength / 4);

    // Held, it doesn't let go for the daemon's position. Let go of, it does.
    scene.position = scene.bar.shown(0);
    scene.state.last_result = CommandResult{1, Command::Seek, CommandOutcome::Ok};
    scene.frame();
    CHECK(scene.bar.asked());
    scene.press(ImGuiKey_Space);
    scene.frame();
    CHECK_FALSE(scene.bar.asked());
}

TEST_CASE("a new song or escape drops the held bar without a seek", "[seek_bar]") {
    Scene scene;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    scene.state.track_title = "First";
    scene.position = kLength / 4;
    scene.frame();
    scene.press(ImGuiKey_Tab);
    const auto before = scene.link->stop();

    SECTION("a new song") {
        scene.press(ImGuiKey_Space);
        scene.press(ImGuiKey_RightArrow);
        REQUIRE(scene.bar.asked());
        scene.state.track_title = "Second";
        scene.position = 0;
        scene.press(ImGuiKey_RightArrow); // still held, but not for this song
        CHECK_FALSE(scene.bar.asked());
        scene.press(ImGuiKey_Space);
        CHECK_FALSE(scene.bar.asked());
        CHECK(scene.link->stop() == before + 1);
    }
    SECTION("a new song while dragging") {
        io.AddMousePosEvent(kMiddle.x, kMiddle.y);
        scene.frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        scene.frame();
        REQUIRE(scene.bar.asked());
        scene.state.track_catalog_id = 7;
        scene.frame();
        CHECK_FALSE(scene.bar.asked());
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        scene.frame();
        CHECK(scene.link->stop() == before + 1);
    }
    SECTION("escape") {
        scene.press(ImGuiKey_Space);
        scene.press(ImGuiKey_RightArrow);
        REQUIRE(scene.bar.asked());
        scene.press(ImGuiKey_Escape);
        CHECK_FALSE(scene.bar.asked());
        CHECK(scene.link->stop() == before + 1);
    }
    // The next one works as ever.
    scene.click_middle();
    CHECK(scene.bar.shown(0) == kHalfway);
}
