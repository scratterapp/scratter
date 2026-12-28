#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/seek_bar.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h> // the tooltip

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

    void press(ImGuiKey key) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(key, true);
        frame();
        io.AddKeyEvent(key, false);
        frame();
    }

    // Whether a tooltip as wide as `text` is up.
    [[nodiscard]] static bool tip_fits(const char* text) {
        const ImGuiWindow* tip = ImGui::FindWindowByName("##Tooltip_00");
        return tip != nullptr && tip->Active && tip->ContentSize.x == ImGui::CalcTextSize(text).x;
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

TEST_CASE("the time under the mouse is in a tooltip (#745)", "[seek_bar]") {
    Scene scene;
    ImGuiIO& io = ImGui::GetIO();
    scene.frame();
    CHECK_FALSE(Scene::tip_fits("1:40"));
    io.AddMousePosEvent(kMiddle.x, kMiddle.y);
    for (int i = 0; i < 3; ++i) {
        scene.frame();
    }
    CHECK(Scene::tip_fits("1:40"));
    CHECK_FALSE(scene.bar.asked()); // looking moves nothing

    // Dragged past the end, it stays at the end.
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    scene.frame();
    io.AddMousePosEvent(kBarAt.x + kBarWidth + 30.0f, kMiddle.y + 60.0f);
    scene.frame();
    scene.frame();
    CHECK(Scene::tip_fits("3:20"));
    CHECK(scene.bar.shown(0) == kLength);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    scene.frame();
    scene.frame();
    const ImGuiWindow* tip = ImGui::FindWindowByName("##Tooltip_00");
    CHECK((tip == nullptr || !tip->Active));
}

TEST_CASE("a skip goes 10 seconds from the place shown, within the song (#747)", "[seek_bar]") {
    using am::client::kSkipMicros;
    Scene scene;
    scene.position = 60'000'000;
    scene.frame();
    scene.bar.skip(0, scene.position, kLength, *scene.link);
    CHECK_FALSE(scene.bar.asked());
    scene.bar.skip(1, scene.position, kLength, *scene.link);
    CHECK(scene.bar.shown(0) == 70'000'000);
    // From there, though the daemon isn't there yet.
    scene.bar.skip(1, scene.position, kLength, *scene.link);
    CHECK(scene.bar.shown(0) == 80'000'000);
    scene.bar.skip(-3, scene.position, kLength, *scene.link);
    CHECK(scene.bar.shown(0) == 50'000'000);
    scene.bar.skip(-9, scene.position, kLength, *scene.link);
    CHECK(scene.bar.shown(1) == 0);
    scene.bar.skip(99, scene.position, kLength, *scene.link);
    CHECK(scene.bar.shown(0) == kLength);

    SECTION("nothing is sent from the end it goes to") {
        const am::client::RequestId before = scene.link->stop();
        scene.bar.skip(1, scene.position, kLength, *scene.link);
        SeekBar at_start;
        at_start.skip(-1, 0, kLength, *scene.link);
        CHECK_FALSE(at_start.asked());
        CHECK(scene.link->stop() == before + 1);
    }

    SECTION("not without a song") {
        SeekBar other;
        other.skip(1, 0, 0, *scene.link);
        CHECK_FALSE(other.asked());
    }
    SECTION("not while the bar is held") {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(kMiddle.x, kMiddle.y);
        scene.frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        scene.frame();
        REQUIRE(scene.bar.held());
        scene.bar.skip(1, scene.position, kLength, *scene.link);
        CHECK(scene.bar.shown(0) == kHalfway);
    }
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
