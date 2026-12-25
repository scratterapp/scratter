// The now-playing view (src/client/views/now_playing.cpp) drawn without a
// window, the way tests/test_library_view.cpp draws the library: Dear ImGui
// runs headless with its built-in font, the mouse is moved and clicked by
// hand, and nothing is rendered. The link points at a daemon that isn't
// there, so every command comes back NotConnected, which is enough to see
// which commands the clicks asked for.
//
// Mostly about the Apple ID chip (#127) and the question it asks before
// signing out (#261), and the Previous and Next buttons (#290).

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/screen.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

using am::client::Command;
using am::client::CommandOutcome;
using am::client::CommandResult;
using am::client::RequestId;
using am::client::Screen;

namespace {

// An ImGui context for one test, at a window size of `size`, drawing nothing
// (the same as test_library_view.cpp's).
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

[[nodiscard]] bool popup_open() {
    return ImGui::IsPopupOpen(
        "", am::client::flags(ImGuiPopupFlags_AnyPopupId, ImGuiPopupFlags_AnyPopupLevel));
}

// The view with a link to no daemon, a telemetry reader that never maps,
// and a daemon state as if an Apple ID is signed in and the tone plays.
struct Scene {
    explicit Scene(ImVec2 window) : size(window) {
        state.status = am::client::LinkStatus::Connected;
        state.has_playback = true;
        state.playback = am::common::PlaybackState::Playing;
        state.volume_percent = 40;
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

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        view.draw(fonts, state, telemetry, *link, keys, screen);
        keys = {}; // caught for one frame, as main_client.cpp does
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

    void press(ImGuiKey key) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(key, true);
        frame();
        io.AddKeyEvent(key, false);
        frame();
    }

    // The middle of the row of chips along the top: em * 1.2 down, as
    // now_playing.cpp puts them, plus half a chip.
    [[nodiscard]] float chip_row() {
        frame();
        return ImGui::GetFontSize() * 1.2f + ImGui::GetFrameHeight() * 0.5f;
    }

    // Clicks along the chips from the right, past the Library chip, until
    // something opens a popup: the Apple ID chip is the one left of
    // Library. Returns whether one opened.
    [[nodiscard]] bool click_apple_id_chip() {
        const float y = chip_row();
        for (int step = 0; static_cast<float>(step) < size.x * 0.6f - 2.0f; step += 4) {
            click({size.x - 2.0f - static_cast<float>(step), y});
            screen = Screen::NowPlaying; // the Library chip is on the way
            if (popup_open()) {
                return true;
            }
        }
        return false;
    }

    // click_apple_id_chip() as a check: false (and a failed check) when no
    // question opened, so the test case can return. These tests use CHECK,
    // not REQUIRE: without exceptions a failing REQUIRE aborts the whole
    // program, which a Debug build on Windows stops on with a dialog.
    [[nodiscard]] bool open_question() {
        const bool opened = click_apple_id_chip();
        CHECK(opened);
        return opened;
    }

    // Clicks along the chips from the right, like click_apple_id_chip(),
    // until the view asks for something after `before`, and returns that.
    [[nodiscard]] std::optional<CommandResult> click_until_asked(RequestId before) {
        const float y = chip_row();
        for (int step = 0; static_cast<float>(step) < size.x * 0.6f - 2.0f; step += 4) {
            click({size.x - 2.0f - static_cast<float>(step), y});
            screen = Screen::NowPlaying;
            // Any answer after the mark: on a slow run the next click can
            // land on the same chip before the first one's answer is in.
            for (int i = 0; i < 4; ++i) {
                if (const auto r = link->state().last_result; r && r->id > before) {
                    return r;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        return std::nullopt;
    }

    // Clicks across the middle of the window, where the question sits, row
    // by row, left to right or right to left, until the popup closes.
    // Cancel is the left of its two buttons and Sign out the right, so from
    // the left the first one hit is Cancel, and from the right Sign out.
    [[nodiscard]] bool click_in_question(bool from_left) {
        const ImVec2 middle{size.x * 0.5f, size.y * 0.5f};
        for (int dy = -80; dy < 80; dy += 6) {
            const float y = middle.y + static_cast<float>(dy);
            for (int step = 0; static_cast<float>(step) < size.x * 0.6f; step += 4) {
                const float dx = static_cast<float>(step);
                click(
                    {from_left ? middle.x - size.x * 0.3f + dx : middle.x + size.x * 0.3f - dx, y});
                if (!popup_open()) {
                    return true;
                }
            }
        }
        return false;
    }

    // Asks for something harmless and waits for its NotConnected answer, so
    // the ids of what the view asks for after it can be counted from it.
    [[nodiscard]] RequestId mark() const {
        const RequestId id = link->stop();
        CHECK(answer_to(id));
        return id;
    }

    // Waits for the answer with id `id`, trying `tries` times 5 ms apart.
    [[nodiscard]] std::optional<CommandResult> answer_to(RequestId id, int tries = 500) const {
        for (int i = 0; i < tries; ++i) {
            if (const auto r = link->state().last_result; r && r->id >= id) {
                return r->id == id ? r : std::nullopt;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return std::nullopt;
    }

    // The keyboard's way through the buttons: Tab then Space, `count` times.
    // Returns what each press asked the daemon for, in order. Disabled
    // buttons are skipped by Tab, so they never show up here.
    [[nodiscard]] std::vector<Command> tab_through(int count) {
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
        std::vector<Command> asked;
        RequestId seen = mark();
        for (int i = 0; i < count; ++i) {
            press(ImGuiKey_Tab);
            press(ImGuiKey_Space);
            screen = Screen::NowPlaying; // the Library chip is on the way
            // Up to half a second: the link answers at once with no daemon,
            // but a slow (sanitizer) run shouldn't lose an answer to the
            // next press's.
            for (int tries = 0; tries < 100; ++tries) {
                if (const auto r = link->state().last_result; r && r->id > seen) {
                    asked.push_back(r->command);
                    seen = r->id;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        return asked;
    }

    ImVec2 size;
    am::client::Fonts fonts; // all null: the built-in font at each size
    am::client::DaemonState state;
    am::client::TelemetryReader telemetry{"no_daemon_np"};
    std::unique_ptr<am::client::DaemonLink> link;
    am::client::NowPlayingView view{"test"};
    Screen screen = Screen::NowPlaying;
    am::client::PlayerKeys keys; // the player's keys for the next frame
};

} // namespace

TEST_CASE("the now-playing view draws every Apple ID state cleanly", "[now_playing][view]") {
    // From a small window, where the cover is left out, to a big one.
    for (const ImVec2 size : {ImVec2{960.0f, 600.0f}, ImVec2{640.0f, 400.0f},
                              ImVec2{320.0f, 240.0f}, ImVec2{1920.0f, 1080.0f}}) {
        const Headless imgui{size};
        Scene scene{size};
        using am::common::AuthState;
        for (const AuthState auth :
             {AuthState::Checking, AuthState::SignedOut, AuthState::SigningIn, AuthState::SignedIn,
              AuthState::Unavailable}) {
            scene.state.auth = auth;
            // The mouse over the top of the window, so the chips' tooltips
            // are drawn too.
            for (int x = 4; static_cast<float>(x) < size.x; x += 31) {
                ImGui::GetIO().AddMousePosEvent(static_cast<float>(x), 20.0f);
                scene.frame();
            }
        }
        scene.state.has_auth = false;
        scene.frame();
        CHECK(scene.screen == Screen::NowPlaying);
    }
}

// Previous and Next sit either side of play/pause (#290). Tab reaches the
// Library chip first (no Apple ID chip here), then the buttons in the order
// they're drawn.
TEST_CASE("the Previous and Next buttons ask the daemon to skip", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.state.has_auth = false;
    const std::vector<Command> asked = scene.tab_through(7);
    // No Stop button (#346): Play/Pause does what it was for.
    CHECK(asked == std::vector<Command>{Command::SetShuffle, Command::Previous, Command::Pause,
                                        Command::Next, Command::SetRepeatMode});
}

// The volume comes after Repeat for the keyboard too: Tab to it, space to
// take it, and the arrows turn it.
TEST_CASE("Tab reaches the volume after Repeat, and the arrows change it", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    Scene scene{size};
    scene.state.has_auth = false;
    const RequestId before = scene.mark();
    // The first press shows the keyboard's place; the next seven go past
    // Library, shuffle, Previous, play/pause, Next and Repeat to the volume.
    for (int i = 0; i < 8; ++i) {
        scene.press(ImGuiKey_Tab);
    }
    scene.press(ImGuiKey_Space);
    CHECK(scene.link->stop() == before + 1); // nothing asked yet
    scene.press(ImGuiKey_RightArrow);
    const auto answer = scene.answer_to(before + 2);
    CHECK(answer.has_value());
    if (answer) {
        CHECK(answer->command == Command::SetVolume);
    }
    CHECK(scene.screen == Screen::NowPlaying);
}

TEST_CASE("left and right ask for Previous and Next, one request a press", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    RequestId before = scene.mark();
    scene.keys.previous_presses = 1;
    scene.frame();
    auto answer = scene.answer_to(before + 1);
    CHECK(answer.has_value());
    if (answer) {
        CHECK(answer->command == Command::Previous);
    }

    before = scene.mark();
    scene.keys.next_presses = 1;
    scene.frame();
    answer = scene.answer_to(before + 1);
    CHECK(answer.has_value());
    if (answer) {
        CHECK(answer->command == Command::Next);
    }

    // Left twice before the next frame: two requests, so the daemon starts
    // the song over and then goes back one.
    before = scene.mark();
    scene.keys.previous_presses = 2;
    scene.frame();
    CHECK(scene.link->stop() == before + 3);
}

// Like play/pause: with nothing loaded there's nothing to skip from.
TEST_CASE("with nothing loaded Previous and Next are off", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.state.has_auth = false;
    scene.state.playback = am::common::PlaybackState::Stopped;
    scene.state.track_source = am::common::TrackSource::None;
    const RequestId before = scene.mark();
    scene.keys.previous_presses = 1;
    scene.keys.next_presses = 1;
    scene.frame();
    CHECK(scene.link->stop() == before + 1); // nothing asked since the mark

    // Tab passes over every button that's off. What's left that
    // asks for anything is shuffle and repeat, which never are off.
    const std::vector<Command> asked = scene.tab_through(12);
    CHECK_FALSE(asked.empty());
    for (const Command command : asked) {
        CHECK((command == Command::SetRepeatMode || command == Command::SetShuffle));
    }
}

TEST_CASE("the Sign in chip asks the daemon to sign in at once", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.state.auth = am::common::AuthState::SignedOut;
    const RequestId before = scene.mark();
    const auto asked = scene.click_until_asked(before);
    CHECK(asked.has_value());
    if (asked) {
        CHECK(asked->command == Command::SignIn);
    }
    CHECK_FALSE(popup_open()); // no question before signing in
}

TEST_CASE("the Keyring locked chip asks the daemon to check again at once", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.state.auth = am::common::AuthState::Unavailable;
    scene.state.auth_problem = am::common::AuthProblem::VaultRefused;
    const RequestId before = scene.mark();
    const auto asked = scene.click_until_asked(before);
    CHECK(asked.has_value());
    if (asked) {
        CHECK(asked->command == Command::CheckSignIn);
    }
    CHECK_FALSE(popup_open());
}

TEST_CASE("the Signed in chip asks before signing out, and sends nothing yet (#261)",
          "[now_playing][view]") {
    for (const ImVec2 size : {ImVec2{960.0f, 600.0f}, ImVec2{640.0f, 400.0f}}) {
        const Headless imgui{size};
        Scene scene{size};
        const RequestId before = scene.mark();
        CHECK(scene.click_apple_id_chip());
        for (int i = 0; i < 10; ++i) {
            scene.frame();
        }
        CHECK(popup_open());
        // Nothing asked since the mark: the next id is still the one after it.
        CHECK(scene.link->stop() == before + 1);
    }
}

TEST_CASE("Cancel closes the question and signs nothing out (#261)", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    const RequestId before = scene.mark();
    if (!scene.open_question()) {
        return;
    }
    CHECK(scene.click_in_question(true));
    scene.frame();
    CHECK_FALSE(popup_open());
    CHECK(scene.link->stop() == before + 1);
}

TEST_CASE("Escape closes the question and signs nothing out (#261)", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    const RequestId before = scene.mark();
    if (!scene.open_question()) {
        return;
    }
    scene.press(ImGuiKey_Escape);
    CHECK_FALSE(popup_open());
    CHECK(scene.link->stop() == before + 1);
    CHECK(scene.screen == Screen::NowPlaying); // the question took the Escape (#376)
}

TEST_CASE("Escape goes back to the library (#376)", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.frame();
    CHECK(scene.screen == Screen::NowPlaying);
    scene.press(ImGuiKey_Escape);
    CHECK(scene.screen == Screen::Library);
}

TEST_CASE("the full-screen button in the top corner goes back to the library (#376)",
          "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    const float y = scene.chip_row();
    // now_playing.cpp: a round button as tall as a frame, 1.5 em from the edge.
    const float radius = ImGui::GetFrameHeight() * 0.5f;
    scene.click({size.x - ImGui::GetFontSize() * 1.5f - radius, y});
    CHECK(scene.screen == Screen::Library);
}

TEST_CASE("Sign out in the question sends exactly one sign-out (#261)", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    const RequestId before = scene.mark();
    if (!scene.open_question()) {
        return;
    }
    CHECK(scene.click_in_question(false));
    for (int i = 0; i < 10; ++i) {
        scene.frame();
    }
    CHECK_FALSE(popup_open());
    const auto answer = scene.answer_to(before + 1);
    CHECK(answer.has_value());
    if (answer) {
        CHECK(answer->command == Command::SignOut);
    }
    // One request since the mark, no more.
    CHECK(scene.link->stop() == before + 2);
}

TEST_CASE("the question goes away unanswered if the Apple ID signs out meanwhile (#261)",
          "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    const RequestId before = scene.mark();
    if (!scene.open_question()) {
        return;
    }
    // Signed out some other way (amctl, say) while the question is up.
    scene.state.auth = am::common::AuthState::SignedOut;
    scene.frame();
    scene.frame();
    CHECK_FALSE(popup_open());
    CHECK(scene.link->stop() == before + 1);
}

TEST_CASE("the question goes away unanswered on a new connection (#261)", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    const RequestId before = scene.mark();
    if (!scene.open_question()) {
        return;
    }
    // The daemon went away and came back, still signed in: whoever clicked
    // has likely forgotten the question by then.
    ++scene.state.connection_count;
    scene.frame();
    scene.frame();
    CHECK_FALSE(popup_open());
    CHECK(scene.link->stop() == before + 1);
}

// Only the frame a new connection arrives on closes the question; after
// that it's asked and answered as usual.
TEST_CASE("Sign out in the question still works on a later connection (#261)",
          "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    ++scene.state.connection_count;
    const RequestId before = scene.mark();
    if (!scene.open_question()) {
        return;
    }
    CHECK(scene.click_in_question(false));
    const auto answer = scene.answer_to(before + 1);
    CHECK(answer.has_value());
    if (answer) {
        CHECK(answer->command == Command::SignOut);
    }
}

// Space and up/down: the player's while nothing is up, not while the question
// is, so space can't pause the song behind it and the arrows don't change the
// volume, and the player's again once it closes.
TEST_CASE("player keys go to the question while it's up", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.frame();
    CHECK(am::client::player_takes_keys());
    if (!scene.open_question()) {
        return;
    }
    CHECK_FALSE(am::client::player_takes_keys());
    scene.press(ImGuiKey_Escape);
    CHECK_FALSE(popup_open());
    CHECK(am::client::player_takes_keys());
}

namespace {

// Whether the last frame drew the question's shade: a see-through rectangle
// of the background's colour reaching the window's bottom right corner,
// at least half covering.
[[nodiscard]] bool shaded(ImVec2 size) {
    const ImDrawData* data = ImGui::GetDrawData();
    for (const ImDrawList* list : data->CmdLists) {
        for (const ImDrawVert& v : list->VtxBuffer) {
            const ImVec4 col = ImGui::ColorConvertU32ToFloat4(v.col);
            const bool background = std::abs(col.x - am::client::palette::kBackground.x) < 0.01f &&
                                    std::abs(col.y - am::client::palette::kBackground.y) < 0.01f &&
                                    std::abs(col.z - am::client::palette::kBackground.z) < 0.01f;
            if (v.pos.x == size.x && v.pos.y == size.y && background && col.w >= 0.5f &&
                col.w < 1.0f) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

// FramePacer draws two frames after a click, so the shade has to be all there
// on them: ImGui's own fades in over about ten.
TEST_CASE("the question shades the window fully from its first frames", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.frame();
    CHECK_FALSE(shaded(size));
    if (!scene.open_question()) {
        return;
    }
    scene.frame();
    CHECK(shaded(size));
    scene.press(ImGuiKey_Escape);
    scene.frame();
    CHECK_FALSE(shaded(size));
}

// Opened from the keyboard (Tab to the Signed in chip, then space), the
// keyboard starts on Cancel: Enter straight away answers it with nothing sent.
TEST_CASE("Enter in the question answers Cancel", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    Scene scene{size};
    bool opened = false;
    for (int i = 0; i < 40 && !opened; ++i) {
        scene.press(ImGuiKey_Tab);
        scene.press(ImGuiKey_Space);
        scene.screen = Screen::NowPlaying; // the Library chip is on the way
        opened = popup_open();
    }
    CHECK(opened);
    if (!opened) {
        return;
    }
    const RequestId before = scene.mark();
    scene.press(ImGuiKey_Enter);
    scene.frame();
    CHECK_FALSE(popup_open());
    CHECK(scene.link->stop() == before + 1);
}

// The stand-in covers have rounded corners, like the buttons and chips around
// them, and still fade from light on the left to dark on the right.
TEST_CASE("stand-in covers have rounded corners and a light-to-dark fade", "[now_playing][view]") {
    const Headless imgui{{400.0f, 400.0f}};
    ImGui::NewFrame();
    ImDrawList& draw = *ImGui::GetForegroundDrawList();
    const int first = draw.VtxBuffer.Size;
    const ImVec2 corner{100.0f, 100.0f};
    const float side = 200.0f;
    am::client::draw_cover(draw, corner, side, 0);

    const std::array corners{corner, ImVec2{corner.x + side, corner.y},
                             ImVec2{corner.x, corner.y + side},
                             ImVec2{corner.x + side, corner.y + side}};
    bool sharp = false;
    bool inside = true;
    float left_light = 0.0f;  // the lightest point along the left edge
    float right_light = 3.0f; // the darkest along the right
    for (int i = first; i < draw.VtxBuffer.Size; ++i) {
        const ImDrawVert& v = draw.VtxBuffer[i];
        for (const ImVec2 c : corners) {
            sharp = sharp || (std::abs(v.pos.x - c.x) < 1.0f && std::abs(v.pos.y - c.y) < 1.0f);
        }
        inside = inside && v.pos.x > corner.x - 1.0f && v.pos.x < corner.x + side + 1.0f &&
                 v.pos.y > corner.y - 1.0f && v.pos.y < corner.y + side + 1.0f;
        const ImVec4 col = ImGui::ColorConvertU32ToFloat4(v.col);
        if (col.w < 0.5f) {
            continue; // the anti-aliased fringe
        }
        const float light = col.x + col.y + col.z;
        if (v.pos.x < corner.x + side * 0.1f) {
            left_light = std::max(left_light, light);
        }
        if (v.pos.x > corner.x + side * 0.9f) {
            right_light = std::min(right_light, light);
        }
    }
    CHECK(draw.VtxBuffer.Size > first);
    CHECK_FALSE(sharp);
    CHECK(inside);
    CHECK(left_light > right_light + 0.5f);
    ImGui::EndFrame();
}

// The repeat button (#318) sits after Next, so with no Apple ID chip Tab
// reaches it on the sixth press after a first frame: Library, shuffle, Previous,
// Play, Next, then repeat. Space then clicks it, as many times as asked.
namespace {

using am::common::RepeatMode;

// Moves the keyboard focus along `tabs` Tab presses from the first frame, and
// returns whether it ended on the repeat button (six presses do; any other
// number is somewhere else).
[[nodiscard]] bool focus_repeat(Scene& scene, int tabs = 6) {
    scene.state.has_auth = false;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    scene.frame();
    for (int i = 0; i < tabs; ++i) {
        scene.press(ImGuiKey_Tab);
    }
    scene.screen = Screen::NowPlaying;
    ImGuiWindow* window = ImGui::FindWindowByName("now playing");
    return window != nullptr && ImGui::GetCurrentContext()->NavId == window->GetID("##repeat");
}

// What the link says it was last asked for, once `id` has been answered.
[[nodiscard]] std::optional<Command> command_of(const Scene& scene, RequestId id) {
    const auto r = scene.answer_to(id);
    return r ? std::optional{r->command} : std::nullopt;
}

} // namespace

namespace {

// Where everything the last frame drew is, vertex by vertex.
[[nodiscard]] std::vector<ImVec2> drawn_positions() {
    std::vector<ImVec2> positions;
    const ImDrawData& data = *ImGui::GetDrawData();
    for (const ImDrawList* list : data.CmdLists) {
        for (const ImDrawVert& v : list->VtxBuffer) {
            positions.push_back(v.pos);
        }
    }
    return positions;
}

} // namespace

TEST_CASE("the repeat button asks for the next mode, one request a click",
          "[now_playing][repeat]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    REQUIRE(focus_repeat(scene));
    CHECK(scene.view.repeat_shown() == RepeatMode::Off);
    const RequestId before = scene.mark();
    scene.press(ImGuiKey_Space);
    CHECK(command_of(scene, before + 1) == Command::SetRepeatMode);
    // The mode asked for shows at once, before the daemon says anything.
    CHECK(scene.view.repeat_shown() == RepeatMode::All);
    scene.press(ImGuiKey_Space);
    CHECK(scene.view.repeat_shown() == RepeatMode::One);
    scene.press(ImGuiKey_Space);
    CHECK(scene.view.repeat_shown() == RepeatMode::Off);
    // Three clicks, three requests, and nothing else.
    CHECK(command_of(scene, before + 3) == Command::SetRepeatMode);
    CHECK(scene.link->stop() == before + 4);
}

TEST_CASE("the repeat button shows the daemon's mode", "[now_playing][repeat]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.frame();
    CHECK(scene.view.repeat_shown() == RepeatMode::Off);
    scene.state.repeat_mode = RepeatMode::One;
    scene.frame();
    CHECK(scene.view.repeat_shown() == RepeatMode::One);
    scene.state.repeat_mode = RepeatMode::All;
    scene.frame();
    CHECK(scene.view.repeat_shown() == RepeatMode::All);
    // A click goes on from the daemon's mode: All, then One.
    REQUIRE(focus_repeat(scene));
    scene.press(ImGuiKey_Space);
    CHECK(scene.view.repeat_shown() == RepeatMode::One);
}

// The daemon acks a request before it sends the state, so the button holds
// the mode it asked for through the ack, and lets go once the state shows it.
TEST_CASE("the repeat button keeps the asked mode until the daemon answers",
          "[now_playing][repeat]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    REQUIRE(focus_repeat(scene));
    const RequestId asked = scene.mark() + 1;
    scene.press(ImGuiKey_Space);
    REQUIRE(scene.view.repeat_shown() == RepeatMode::All);

    // An answer to something older changes nothing.
    scene.state.last_result = {.id = asked - 1, .command = Command::Stop};
    scene.frame();
    CHECK(scene.view.repeat_shown() == RepeatMode::All);
    // The ack arrives before the state: still All, and not flicking back.
    scene.state.last_result = {.id = asked, .command = Command::SetRepeatMode};
    scene.frame();
    CHECK(scene.view.repeat_shown() == RepeatMode::All);
    // The state follows, and the daemon has the say from then on.
    scene.state.repeat_mode = RepeatMode::All;
    scene.frame();
    CHECK(scene.view.repeat_shown() == RepeatMode::All);
    scene.state.repeat_mode = RepeatMode::Off; // changed by amctl, say
    scene.frame();
    CHECK(scene.view.repeat_shown() == RepeatMode::Off);
}

// A daemon from before repeat answers NotSupported (and a refused request
// could be anything else): the button falls back to the daemon's mode.
TEST_CASE("the repeat button goes back to the daemon's mode when the request fails",
          "[now_playing][repeat]") {
    for (const CommandOutcome outcome :
         {CommandOutcome::NotSupported, CommandOutcome::Failed, CommandOutcome::BadRequest,
          CommandOutcome::NotConnected, CommandOutcome::TimedOut}) {
        const ImVec2 size{960.0f, 600.0f};
        const Headless imgui{size};
        Scene scene{size};
        scene.state.repeat_mode = RepeatMode::One;
        REQUIRE(focus_repeat(scene));
        const RequestId asked = scene.mark() + 1;
        scene.press(ImGuiKey_Space);
        CHECK(scene.view.repeat_shown() == RepeatMode::Off); // One, then round to Off
        scene.state.last_result = {
            .id = asked, .command = Command::SetRepeatMode, .outcome = outcome};
        scene.frame();
        CHECK(scene.view.repeat_shown() == RepeatMode::One);
    }
}

TEST_CASE("the shuffle button turns shuffle on, one request a click (#468)",
          "[now_playing][shuffle]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    REQUIRE_FALSE(focus_repeat(scene, 2)); // Library's chip, then shuffle
    CHECK_FALSE(scene.view.shuffle_shown());
    const RequestId before = scene.mark();
    scene.press(ImGuiKey_Space);
    CHECK(scene.view.shuffle_shown());
    CHECK(command_of(scene, before + 1) == Command::SetShuffle);
    CHECK(scene.view.take_shuffle_request() == std::optional{before + 1});
    CHECK_FALSE(scene.view.take_shuffle_request().has_value());
    scene.state.shuffle = true;
    scene.press(ImGuiKey_Space);
    CHECK_FALSE(scene.view.shuffle_shown());
    CHECK(command_of(scene, before + 2) == Command::SetShuffle);
}

TEST_CASE("a newer answer lets the repeat button go", "[now_playing][repeat]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    REQUIRE(focus_repeat(scene));
    const RequestId asked = scene.mark() + 1;
    scene.press(ImGuiKey_Space);
    REQUIRE(scene.view.repeat_shown() == RepeatMode::All);
    // The state event for it never came, but something later was answered.
    scene.state.last_result = {.id = asked + 1, .command = Command::Pause};
    scene.frame();
    CHECK(scene.view.repeat_shown() == RepeatMode::Off);
}

TEST_CASE("the mouse wheel doesn't scroll the now-playing view (#343)", "[now_playing][view]") {
    // Short enough that the view's content runs past the bottom, which is
    // what let the wheel scroll it: the widgets moved and what's drawn
    // straight onto the window (the volume bar, the dashed lines) didn't.
    // With the test's small font that takes a short window; am-ui's bigger
    // fonts overflow at everyday sizes.
    const ImVec2 size{640.0f, 200.0f};
    const Headless context{size};
    Scene scene{size};
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(size.x * 0.5f, size.y * 0.5f);
    scene.frame();
    scene.frame();
    const std::vector<ImVec2> before = drawn_positions();
    REQUIRE_FALSE(before.empty());

    for (int i = 0; i < 5; ++i) {
        io.AddMouseWheelEvent(0.0f, -3.0f);
        scene.frame();
    }
    scene.frame();
    const std::vector<ImVec2> after = drawn_positions();
    CHECK(after.size() == before.size()); // scrolled, some of it is clipped away
    bool moved = false;
    for (std::size_t i = 0; i < std::min(before.size(), after.size()); ++i) {
        moved = moved || before[i].x != after[i].x || before[i].y != after[i].y;
    }
    CHECK_FALSE(moved);
}

// The position bar (#39), now drawn by SeekBar, which the library's player
// bar shares (#345): a click on it, going down the middle of the window from
// under the cover, is the first thing that asks the daemon for anything, and
// it asks for one seek.
TEST_CASE("a click on the position bar sends one seek", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.state.has_auth = false;
    scene.state.track_duration_micros = 263'000'000;
    scene.state.position_micros = 83'000'000;
    scene.frame();
    const RequestId before = scene.mark();
    std::optional<CommandResult> asked;
    for (int step = 0; step * 3 < static_cast<int>(size.y * 0.7f) && !asked; ++step) {
        scene.click({size.x * 0.5f, (size.y * 0.3f) + static_cast<float>(step * 3)});
        for (int i = 0; i < 4 && !asked; ++i) {
            if (const auto r = scene.link->state().last_result; r && r->id > before) {
                asked = r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    REQUIRE(asked.has_value());
    CHECK(asked->id == before + 1);
    CHECK(asked->command == Command::Seek);
}

TEST_CASE("the position bar comes after Library for the keyboard", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    Scene scene{size};
    scene.state.has_auth = false;
    scene.state.track_duration_micros = 263'000'000;
    scene.state.position_micros = 83'000'000;
    const RequestId before = scene.mark();
    // The first press shows the keyboard's place.
    for (int i = 0; i < 3; ++i) {
        scene.press(ImGuiKey_Tab);
    }
    scene.press(ImGuiKey_Space);
    scene.press(ImGuiKey_RightArrow);
    CHECK(scene.link->stop() == before + 1); // nothing asked while it's held
    scene.press(ImGuiKey_Space);
    const auto answer = scene.answer_to(before + 2);
    REQUIRE(answer.has_value());
    CHECK(answer->command == Command::Seek);

    // Escape on a held bar only lets go of it. The next one leaves (#376).
    scene.press(ImGuiKey_Space);
    scene.press(ImGuiKey_RightArrow);
    scene.press(ImGuiKey_Escape);
    CHECK(scene.screen == Screen::NowPlaying);
    scene.press(ImGuiKey_Escape);
    CHECK(scene.screen == Screen::Library);
}

// The helper above has to tell the repeat button from the ones before it, or
// the tests that press Space on it could be pressing something else.
TEST_CASE("focus_repeat says when the focus is somewhere else", "[now_playing][repeat]") {
    const ImVec2 size{960.0f, 600.0f};
    for (const int tabs : {2, 5, 7}) {
        const Headless imgui{size};
        Scene scene{size};
        CHECK_FALSE(focus_repeat(scene, tabs));
    }
}

TEST_CASE("no button switches to a test source", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    // More than there are buttons, so it goes all the way round.
    const std::vector<Command> asked = scene.tab_through(20);
    CHECK_FALSE(asked.empty());
    for (const Command command : asked) {
        CHECK(command != Command::LoadTrack);
    }
}

TEST_CASE("the volume mutes and follows the wheel (#612)", "[now_playing][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.frame();
    RequestId before = scene.mark();
    scene.keys.mute = true;
    scene.frame();
    CHECK(scene.link->stop() == before + 2);
    CHECK(scene.link->mute_or_unmute(0) == 40);

    // Down over the view until the wheel changes something: only the volume
    // follows it.
    ImVec2 at{size.x * 0.5f, 0.0f};
    bool found = false;
    for (int y = 180; y < 600 && !found; y += 4) {
        at.y = static_cast<float>(y);
        ImGui::GetIO().AddMousePosEvent(at.x, at.y);
        scene.frame();
        before = scene.link->stop();
        ImGui::GetIO().AddMouseWheelEvent(0.0f, -1.0f);
        scene.frame();
        found = scene.link->stop() == before + 2;
    }
    REQUIRE(found);
    // An answer to something later: the view is back to the daemon's 40.
    scene.state.last_result = {.id = scene.link->stop(), .command = Command::Stop};
    scene.frame();
    // "VOL" is at the left end of the same row.
    at.y += 6.0f;
    bool muted = false;
    for (int x = 240; x < 480 && !muted; x += 6) {
        at.x = static_cast<float>(x);
        CHECK(scene.link->mute_or_unmute(99) == 0);
        scene.click(at);
        muted = scene.link->mute_or_unmute(0) != 99;
    }
    CHECK(muted);
}
