// The library view (src/client/views/library_view.cpp) drawn without a
// window: Dear ImGui runs headless with its built-in font, the mouse is
// moved and clicked by hand, and nothing is rendered. A layout mistake that
// trips one of ImGui's own checks (an unbalanced push and pop, say) aborts the
// test, and the clicks check the view moves where it should. The link points
// at a daemon that isn't there, so the player bar's commands go nowhere.
// Both the user library and the search pane talk to a local HTTP server
// (http_test_server.hpp).

#include "client/catalog_search.hpp"
#include "client/frame_pacer.hpp"
#include "client/item_player.hpp"
#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"
#include "client/views/drawing.hpp"
#include "client/views/equalizer_panel.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/now_playing_text.hpp"
#include "client/views/library_view.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/queue_view.hpp"
#include "client/views/search_view.hpp"
#include "net/music_api.hpp"

#include "catalog_samples.hpp"
#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <imgui.h>
#include <imgui_internal.h> // the open menus, to find a submenu

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

using am::client::LibraryView;
using am::client::QueueEdit;
using am::client::Screen;

namespace {

constexpr std::string_view kPlaylistsJson =
    R"({"data":[)"
    R"({"id":"p.1","type":"library-playlists","attributes":{"name":"Late Night Drive","description":{"standard":"Quiet synth tracks for empty highways."}}},)"
    R"({"id":"p.2","type":"library-playlists","attributes":{"name":"Focus, Mostly","curatorName":"Ada Brook","dateAdded":"2026-11-02T10:00:00Z"}},)"
    R"({"id":"p.empty","type":"library-playlists","attributes":{"name":""}})"
    R"(]})";

constexpr std::string_view kTracksP1Json =
    R"({"data":[)"
    R"({"id":"i.1","type":"library-songs","attributes":{"name":"Sodium Lights","artistName":"The Quiet Hours","albumName":"Overpass","durationInMillis":252000,"playParams":{"catalogId":"1001"}}},)"
    R"({"id":"i.2","type":"library-songs","attributes":{"name":"A Song With a Title Long Enough That No Column Could Ever Hold All of It, Not Even on a Wide Screen","contentRating":"explicit","artistName":"The Band With an Equally Unreasonable Name","albumName":"Live at Somewhere Far Away","durationInMillis":754000,"playParams":{"catalogId":"1002"}}})"
    R"(]})";

constexpr std::string_view kTracksP2Json =
    R"({"data":[)"
    R"({"id":"i.3","type":"library-songs","attributes":{"name":"Grid Paper","artistName":"Tessellate","albumName":"Graph","durationInMillis":340000,"playParams":{"catalogId":"2001"}}})"
    R"(]})";

// An ImGui context for one test, at a window size of `size`, drawing
// nothing. ImGui 1.92 makes font textures on demand; claiming the renderer
// handles that is enough, since nothing is ever rendered.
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

// What the view needs around it: a link to no daemon, a telemetry reader
// that never maps, a local HTTP server for the user library, and a daemon
// state as if signed in and playing the tone.
struct Scene {
    explicit Scene(am::client::SearchView* search = nullptr, bool seed_playlists = true)
        : library({.page_limit = 100, .max_pages = 50, .origin = server.url("")},
                  [](const std::stop_token&) {
                      return std::expected<am::client::LibraryTokens, std::string>{
                          am::client::LibraryTokens{.developer_token = "dev", .user_token = "usr"}};
                  },
                  {}),
          view{library, search} {
        REQUIRE(server.ok());
        if (seed_playlists) {
            server.answer(am::net::library_playlists_request("dev", "usr", 100, "").url,
                          am::test::Answer{.body = std::string{kPlaylistsJson}});
            server.answer(
                am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
                am::test::Answer{.body = std::string{kTracksP1Json}});
            server.answer(
                am::net::library_playlist_tracks_request("dev", "usr", "p.2", 100, "")->url,
                am::test::Answer{.body = std::string{kTracksP2Json}});
        }
        state.status = am::client::LinkStatus::Connected;
        state.has_playback = true;
        state.playback = am::common::PlaybackState::Playing;
        state.volume_percent = 40;
        state.has_track = true;
        state.track_source = am::common::TrackSource::Tone;
        state.track_title = "440 Hz test tone";
        state.track_duration_micros = 263'000'000;
        state.position_micros = 83'000'000;
        state.has_auth = true;
        state.auth = am::common::AuthState::SignedIn;
        am::client::DaemonLinkOptions options;
        options.name = "no_daemon_lv";
        auto started = am::client::DaemonLink::start(std::move(options), [] {});
        REQUIRE(started);
        link = std::move(*started);
    }

    void frame(float seconds = 1.0f / 60.0f) {
        ImGui::GetIO().DeltaTime = seconds;
        view.play_when_ready(state, *link); // the window's loop does, before it draws
        ImGui::NewFrame();
        am::client::restart_tab_after_escape(); // and this
        view.draw(fonts, state, telemetry, *link, keys, screen);
        keys = {}; // caught for one frame, as main_client.cpp does
        ImGui::Render();
    }

    // A frame of Now playing: this view only follows.
    void follow_only() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        view.follow(state);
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
        frame(); // where the focus lands shows a frame later
    }

    void right_click(ImVec2 at) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at.x, at.y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        frame();
        frame(); // a new popup is only measured in its first frame
    }

    // Right-clicks down the column at `x` until a song's menu opens, and says
    // where its one item, Add to queue, is. Nothing when no menu opened.
    std::optional<ImVec2> open_song_menu(float x, int from_y, int to_y) {
        for (int row = from_y; row < to_y; row += 8) {
            const auto y = static_cast<float>(row);
            right_click({x, y});
            if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
                const float em = ImGui::GetFontSize();
                return ImVec2{x + em * 1.5f, y + em * 1.2f};
            }
        }
        return std::nullopt;
    }

    // Opens a song's menu and picks Add to queue. False when no menu opened.
    bool add_to_queue(float x, int from_y, int to_y) {
        const auto item = open_song_menu(x, from_y, to_y);
        if (item) {
            click(*item);
        }
        return item.has_value();
    }

    // Opens the first song's menu and then Add to playlist, and says which
    // window the list is. Null when it didn't open.
    const ImGuiWindow* open_playlist_list(float x, int from_y, int to_y) {
        for (int row = from_y; row < to_y; row += 8) {
            const auto y = static_cast<float>(row);
            right_click({x, y});
            if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
                continue;
            }
            const float em = ImGui::GetFontSize();
            const std::size_t before = open_popups();
            for (int tenths = 16; tenths < 80 && open_popups() == before; tenths += 4) {
                const float down = static_cast<float>(tenths) * 0.1f;
                ImGui::GetIO().AddMousePosEvent(x + em * 1.5f, y + em * down);
                for (int i = 0; i < 30; ++i) {
                    frame(); // it opens after a short hover
                }
            }
            if (open_popups() == before) {
                return nullptr;
            }
            frame();
            return ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
        }
        return nullptr;
    }

    // Picks the first playlist in Add to playlist: the list's last row, with
    // one that can be edited. False when the list didn't open.
    bool add_to_playlist(float x, int from_y, int to_y) {
        const ImGuiWindow* list = open_playlist_list(x, from_y, to_y);
        if (list == nullptr) {
            return false;
        }
        const float em = ImGui::GetFontSize();
        click({list->Pos.x + em * 1.5f, list->Pos.y + list->Size.y - em * 1.2f});
        return true;
    }

    // Picks New playlist... at the top of Add to playlist. False when the list
    // didn't open.
    bool new_playlist(float x, int from_y, int to_y) {
        const ImGuiWindow* list = open_playlist_list(x, from_y, to_y);
        if (list == nullptr) {
            return false;
        }
        const float em = ImGui::GetFontSize();
        click({list->Pos.x + em * 1.5f, list->Pos.y + em * 1.2f});
        frame();
        frame(); // the dialog is measured, then its box takes the keyboard
        return true;
    }

    void type(const char* text) {
        ImGui::GetIO().AddInputCharactersUTF8(text);
        frame();
        frame();
    }

    // The New playlist dialog, or null when it isn't up.
    [[nodiscard]] static const ImGuiWindow* dialog() {
        const ImGuiContext& context = *ImGui::GetCurrentContext();
        if (context.OpenPopupStack.Size != 1) {
            return nullptr;
        }
        const ImGuiWindow* window = context.OpenPopupStack.back().Window;
        const bool modal =
            window != nullptr && (static_cast<unsigned>(window->Flags) &
                                  static_cast<unsigned>(ImGuiWindowFlags_Modal)) != 0U;
        return modal ? window : nullptr;
    }
    [[nodiscard]] static std::size_t open_popups() {
        return static_cast<std::size_t>(ImGui::GetCurrentContext()->OpenPopupStack.Size);
    }

    void double_click(ImVec2 at) {
        click(at);
        click(at);
    }

    [[nodiscard]] std::optional<am::client::CommandResult>
    wait_for_command(am::client::Command cmd) const {
        for (int i = 0; i < 200; ++i) {
            if (const auto r = link->state().last_result; r && r->command == cmd) {
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return std::nullopt;
    }

    [[nodiscard]] bool wait_until_loaded() {
        frame();
        for (int i = 0; i < 500; ++i) {
            const auto lib = library.state();
            if (lib.status == am::client::LibraryStatus::Ready) {
                frame();
                if (lib.playlists && lib.playlists->playlists.empty()) {
                    return true;
                }
                const auto after = library.state();
                if (after.tracks_status == am::client::TracksStatus::Ready ||
                    after.tracks_status == am::client::TracksStatus::Failed) {
                    frame();
                    return true;
                }
            } else if (lib.status == am::client::LibraryStatus::Failed ||
                       lib.status == am::client::LibraryStatus::NoToken) {
                frame();
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    am::test::TestServer server;
    am::client::UserLibrary library;
    am::client::Fonts fonts; // all null: the built-in font at each size
    am::client::DaemonState state;
    am::client::PlayerKeys keys;
    am::client::TelemetryReader telemetry{"no_daemon_lv"};
    std::unique_ptr<am::client::DaemonLink> link;
    LibraryView view;
    Screen screen = Screen::Library;
};

// The search pane against a local server that knows one search.
struct SearchScene {
    SearchScene() {
        REQUIRE(server.ok());
        server.answer(am::net::catalog_search_request("token", "us", "hallway", 25, "").url,
                      am::test::Answer{.body = am::test::read_sample("search.json")});
    }

    // Opens Search from the side bar: the item under Now playing.
    void open_search() {
        REQUIRE(scene.wait_until_loaded());
        for (int y = 0; y < 300 && !scene.view.search_open(); y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
            scene.screen = Screen::Library;
        }
        REQUIRE(scene.view.search_open());
    }

    // Types `words` into the search box (which has the keyboard once
    // Search opens) and presses Enter.
    void type_and_enter(const char* words) {
        ImGuiIO& io = ImGui::GetIO();
        scene.frame(); // the box takes the keyboard
        scene.frame();
        CHECK(io.WantTextInput);
        io.AddInputCharactersUTF8(words);
        scene.frame();
        io.AddKeyEvent(ImGuiKey_Enter, true);
        scene.frame();
        io.AddKeyEvent(ImGuiKey_Enter, false);
        scene.frame();
    }

    [[nodiscard]] bool wait_until_done() {
        for (int i = 0; i < 500; ++i) {
            const auto status = search.state().status;
            if (status != am::client::SearchStatus::Idle &&
                status != am::client::SearchStatus::Searching) {
                scene.frame();
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    // Searches for "hallway" and clicks down the pane until a click lands on
    // its one song, which asks the daemon for it.
    void ask_for_the_song(ImVec2 size) {
        open_search();
        type_and_enter("hallway");
        REQUIRE(wait_until_done());
        for (int y = 100; static_cast<float>(y) < size.y - 80.0f && !search_view.asked_for();
             y += 8) {
            scene.click({size.x * 0.6f, static_cast<float>(y)});
        }
        REQUIRE(search_view.asked_for());
    }

    // The link's answer to the song asked for: NotConnected, since there's
    // no daemon.
    [[nodiscard]] std::optional<am::client::CommandResult> song_answer() const {
        for (int i = 0; i < 500; ++i) {
            const auto result = scene.link->state().last_result;
            if (result && result->command == am::client::Command::LoadTrack) {
                return result;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::nullopt;
    }

    am::test::TestServer server;
    am::client::CatalogSearch search{
        {.storefront = "us", .limit = 25, .origin = server.url(""), .now = {}},
        [](const std::stop_token&) { return std::expected<std::string, std::string>{"token"}; },
        {}};
    am::client::SearchView search_view{search};
    Scene scene{&search_view};
};

} // namespace

TEST_CASE("the library view draws loaded playlists at the usual and smallest sizes") {
    for (const ImVec2 size : {ImVec2{960.0f, 600.0f}, ImVec2{640.0f, 400.0f}}) {
        const Headless imgui{size};
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        // The mouse over every part of the window, so hovers and tooltips
        // are drawn too, on each playlist in turn (picked from the side bar).
        for (int y = 4; static_cast<float>(y) < size.y; y += 23) {
            for (int x = 4; static_cast<float>(x) < size.x; x += 61) {
                ImGui::GetIO().AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
                scene.frame();
            }
            scene.click({40.0f, static_cast<float>(y)});
        }
        CHECK(scene.screen != Screen::Library); // the player bar's title was clicked on the way
    }
}

TEST_CASE("an explicit song's title ends in a badge that stays in its column (#682)") {
    const Headless imgui{{640.0f, 400.0f}};
    ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();
    ImDrawList& draw = *ImGui::GetForegroundDrawList();
    const ImVec2 at{10.0f, 10.0f};
    constexpr float kWidth = 120.0f;
    constexpr std::string_view kTitle = "A Song With a Title Much Too Long for Its Column";
    // Draws the title, and says how many points that took.
    const auto points = [&](bool explicit_words) {
        const int before = draw.VtxBuffer.Size;
        CHECK(am::client::draw_title(draw, at, kTitle, kWidth, IM_COL32_WHITE, explicit_words));
        for (int i = before; i < draw.VtxBuffer.Size; ++i) {
            CHECK(draw.VtxBuffer[i].pos.x <= at.x + kWidth + 1.0f); // the soft edge
        }
        return draw.VtxBuffer.Size - before;
    };
    const int plain = points(false);
    CHECK(points(true) != plain);
    CHECK_FALSE(am::client::draw_title(draw, at, "Short", kWidth, IM_COL32_WHITE, true));
    ImGui::Render();
}

TEST_CASE("the window starts on the library (#376)") {
    CHECK(am::client::kStartScreen == Screen::Library);
}

TEST_CASE("the side bar opens each playlist and has no Now playing link (#376)") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    std::set<std::size_t> opened;
    for (int y = 0; y < 500; y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        opened.insert(scene.view.open_playlist());
    }
    CHECK(scene.screen == Screen::Library);
    CHECK(opened.size() == 3);
}

TEST_CASE("signed-out and auth states draw cleanly and clear loaded playlists") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    REQUIRE(scene.library.state().status == am::client::LibraryStatus::Ready);

    // Signing out clears the user's cached playlists and shows the Sign in chip.
    scene.state.auth = am::common::AuthState::SignedOut;
    scene.frame();
    CHECK(scene.library.state().status == am::client::LibraryStatus::Idle);
    // Click across the main pane to press "Sign in".
    bool asked_sign_in = false;
    for (int y = 100; y < 300 && !asked_sign_in; y += 12) {
        scene.click({290.0f, static_cast<float>(y)});
        for (int w = 0; w < 20; ++w) {
            if (const auto r = scene.link->state().last_result;
                r && r->command == am::client::Command::SignIn) {
                asked_sign_in = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    CHECK(asked_sign_in);

    scene.state.auth = am::common::AuthState::Checking;
    scene.frame();
    scene.state.auth = am::common::AuthState::SigningIn;
    scene.frame();
    scene.state.auth = am::common::AuthState::Unavailable;
    scene.state.auth_problem = am::common::AuthProblem::VaultRefused;
    scene.frame();
    scene.state.has_auth = false;
    scene.frame();
}

TEST_CASE("a sign-in the daemon's browser couldn't serve says so under the button (#308)") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.state.auth = am::common::AuthState::SignedOut;
    // The words a frame draws, which ImGui can log to the clipboard: here a
    // string of the test's, never the system's.
    static std::string drawn;
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        drawn = text;
    };
    const auto says_why = [&scene] {
        drawn.clear();
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::LogToClipboard();
        scene.view.draw(scene.fonts, scene.state, scene.telemetry, *scene.link, {}, scene.screen);
        ImGui::LogFinish();
        ImGui::Render();
        CHECK(drawn.find("Sign in with your Apple ID") != std::string::npos);
        return drawn.find("couldn't start the browser") != std::string::npos;
    };

    CHECK_FALSE(says_why());
    scene.state.last_result =
        am::client::CommandResult{.id = 1,
                                  .command = am::client::Command::SignIn,
                                  .outcome = am::client::CommandOutcome::Failed};
    CHECK(says_why());
    // A new daemon hasn't refused anything yet, until it does.
    ++scene.state.connection_count;
    CHECK_FALSE(says_why());
    scene.state.last_result->id = 2;
    CHECK(says_why());
    // Another command's failure isn't about signing in.
    scene.state.last_result->id = 3;
    scene.state.last_result->command = am::client::Command::Play;
    CHECK_FALSE(says_why());
}

TEST_CASE("empty library, error, and track-error states draw cleanly") {
    const Headless imgui{{960.0f, 600.0f}};

    SECTION("empty playlist list") {
        Scene scene{nullptr, false};
        scene.server.answer(am::net::library_playlists_request("dev", "usr", 100, "").url,
                            am::test::Answer{.body = R"({"data":[]})"});
        REQUIRE(scene.wait_until_loaded());
        CHECK(scene.library.state().status == am::client::LibraryStatus::Ready);
        scene.frame();
    }

    SECTION("playlists fetch fails") {
        Scene scene{nullptr, false};
        scene.server.answer(am::net::library_playlists_request("dev", "usr", 100, "").url,
                            am::test::Answer{.status = 500, .body = ""});
        REQUIRE(scene.wait_until_loaded());
        CHECK(scene.library.state().status == am::client::LibraryStatus::Failed);
        scene.frame();
    }

    SECTION("playlist tracks fetch fails") {
        Scene scene{nullptr, false};
        scene.server.answer(am::net::library_playlists_request("dev", "usr", 100, "").url,
                            am::test::Answer{.body = std::string{kPlaylistsJson}});
        scene.server.answer(
            am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
            am::test::Answer{.status = 500, .body = ""});
        REQUIRE(scene.wait_until_loaded());
        CHECK(scene.library.state().tracks_status == am::client::TracksStatus::Failed);
        scene.frame();
        // Clicking "Try again" retries the track fetch.
        scene.server.answer(
            am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
            am::test::Answer{.body = std::string{kTracksP1Json}});
        for (int y = 180;
             y < 420 && scene.library.state().tracks_status == am::client::TracksStatus::Failed;
             y += 8) {
            scene.click({270.0f, static_cast<float>(y)});
        }
        REQUIRE(scene.wait_until_loaded());
        CHECK(scene.library.state().tracks_status == am::client::TracksStatus::Ready);
    }

    SECTION("leaving Search works even when signed out or with no playlists") {
        SearchScene s;
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.frame();
        for (int y = 0; y < 220 && !s.scene.view.search_open(); y += 6) {
            s.scene.click({80.0f, static_cast<float>(y)});
            s.scene.screen = Screen::Library;
        }
        REQUIRE(s.scene.view.search_open());
        for (int y = 120; y < 340 && s.scene.view.search_open(); y += 6) {
            s.scene.click({80.0f, static_cast<float>(y)});
            s.scene.screen = Screen::Library;
        }
        CHECK_FALSE(s.scene.view.search_open());
    }

    SECTION("playlist refresh preserves the open playlist") {
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        for (int y = 0; y < 400 && scene.view.open_playlist() != 1; y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
            scene.screen = Screen::Library;
        }
        REQUIRE(scene.view.open_playlist() == 1);
        const int before = scene.server.requests();
        scene.library.refresh();
        scene.frame();
        REQUIRE(scene.wait_until_loaded());
        CHECK(scene.server.requests() > before);
        CHECK(scene.view.open_playlist() == 1);
    }
}

TEST_CASE("clicking a song doesn't leave the library") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    scene.click({600.0f, 300.0f});
    CHECK(scene.screen == Screen::Library);
}

TEST_CASE("the box above a playlist's songs finds the ones with those words (#623)",
          "[library][find]") {
    using Rows = std::vector<std::size_t>;
    const Headless imgui{{960.0f, 700.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    CHECK_FALSE(scene.view.found());
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    const auto ctrl_f = [&] {
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        scene.press(ImGuiKey_F);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        scene.frame();
    };
    const auto type = [&](const char* words) {
        io.AddInputCharactersUTF8(words);
        scene.frame();
        scene.frame();
    };

    ctrl_f();
    REQUIRE(io.WantTextInput);
    CHECK_FALSE(am::client::player_takes_keys());
    type("unreasonable live");
    REQUIRE(scene.view.found());
    CHECK(*scene.view.found() == Rows{1});

    SECTION("a found song plays the playlist from its own row") {
        for (int y = 180; y < 480 && !scene.view.asked_queue_request(); y += 16) {
            scene.double_click({500.0f, static_cast<float>(y)});
        }
        REQUIRE(scene.view.asked_queue_request());
        CHECK(scene.view.picked_song() == 1); // it's the only one shown, but not the first
    }

    SECTION("no match says so, and Escape empties the box") {
        type(" nowhere");
        REQUIRE(scene.view.found());
        CHECK(scene.view.found()->empty());
        scene.press(ImGuiKey_Escape);
        CHECK_FALSE(scene.view.found());
        scene.press(ImGuiKey_Escape);
        CHECK_FALSE(io.WantTextInput);
        CHECK(am::client::player_takes_keys());
    }

    SECTION("so does holding Escape") {
        io.AddKeyEvent(ImGuiKey_Escape, true);
        for (int i = 0; i < 40; ++i) {
            scene.frame();
        }
        io.AddKeyEvent(ImGuiKey_Escape, false);
        scene.frame();
        CHECK_FALSE(scene.view.found());
        CHECK(am::client::player_takes_keys());
    }

    SECTION("Enter leaves the words, and gives the player its keys back") {
        scene.press(ImGuiKey_Enter);
        CHECK(scene.view.found());
        CHECK(am::client::player_takes_keys());
    }

    SECTION("another playlist starts with an empty box") {
        for (int y = 0; y < 400 && scene.view.open_playlist() != 1; y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
        }
        REQUIRE(scene.view.open_playlist() == 1);
        REQUIRE(scene.wait_until_loaded());
        CHECK_FALSE(scene.view.found());
    }

    SECTION("signing out empties it too") {
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        scene.state.auth = am::common::AuthState::SignedIn;
        REQUIRE(scene.wait_until_loaded());
        CHECK_FALSE(scene.view.found());
    }

    SECTION("and still does when the library comes back before the next frame") {
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        scene.state.auth = am::common::AuthState::SignedIn;
        scene.library.load();
        for (int i = 0; i < 500 && scene.library.state().status != am::client::LibraryStatus::Ready;
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        scene.library.open_playlist("p.1");
        for (int i = 0;
             i < 500 && scene.library.state().tracks_status != am::client::TracksStatus::Ready;
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(scene.library.state().tracks_status == am::client::TracksStatus::Ready);
        scene.frame();
        scene.frame();
        CHECK_FALSE(scene.view.found());
    }
}

TEST_CASE("the player bar's title goes back to now playing") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    // The bar's bottom-left corner, over the small cover and the title.
    scene.click({60.0f, 560.0f});
    CHECK(scene.screen == Screen::NowPlaying);
}

TEST_CASE("Search in the side bar opens the search pane, and a playlist closes it") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    s.open_search();
    s.scene.frame();
    CHECK(s.scene.view.search_open());
    for (int y = 0; y < 500 && s.scene.view.search_open(); y += 6) {
        s.scene.click({80.0f, static_cast<float>(y)});
        s.scene.screen = Screen::Library;
    }
    CHECK_FALSE(s.scene.view.search_open());
}

// Enter searches and the box stays the one typing (#364): more words go on the
// end, Ctrl+A then Backspace clears it, and Escape leaves it, which gives the
// player its keys back (player_takes_keys() is false while WantTextInput is).
TEST_CASE("the search box keeps the keyboard after Enter", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    s.open_search();
    s.type_and_enter("hall");
    ImGuiIO& io = ImGui::GetIO();
    auto frames = [&](int count) {
        for (int i = 0; i < count; ++i) {
            s.scene.frame();
        }
    };
    auto press = [&](ImGuiKey key) {
        io.AddKeyEvent(key, true);
        frames(2);
        io.AddKeyEvent(key, false);
        frames(2);
    };
    frames(2);
    CHECK(io.WantTextInput);

    io.AddInputCharactersUTF8("way");
    frames(2);
    press(ImGuiKey_Enter);
    CHECK(s.search.state().term == "hallway");

    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    frames(2);
    press(ImGuiKey_A);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    frames(2);
    press(ImGuiKey_Backspace);
    io.AddInputCharactersUTF8("x");
    frames(2);
    press(ImGuiKey_Enter);
    CHECK(s.search.state().term == "x");

    frames(2);
    CHECK(io.WantTextInput);
    press(ImGuiKey_Escape);
    CHECK_FALSE(io.WantTextInput);
}

TEST_CASE("Escape in the search box gives the player its keys back (#631)", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    SearchScene s;
    s.open_search();

    SECTION("with nothing typed") {
        s.scene.frame();
        s.scene.frame();
    }
    SECTION("with words in it") {
        s.scene.frame();
        s.scene.frame();
        s.scene.type("hall");
    }
    SECTION("after a search") { s.type_and_enter("hallway"); }
    s.scene.frame(); // Enter lets go of the box, which takes the keyboard back
    s.scene.frame();
    s.scene.frame();
    REQUIRE(io.WantTextInput);
    CHECK_FALSE(am::client::player_takes_keys());
    s.scene.press(ImGuiKey_Escape);
    CHECK_FALSE(io.WantTextInput);
    CHECK(am::client::player_takes_keys());
}

TEST_CASE("a search typed in the box shows its songs, and a click asks the daemon for one") {
    for (const ImVec2 size : {ImVec2{960.0f, 600.0f}, ImVec2{640.0f, 400.0f}}) {
        const Headless imgui{size};
        SearchScene s;
        s.open_search();
        s.type_and_enter("hallway");
        CHECK(s.search.state().term == "hallway");
        REQUIRE(s.wait_until_done());
        const am::client::SearchState found = s.search.state();
        REQUIRE(found.status == am::client::SearchStatus::Done);
        REQUIRE(found.page);
        REQUIRE(found.page->results.songs.size() == 1);

        // The mouse over the whole pane, for the hovers and tooltips, then
        // clicks down it until one lands on the song.
        for (int y = 4; static_cast<float>(y) < size.y; y += 17) {
            for (int x = 220; static_cast<float>(x) < size.x; x += 53) {
                ImGui::GetIO().AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
                s.scene.frame();
            }
        }
        for (int y = 100; static_cast<float>(y) < size.y - 80.0f && !s.search_view.asked_for();
             y += 8) {
            s.scene.click({size.x * 0.6f, static_cast<float>(y)});
        }
        REQUIRE(s.search_view.asked_for());
        CHECK(*s.search_view.asked_for() == found.page->results.songs[0].catalog_id);
        CHECK(s.scene.screen == Screen::Library);
        s.scene.frame(); // draws the daemon's answer line
    }
}

// Clicks down the pane at `x`, from under the search box, until `done`.
template <typename Done> static void click_down(SearchScene& s, float x, Done done) {
    for (int y = 130; y < 500 && !done(); y += 6) {
        s.scene.click({x, static_cast<float>(y)});
    }
}

TEST_CASE("an empty search box lists the recent searches", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    am::client::RecentSearches saved;
    saved.add("hallway");
    saved.add("daft punk");
    s.search_view.set_recent(saved);
    s.open_search();
    s.scene.frame();

    // The X at a row's end takes one out, without searching.
    click_down(s, 960.0f - 45.0f, [&] { return s.search_view.recent().terms().size() < 2; });
    REQUIRE(s.search_view.recent().terms().size() == 1);
    CHECK(s.search_view.recent().terms()[0] == "hallway");
    CHECK(s.search.state().term.empty());

    // A click on the words searches for them, and shows what it finds.
    click_down(s, 600.0f, [&] { return !s.search.state().term.empty(); });
    CHECK(s.search.state().term == "hallway");
    REQUIRE(s.wait_until_done());
    click_down(s, 600.0f, [&] { return s.search_view.asked_for().has_value(); });
    CHECK(s.search_view.asked_for());
    CHECK(s.search_view.recent().terms() == std::vector<std::string>{"hallway"});
}

TEST_CASE("Clear removes every recent search", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    am::client::RecentSearches saved;
    saved.add("one");
    saved.add("two");
    s.search_view.set_recent(saved);
    s.open_search();
    s.scene.frame();
    // Along each line from the top: Clear is beside the heading, above the rows.
    const auto cleared = [&] { return s.search_view.recent().terms().empty(); };
    for (int y = 100; y < 300 && !cleared(); y += 6) {
        for (int x = 230; x < 560 && !cleared(); x += 24) {
            s.scene.click({static_cast<float>(x), static_cast<float>(y)});
        }
    }
    CHECK(s.search.state().term.empty()); // no row was clicked on the way
    CHECK(s.search_view.recent().terms().empty());
}

TEST_CASE("only a search made with Enter is a recent one", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    s.open_search();
    s.scene.frame();
    s.scene.frame();
    ImGui::GetIO().AddInputCharactersUTF8("hall");
    s.scene.frame();
    s.scene.frame();
    CHECK(s.search_view.recent().terms().empty());
    s.type_and_enter("way");
    CHECK(s.search_view.recent().terms() == std::vector<std::string>{"hallway"});
}

TEST_CASE("double-clicking a recent search doesn't play what it finds", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    am::client::RecentSearches saved;
    for (const char* term : {"a", "b", "c", "d", "e", "f", "hallway"}) {
        saved.add(term);
    }
    s.search_view.set_recent(saved);
    s.open_search();
    s.search.search("hallway"); // so its results are there at once
    REQUIRE(s.wait_until_done());
    const auto clear_box = [&] {
        ImGuiIO& io = ImGui::GetIO();
        s.search_view.focus_box();
        s.scene.frame();
        s.scene.frame();
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_A, true);
        s.scene.frame();
        io.AddKeyEvent(ImGuiKey_A, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        io.AddKeyEvent(ImGuiKey_Backspace, true);
        s.scene.frame();
        io.AddKeyEvent(ImGuiKey_Backspace, false);
        s.scene.frame();
    };
    // Down the rows: some are where the song comes up.
    int searched = 0;
    for (int y = 170; y < 420; y += 12) {
        const std::uint64_t before = s.search.state().searches;
        s.scene.double_click({600.0f, static_cast<float>(y)});
        searched += s.search.state().searches != before ? 1 : 0;
        CHECK_FALSE(s.search_view.asked_for());
        s.scene.frame();
        clear_box();
    }
    CHECK(searched > 3);
}

TEST_CASE("before anything is typed, Search shows the charts and plays from them (#681)") {
    const Headless imgui{{960.0f, 900.0f}};
    SearchScene s;
    s.server.answer(am::net::catalog_charts_request("token", "us", 10, "").url,
                    am::test::Answer{.body = am::test::read_sample("charts.json")});
    s.open_search();
    for (int i = 0; i < 500 && !s.search.charts().page; ++i) {
        s.scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(s.search.charts().page);
    CHECK(s.search.state().searches == 0);
    for (int y = 100; y < 700 && !s.search_view.asked_for(); y += 8) {
        s.scene.click({600.0f, static_cast<float>(y)});
        s.scene.frame(1.0f); // the next click isn't a double-click
    }
    CHECK(s.search_view.asked_for() == 1440857786);

    // Typed over, they make way for what's found.
    s.search_view.focus_box();
    s.scene.frame();
    s.type_and_enter("hallway");
    REQUIRE(s.wait_until_done());
    CHECK(s.search.state().page->results.songs.size() == 1);
    CHECK(s.server.requests() == 2);
}

TEST_CASE("Search without charts says so") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s; // the server has none
    s.open_search();
    for (int i = 0; i < 500 && !s.search.charts().failed; ++i) {
        s.scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(s.search.charts().failed);
    s.scene.frame();
}

TEST_CASE("signing out clears the recent searches, and so does starting signed out") {
    am::test::TestServer server;
    am::client::CatalogSearch search{
        {.storefront = "us", .limit = 25, .origin = server.url(""), .now = {}},
        [](const std::stop_token&) { return std::expected<std::string, std::string>{"token"}; },
        {}};
    am::client::SearchView view{search};
    am::client::RecentSearches saved;
    saved.add("hallway");
    view.set_recent(saved);

    am::client::DaemonState state;
    const auto says = [&](am::common::AuthState auth) {
        state.has_auth = true;
        state.auth = auth;
        view.follow_sign_in(state);
    };
    view.follow_sign_in(state); // nothing heard yet
    says(am::common::AuthState::Checking);
    CHECK(view.recent() == saved);
    // Signed out while the window was closed.
    says(am::common::AuthState::SignedOut);
    CHECK(view.recent().terms().empty());
    view.set_recent(saved); // searched for while signed out
    says(am::common::AuthState::SigningIn);
    says(am::common::AuthState::SignedOut);
    says(am::common::AuthState::SigningIn);
    says(am::common::AuthState::SignedIn);
    says(am::common::AuthState::Unavailable);
    CHECK(view.recent() == saved);
    says(am::common::AuthState::SignedOut);
    CHECK(view.recent().terms().empty());

    // Searching on while signed out keeps them.
    view.set_recent(saved);
    says(am::common::AuthState::SignedOut);
    CHECK(view.recent() == saved);
}

TEST_CASE("the search pane words playback command answers cleanly") {
    using am::client::CommandOutcome;
    using am::client::song_answer_line;
    CHECK(song_answer_line(std::nullopt) == "Starting\xE2\x80\xA6");
    CHECK(song_answer_line(CommandOutcome::Ok).empty());
    CHECK(song_answer_line(CommandOutcome::NotSupported) ==
          "This build doesn't include Apple Music playback");
    CHECK(song_answer_line(CommandOutcome::Failed) == "Couldn't start playback");
    CHECK(song_answer_line(CommandOutcome::NotConnected) == "Not connected to the player");
    for (const CommandOutcome outcome :
         {CommandOutcome::NotSupported, CommandOutcome::Failed, CommandOutcome::BadRequest,
          CommandOutcome::NotConnected, CommandOutcome::ConnectionLost, CommandOutcome::TimedOut}) {
        const std::string_view text = song_answer_line(outcome);
        CHECK_FALSE(text.empty());
        CHECK(text.find("daemon") == std::string_view::npos);
    }
}

TEST_CASE("a song's answer line lets go when a newer command's answer overtakes it") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    using am::client::Command;
    using am::client::CommandOutcome;

    SECTION("the answer seen, then a newer one: the answer stays") {
        SearchScene s;
        s.ask_for_the_song(size);
        const std::optional<am::client::CommandResult> answer = s.song_answer();
        REQUIRE(answer);
        s.scene.state.last_result = answer;
        s.scene.frame();
        s.scene.state.last_result = am::client::CommandResult{
            .id = answer->id + 1, .command = Command::Toggle, .outcome = CommandOutcome::Ok};
        s.scene.frame();
        CHECK(s.search_view.asked_for());
    }

    SECTION("a newer answer before the song's was seen: no more waiting on it") {
        SearchScene s;
        s.ask_for_the_song(size);
        const std::optional<am::client::CommandResult> answer = s.song_answer();
        REQUIRE(answer);
        // The window missed the song's answer: another command (Space in the
        // player bar, say) finished before the next frame.
        s.scene.state.last_result = am::client::CommandResult{
            .id = answer->id + 1, .command = Command::Toggle, .outcome = CommandOutcome::Ok};
        s.scene.frame();
        CHECK_FALSE(s.search_view.asked_for());
    }

    SECTION("an older answer: still waiting on the song's") {
        SearchScene s;
        s.ask_for_the_song(size);
        const std::optional<am::client::CommandResult> answer = s.song_answer();
        REQUIRE(answer);
        s.scene.state.last_result = am::client::CommandResult{
            .id = answer->id - 1, .command = Command::Toggle, .outcome = CommandOutcome::Ok};
        s.scene.frame();
        CHECK(s.search_view.asked_for());
    }
}

TEST_CASE("the player bar draws cleanly when nothing is loaded (#181)", "[library][view]") {
    const Headless imgui({960.0f, 640.0f});
    Scene scene;
    scene.state.track_source = am::common::TrackSource::None;
    scene.state.playback = am::common::PlaybackState::Stopped;
    scene.state.track_title.clear();
    scene.state.track_duration_micros = 0;

    ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();
    scene.view.draw(scene.fonts, scene.state, scene.telemetry, *scene.link,
                    am::client::PlayerKeys{.toggle = true, .volume_steps = 0}, scene.screen);
    ImGui::Render();
    // Space must not have sent a Toggle command while nothing is loaded.
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK_FALSE(scene.link->state().last_result.has_value());
    CHECK(scene.screen == Screen::Library);
}

// Left and right work here too (#290): Previous and Next while something is
// loaded, nothing while nothing is.
TEST_CASE("left and right skip from the library view", "[library][view]") {
    const Headless imgui({960.0f, 640.0f});
    auto draw_with = [](Scene& scene, am::client::PlayerKeys keys) {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        scene.view.draw(scene.fonts, scene.state, scene.telemetry, *scene.link, keys, scene.screen);
        ImGui::Render();
    };
    // The newest answer once it's for `id` or later, waiting up to 2.5 s.
    auto answer_to = [](const Scene& scene, am::client::RequestId id) {
        for (int i = 0; i < 500; ++i) {
            if (const auto r = scene.link->state().last_result; r && r->id >= id) {
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return std::optional<am::client::CommandResult>{};
    };

    SECTION("S shuffles and R repeats (#748)") {
        Scene scene;
        const am::client::RequestId before = scene.link->stop();
        draw_with(scene, {.shuffle = true});
        CHECK(scene.view.shuffle_shown());
        auto answer = answer_to(scene, before + 1);
        REQUIRE(answer.has_value());
        CHECK(answer->command == am::client::Command::SetShuffle);
        draw_with(scene, {.repeat = true});
        answer = answer_to(scene, before + 2);
        REQUIRE(answer.has_value());
        CHECK(answer->command == am::client::Command::SetRepeatMode);
    }
    SECTION("the playlist that plays keeps its name when S shuffles it (#748)") {
        Scene scene;
        scene.state.has_queue = true;
        scene.state.queue_revision = 4;
        REQUIRE(scene.wait_until_loaded());
        for (int y = 180; y < 380 && !scene.view.asked_queue_request(); y += 16) {
            scene.double_click({500.0f, static_cast<float>(y)});
        }
        REQUIRE(scene.view.asked_queue_request());
        const auto answered = [&](am::client::RequestId id, am::client::Command command) {
            scene.state.last_result = am::client::CommandResult{
                .id = id, .command = command, .outcome = am::client::CommandOutcome::Ok};
            ++scene.state.queue_revision;
        };
        answered(*scene.view.asked_queue_request(), am::client::Command::ReplaceQueue);
        scene.frame();
        REQUIRE(scene.view.active_playlist_id() == "p.1");
        const am::client::RequestId before = scene.link->stop();
        scene.keys.shuffle = true;
        scene.frame();
        answered(before + 1, am::client::Command::SetShuffle);
        scene.state.shuffle = true;
        scene.frame();
        CHECK(scene.view.active_playlist_id() == "p.1");
    }
    SECTION("Q shows and hides the queue (#748)") {
        Scene scene;
        draw_with(scene, {.queue = true}); // no queue to show yet
        CHECK_FALSE(scene.view.queue_open());
        am::client::QueueView queue{&scene.library};
        scene.view.set_queue(&queue);
        draw_with(scene, {.queue = true});
        CHECK(scene.view.queue_open());
        draw_with(scene, {});
        CHECK(scene.view.queue_open());
        draw_with(scene, {.queue = true});
        CHECK_FALSE(scene.view.queue_open());
    }
    SECTION("with Shift, 10 seconds in the song (#747)") {
        Scene scene;
        const am::client::RequestId before = scene.link->stop();
        draw_with(scene, {.skips = 1});
        const auto answer = answer_to(scene, before + 1);
        REQUIRE(answer.has_value());
        CHECK(answer->command == am::client::Command::Seek);
        CHECK(scene.view.seek_bar().shown(0) == 93'000'000);
    }
    SECTION("the skip goes before Next in the same frame (#747)") {
        Scene scene;
        const am::client::RequestId before = scene.link->stop();
        draw_with(scene, {.next_presses = 1, .skips = 1});
        CHECK(scene.view.seek_bar().asked());
        const auto last = answer_to(scene, before + 2);
        REQUIRE(last.has_value());
        CHECK(last->id == before + 2);
        CHECK(last->command == am::client::Command::Next);
    }
    SECTION("something loaded") {
        Scene scene;
        const am::client::RequestId before = scene.link->stop();
        draw_with(scene, {.previous_presses = 1});
        auto answer = answer_to(scene, before + 1);
        CHECK(answer.has_value());
        if (answer) {
            CHECK(answer->id == before + 1);
            CHECK(answer->command == am::client::Command::Previous);
        }
        draw_with(scene, {.next_presses = 1});
        answer = answer_to(scene, before + 2);
        CHECK(answer.has_value());
        if (answer) {
            CHECK(answer->id == before + 2);
            CHECK(answer->command == am::client::Command::Next);
        }
    }
    SECTION("nothing loaded") {
        Scene scene;
        scene.state.track_source = am::common::TrackSource::None;
        const am::client::RequestId before = scene.link->stop();
        draw_with(scene, {.next_presses = 1, .previous_presses = 1});
        CHECK(scene.link->stop() == before + 1); // nothing asked in between
    }
}

TEST_CASE("a click on a head sorts the playlist's songs (#685)", "[library][sort]") {
    using am::client::SongColumn;
    using am::client::SongOrder;
    using Rows = std::vector<std::size_t>;
    const Headless imgui{{960.0f, 700.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    CHECK(scene.view.song_order() == SongOrder{});
    // Down the column at `x` until a head is found.
    const auto click_head = [&](float x) -> std::optional<float> {
        const SongOrder before = scene.view.song_order();
        for (int y = 180; y < 360; y += 4) {
            scene.click({x, static_cast<float>(y)});
            if (scene.view.song_order() != before) {
                return static_cast<float>(y);
            }
        }
        return std::nullopt;
    };
    const float time_x = 960.0f - ImGui::GetFontSize() * 2.5f;
    const auto y = click_head(time_x);
    REQUIRE(y);
    CHECK(scene.view.song_order() == SongOrder{.by = SongColumn::Time, .backwards = false});
    scene.click({time_x, *y});
    CHECK(scene.view.song_order() == SongOrder{.by = SongColumn::Time, .backwards = true});
    CHECK_FALSE(scene.view.found());
    CHECK_FALSE(scene.view.asked_queue_request());

    SECTION("the first row is then another song, and playing it starts there") {
        for (int row = static_cast<int>(*y) + 20; !scene.view.asked_queue_request() && row < 480;
             row += 8) {
            scene.double_click({500.0f, static_cast<float>(row)});
        }
        CHECK(scene.view.asked_queue_request());
        CHECK(scene.view.picked_song() == 1); // the longer one
    }

    SECTION("what's found keeps the order") {
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
        scene.press(ImGuiKey_F);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        scene.frame();
        scene.type("e");
        REQUIRE(scene.view.found());
        CHECK(*scene.view.found() == Rows{1, 0});
    }

    SECTION("another playlist has its own order") {
        for (int at = 0; at < 400 && scene.view.open_playlist() != 1; at += 6) {
            scene.click({80.0f, static_cast<float>(at)});
        }
        REQUIRE(scene.view.open_playlist() == 1);
        REQUIRE(scene.wait_until_loaded());
        CHECK(scene.view.song_order() == SongOrder{});
    }
}

TEST_CASE("Play and double-clicking a track queue through the daemon (#258)", "[library][view]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    const Headless imgui{{960.0f, 600.0f}};

    SECTION("Play chip sends ReplaceQueue") {
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        for (int y = 90; y < 220 && !scene.view.asked_queue_request(); y += 8) {
            for (int x = 350; x < 425 && !scene.view.asked_queue_request(); x += 12) {
                scene.click({static_cast<float>(x), static_cast<float>(y)});
            }
        }
        REQUIRE(scene.view.asked_queue_request());
        const auto answer = scene.wait_for_command(Command::ReplaceQueue);
        REQUIRE(answer);
        CHECK(answer->id == *scene.view.asked_queue_request());
        scene.state.last_result = answer;
        scene.frame();
    }

    SECTION("single-click selects a song, double-click queues and plays it") {
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        // Single-click over the song rows must not send ReplaceQueue.
        for (int y = 200; y < 340; y += 20) {
            scene.click({500.0f, static_cast<float>(y)});
        }
        CHECK_FALSE(scene.view.asked_queue_request());

        // Double-click lands on a song row and sends ReplaceQueue.
        for (int y = 180; y < 380 && !scene.view.asked_queue_request(); y += 16) {
            scene.double_click({500.0f, static_cast<float>(y)});
        }
        REQUIRE(scene.view.asked_queue_request());
        CHECK(scene.wait_for_command(Command::ReplaceQueue).has_value());
    }

    SECTION("Enter activates a focused song row once without repeating") {
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        // Click a song row to give it ImGui focus, then hold Enter.
        for (int y = 200; y < 340; y += 20) {
            scene.click({500.0f, static_cast<float>(y)});
            ImGuiIO& io = ImGui::GetIO();
            io.AddKeyEvent(ImGuiKey_Enter, true);
            scene.frame();
            if (scene.view.asked_queue_request()) {
                const auto first_req = scene.view.asked_queue_request();
                // Holding Enter across many frames must not fire repeat ReplaceQueue requests.
                for (int i = 0; i < 40; ++i) {
                    scene.frame();
                }
                CHECK(scene.view.asked_queue_request() == first_req);
                io.AddKeyEvent(ImGuiKey_Enter, false);
                scene.frame();
                break;
            }
            io.AddKeyEvent(ImGuiKey_Enter, false);
            scene.frame();
        }
        REQUIRE(scene.view.asked_queue_request().has_value());
        CHECK(scene.wait_for_command(Command::ReplaceQueue).has_value());
    }

    SECTION("unplayable playlists keep Play disabled and ignore double-click") {
        Scene scene{nullptr, false};
        scene.server.answer(am::net::library_playlists_request("dev", "usr", 100, "").url,
                            am::test::Answer{.body = std::string{kPlaylistsJson}});
        scene.server.answer(
            am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
            am::test::Answer{
                .body =
                    R"({"data":[{"id":"i.up","type":"library-songs","attributes":{"name":"Upload","artistName":"Me","albumName":"Local","durationInMillis":120000}}]})"});
        REQUIRE(scene.wait_until_loaded());
        for (int y = 90; y < 360; y += 16) {
            scene.double_click({430.0f, static_cast<float>(y)});
            scene.double_click({500.0f, static_cast<float>(y)});
        }
        CHECK_FALSE(scene.view.asked_queue_request());
    }

    SECTION("NotSupported shows error line, switching playlists or reconnecting clears feedback") {
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        for (int y = 90; y < 220 && !scene.view.asked_queue_request(); y += 8) {
            for (int x = 350; x < 425 && !scene.view.asked_queue_request(); x += 12) {
                scene.click({static_cast<float>(x), static_cast<float>(y)});
            }
        }
        REQUIRE(scene.view.asked_queue_request());
        const am::client::RequestId req_id = *scene.view.asked_queue_request();
        REQUIRE(scene.wait_for_command(Command::ReplaceQueue).has_value());

        scene.state.last_result =
            am::client::CommandResult{.id = req_id,
                                      .command = Command::ReplaceQueue,
                                      .outcome = CommandOutcome::NotSupported};
        scene.frame();
        CHECK(scene.view.asked_queue_request() == req_id);

        // Switching playlist clears the old playlist's queue feedback line.
        for (int y = 0; y < 400 && scene.view.open_playlist() != 1; y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
            scene.screen = Screen::Library;
        }
        REQUIRE(scene.view.open_playlist() == 1);
        CHECK_FALSE(scene.view.asked_queue_request().has_value());

        // Reconnecting to a new daemon clears stale feedback even on the same playlist.
        REQUIRE(scene.wait_until_loaded());
        for (int y = 90; y < 220 && !scene.view.asked_queue_request(); y += 8) {
            for (int x = 350; x < 425 && !scene.view.asked_queue_request(); x += 12) {
                scene.click({static_cast<float>(x), static_cast<float>(y)});
            }
        }
        REQUIRE(scene.view.asked_queue_request().has_value());
        ++scene.state.connection_count;
        scene.frame();
        CHECK_FALSE(scene.view.asked_queue_request().has_value());
    }

    SECTION("a newer command overtaking the queue answer clears the feedback line") {
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        for (int y = 90; y < 220 && !scene.view.asked_queue_request(); y += 8) {
            for (int x = 350; x < 425 && !scene.view.asked_queue_request(); x += 12) {
                scene.click({static_cast<float>(x), static_cast<float>(y)});
            }
        }
        REQUIRE(scene.view.asked_queue_request());
        scene.state.last_result =
            am::client::CommandResult{.id = *scene.view.asked_queue_request() + 1,
                                      .command = Command::Toggle,
                                      .outcome = CommandOutcome::Ok};
        scene.frame();
        CHECK_FALSE(scene.view.asked_queue_request().has_value());
    }

    SECTION("active playlist shows Playing to pause, Play to resume, and clears on queue change") {
        Scene scene;
        scene.state.has_queue = true;
        scene.state.queue_revision = 4;
        // Start from fresh-daemon empty state (TrackSource::None) to ensure
        // QueueChangedEvent latching doesn't race the asynchronous TrackChangedEvent.
        scene.state.track_source = am::common::TrackSource::None;
        scene.state.playback = am::common::PlaybackState::Stopped;
        REQUIRE(scene.wait_until_loaded());

        // Click Play on p.1.
        ImVec2 play_pos{};
        for (int y = 90; y < 260 && !scene.view.asked_queue_request(); y += 8) {
            for (int x = 350; x < 425 && !scene.view.asked_queue_request(); x += 12) {
                play_pos = {static_cast<float>(x), static_cast<float>(y)};
                scene.click(play_pos);
            }
        }
        REQUIRE(scene.view.asked_queue_request());
        // Not active yet until the daemon confirms ReplaceQueue.
        CHECK(scene.view.active_playlist_id().empty());
        const am::client::RequestId req_id = *scene.view.asked_queue_request();
        REQUIRE(scene.wait_for_command(Command::ReplaceQueue).has_value());

        // Daemon acknowledges ReplaceQueue and bumps queue_revision to 5 BEFORE
        // TrackChangedEvent(Catalog) arrives: active_playlist_id must latch and stay.
        scene.state.last_result = am::client::CommandResult{
            .id = req_id, .command = Command::ReplaceQueue, .outcome = CommandOutcome::Ok};
        scene.state.queue_revision = 5;
        scene.state.playback = am::common::PlaybackState::Playing;
        scene.frame();
        CHECK(scene.view.active_playlist_id() == "p.1");
        // The now-playing view says "Playing from" this name.
        CHECK(scene.view.active_playlist_name() == "Late Night Drive");

        // TrackChangedEvent arrives on a later frame.
        scene.state.track_source = am::common::TrackSource::Catalog;
        scene.frame();
        CHECK(scene.view.active_playlist_id() == "p.1");

        // Clicking the orange "Playing" chip pauses playback.
        scene.click(play_pos);
        CHECK(scene.wait_for_command(Command::Pause).has_value());

        // Clicking "Play" while paused on the same active playlist resumes it.
        scene.state.playback = am::common::PlaybackState::Paused;
        scene.frame();
        scene.click(play_pos);
        CHECK(scene.wait_for_command(Command::Play).has_value());

        // External queue replacement (Search / amctl) bumps queue_revision and clears active state.
        scene.state.queue_revision = 6;
        scene.frame();
        CHECK(scene.view.active_playlist_id().empty());
        CHECK(scene.view.active_playlist_name().empty());
    }

    SECTION("follow() keeps the active playlist current while the now-playing view is shown") {
        Scene scene;
        scene.state.has_queue = true;
        scene.state.queue_revision = 4;
        scene.state.track_source = am::common::TrackSource::None;
        scene.state.playback = am::common::PlaybackState::Stopped;
        REQUIRE(scene.wait_until_loaded());

        for (int y = 90; y < 260 && !scene.view.asked_queue_request(); y += 8) {
            for (int x = 350; x < 425 && !scene.view.asked_queue_request(); x += 12) {
                scene.click({static_cast<float>(x), static_cast<float>(y)});
            }
        }
        REQUIRE(scene.view.asked_queue_request());
        const am::client::RequestId req_id = *scene.view.asked_queue_request();

        // The window goes to the now-playing view before the daemon answers,
        // so the library isn't drawn: main_client.cpp calls follow() instead.
        scene.state.last_result = am::client::CommandResult{
            .id = req_id, .command = Command::ReplaceQueue, .outcome = CommandOutcome::Ok};
        scene.state.queue_revision = 5;
        scene.view.follow(scene.state);
        CHECK(scene.view.active_playlist_id() == "p.1");
        CHECK(scene.view.active_playlist_name() == "Late Night Drive");

        // Something else replaces the queue (amctl, say): no playlist plays
        // any more, so the now-playing view has none to name.
        scene.state.queue_revision = 6;
        scene.view.follow(scene.state);
        CHECK(scene.view.active_playlist_id().empty());
        CHECK(scene.view.active_playlist_name().empty());
    }

    SECTION("switching playlists before a failed ReplaceQueue does not leave it active") {
        Scene scene;
        scene.state.has_queue = true;
        scene.state.queue_revision = 10;
        REQUIRE(scene.wait_until_loaded());

        for (int y = 90; y < 260 && !scene.view.asked_queue_request(); y += 8) {
            for (int x = 350; x < 425 && !scene.view.asked_queue_request(); x += 12) {
                scene.click({static_cast<float>(x), static_cast<float>(y)});
            }
        }
        REQUIRE(scene.view.asked_queue_request());
        const am::client::RequestId req_id = *scene.view.asked_queue_request();

        // Switch to p.2 while ReplaceQueue for p.1 is still in flight (clears error banner).
        for (int y = 0; y < 400 && scene.view.open_playlist() != 1; y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
            scene.screen = Screen::Library;
        }
        REQUIRE(scene.view.open_playlist() == 1);
        CHECK_FALSE(scene.view.asked_queue_request().has_value());

        // p.1's ReplaceQueue fails: must never mark p.1 active.
        scene.state.last_result =
            am::client::CommandResult{.id = req_id,
                                      .command = Command::ReplaceQueue,
                                      .outcome = CommandOutcome::NotSupported};
        scene.frame();
        CHECK(scene.view.active_playlist_id().empty());

        // Even if a later unrelated queue change occurs, p.1 must not become active.
        scene.state.queue_revision = 11;
        scene.frame();
        CHECK(scene.view.active_playlist_id().empty());
    }
}

namespace {

// Somewhere over the chip `label` beside Play, or nothing when it isn't there.
std::optional<ImVec2> find_chip(Scene& scene, const char* label) {
    for (int y = 60; y < 320; y += 8) {
        for (int x = 240; x < 700; x += 12) {
            const ImVec2 at{static_cast<float>(x), static_cast<float>(y)};
            ImGui::GetIO().AddMousePosEvent(at.x, at.y);
            scene.frame();
            scene.frame();
            const ImGuiContext& g = *ImGui::GetCurrentContext();
            if (g.HoveredWindow != nullptr && g.HoveredIdPreviousFrame != 0 &&
                g.HoveredIdPreviousFrame == g.HoveredWindow->GetID(label)) {
                return at;
            }
        }
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("Shuffle on a playlist turns shuffle on and plays it (#751)", "[library][shuffle]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.state.has_queue = true;
    scene.state.queue_revision = 4;
    REQUIRE(scene.wait_until_loaded());
    const auto chip = find_chip(scene, "Shuffle");
    REQUIRE(chip);
    CHECK_FALSE(scene.view.shuffle_shown());

    // Shuffle first, then the songs, so the daemon shuffles those.
    am::client::RequestId before = scene.link->stop();
    scene.click(*chip);
    CHECK(scene.view.shuffle_shown());
    CHECK(scene.view.asked_queue_request() == before + 2);
    REQUIRE(scene.wait_for_command(Command::ReplaceQueue));
    scene.state.shuffle = true;
    scene.state.last_result = am::client::CommandResult{
        .id = before + 2, .command = Command::ReplaceQueue, .outcome = CommandOutcome::Ok};
    scene.state.queue_revision = 5;
    scene.state.playback = am::common::PlaybackState::Playing;
    scene.frame();
    CHECK(scene.view.active_playlist_id() == "p.1");

    // While it plays, Play pauses, but Shuffle starts it over with another song.
    // Shuffle is on by now, so only the songs are sent.
    const auto again = find_chip(scene, "Shuffle"); // "Playing" is wider than "Play"
    REQUIRE(again);
    before = scene.link->stop();
    scene.click(*again);
    CHECK(scene.view.shuffle_shown());
    CHECK(scene.view.asked_queue_request() == before + 1);
}

TEST_CASE("Shuffle names the playlist even when shuffle was already on (#751)",
          "[library][shuffle]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    using am::client::CommandResult;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.state.has_queue = true;
    scene.state.queue_revision = 4;
    REQUIRE(scene.wait_until_loaded());
    const auto chip = find_chip(scene, "Shuffle");
    REQUIRE(chip);
    const am::client::RequestId shuffle = scene.link->stop() + 1;
    scene.click(*chip);
    REQUIRE(scene.view.asked_queue_request() == shuffle + 1);
    const auto answer = [&](am::client::RequestId id, Command command) {
        scene.state.last_result =
            CommandResult{.id = id, .command = command, .outcome = CommandOutcome::Ok};
    };
    answer(shuffle, Command::SetShuffle);
    scene.frame();
    CHECK(scene.view.active_playlist_id().empty());

    SECTION("only the songs move the revision") {
        answer(shuffle + 1, Command::ReplaceQueue);
        scene.frame();
        CHECK(scene.view.active_playlist_id().empty());
        scene.state.queue_revision = 5;
        scene.frame();
        CHECK(scene.view.active_playlist_id() == "p.1");
        // The next command's answer: nothing more of ours comes, so a change is another's.
        answer(shuffle + 2, Command::SetVolume);
        scene.frame();
        CHECK(scene.view.active_playlist_id() == "p.1");
        scene.state.queue_revision = 6;
        scene.frame();
        CHECK(scene.view.active_playlist_id().empty());
    }
    SECTION("both move it, and the songs' comes a frame later") {
        scene.state.queue_revision = 5;
        answer(shuffle + 1, Command::ReplaceQueue);
        scene.frame();
        CHECK(scene.view.active_playlist_id() == "p.1");
        scene.state.queue_revision = 6;
        scene.frame();
        CHECK(scene.view.active_playlist_id() == "p.1");
        scene.state.queue_revision = 7;
        scene.frame();
        CHECK(scene.view.active_playlist_id().empty());
    }
}

TEST_CASE("Shuffle does nothing without a song to play (#751)", "[library][shuffle]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.server.answer(
        am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"i.1","type":"library-songs","attributes":{"name":"No id","durationInMillis":1000}}]})"});
    REQUIRE(scene.wait_until_loaded());
    const auto chip = find_chip(scene, "Shuffle");
    REQUIRE(chip);
    const am::client::RequestId before = scene.link->stop();
    scene.click(*chip);
    CHECK_FALSE(scene.view.asked_queue_request().has_value());
    CHECK_FALSE(scene.view.shuffle_shown());
    CHECK(scene.link->stop() == before + 1); // nothing was sent
}

TEST_CASE("Refresh goes under Shuffle in a narrow window with large text (#751)",
          "[library][shuffle]") {
    const Headless imgui{{640.0f, 600.0f}};
    ImGui::GetStyle().FontScaleDpi = am::client::text_factor(am::client::TextSize::Larger);
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const auto shuffle = find_chip(scene, "Shuffle");
    REQUIRE(shuffle);
    const auto refresh = find_chip(scene, "Refresh");
    REQUIRE(refresh);
    CHECK(refresh->y > shuffle->y + ImGui::GetFontSize());
}

// The player bar has the same repeat button as the now-playing view (#318),
// right of the middle: a click asks for the next mode and shows it at once.
TEST_CASE("the player bar's repeat button asks for the next mode", "[library][repeat]") {
    const ImVec2 size{960.0f, 640.0f};
    const Headless imgui{size};
    Scene scene;
    scene.frame();
    const float em = ImGui::GetFontSize();
    const float top = size.y - em * 0.5f - em * 4.6f;
    const ImVec2 repeat{size.x * 0.5f + em * 4.05f + em * 0.75f, top + em * 4.6f * 0.40f};
    CHECK(scene.view.repeat_shown() == am::common::RepeatMode::Off);
    const am::client::RequestId before = scene.link->stop();
    scene.click(repeat);
    CHECK(scene.view.repeat_shown() == am::common::RepeatMode::All);
    std::optional<am::client::CommandResult> answer;
    for (int i = 0; i < 500 && !answer; ++i) {
        if (const auto r = scene.link->state().last_result; r && r->id > before) {
            answer = r;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    REQUIRE(answer.has_value());
    CHECK(answer->id == before + 1);
    CHECK(answer->command == am::client::Command::SetRepeatMode);
    CHECK(scene.screen == Screen::Library);
}

// Shuffle (#468) is as far left of the middle as repeat is right of it.
TEST_CASE("the player bar's shuffle button turns shuffle on and off", "[library][shuffle]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    const ImVec2 size{960.0f, 640.0f};
    const Headless imgui{size};
    Scene scene;
    scene.frame();
    const float em = ImGui::GetFontSize();
    const float top = size.y - em * 0.5f - em * 4.6f;
    const ImVec2 shuffle{size.x * 0.5f - em * 4.05f - em * 0.75f, top + em * 4.6f * 0.40f};
    CHECK_FALSE(scene.view.shuffle_shown());
    const am::client::RequestId before = scene.link->stop();
    scene.click(shuffle);
    CHECK(scene.view.shuffle_shown());
    auto answer = scene.wait_for_command(Command::SetShuffle);
    REQUIRE(answer);
    CHECK(answer->id == before + 1);

    // On until the daemon says otherwise: it refused, so off again.
    answer->outcome = CommandOutcome::NotSupported;
    scene.state.last_result = answer;
    scene.frame();
    CHECK_FALSE(scene.view.shuffle_shown());

    // Turned on elsewhere (amctl), a click asks for off.
    scene.state.shuffle = true;
    scene.frame();
    CHECK(scene.view.shuffle_shown());
    scene.click(shuffle);
    CHECK_FALSE(scene.view.shuffle_shown());
    CHECK(scene.link->stop() == before + 3); // the click's request came before
    CHECK(scene.screen == Screen::Library);
}

namespace {

// Where the player bar puts things (library_view.cpp's kBarEms and kGapEms),
// in a `size` window, once a frame has set the font size.
struct PlayerBarLayout {
    explicit PlayerBarLayout(ImVec2 size) {
        const float em = ImGui::GetFontSize();
        const float top = size.y - em * 0.5f - em * 4.6f;
        const float center_x = size.x * 0.5f;
        buttons_y = top + em * 4.6f * 0.40f;
        const float skip_apart = em * 1.05f + em * 0.9f + em * 0.75f;
        previous = {center_x - skip_apart, buttons_y};
        next = {center_x + skip_apart, buttons_y};
        const float info_right = em * 1.2f + std::min(size.x * 0.28f, em * 16.0f);
        const float width =
            std::min({size.x * 0.32f, em * 22.0f, (center_x - info_right - em * 3.6f) * 2.0f});
        seek_left = center_x - width * 0.5f;
        seek_width = width;
        seek_y = top + em * 4.6f * 0.80f;
    }
    float buttons_y = 0.0f;
    ImVec2 previous;
    ImVec2 next;
    float seek_left = 0.0f;
    float seek_width = 0.0f;
    float seek_y = 0.0f;
};

// The newest answer once it's for `id` or later, waiting up to 2.5 s.
std::optional<am::client::CommandResult> answer_from(am::client::DaemonLink& link,
                                                     am::client::RequestId id) {
    for (int i = 0; i < 500; ++i) {
        if (const auto r = link.state().last_result; r && r->id >= id) {
            return r;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return std::nullopt;
}

// Where library_view.cpp puts the player bar's toggles in a window of `window`:
// at the right end, in the middle of the bar. The full-screen button is last,
// the mini player's left of it, then the queue button.
ImVec2 toggle_at(ImVec2 window, bool queue) {
    const float em = ImGui::GetFontSize();
    const float radius = em * 0.85f;
    float x = window.x - em * 1.5f - radius; // the full-screen button's middle
    if (queue) {
        x -= (em * 0.3f + radius * 2.0f) * 2.0f;
    }
    const float bar_top = window.y - em * 0.5f - em * 4.6f;
    return {x, bar_top + em * 4.6f * 0.5f};
}

// Makes the daemon play `count` catalog songs (the ids of p.1's two first) at
// `revision`, with item `current` playing; the state says the same.
void set_queue_state(am::client::DaemonState& state, std::size_t count, std::uint32_t current,
                     std::uint32_t revision) {
    auto list = std::make_shared<am::common::QueueList>();
    list->current_index = current;
    list->revision = revision;
    for (std::size_t i = 0; i < count; ++i) {
        list->items.push_back(am::common::QueueItem{
            .catalog_id = 1001 + i, .source = am::common::TrackSource::Catalog, .reserved = {}});
    }
    state.has_queue = true;
    state.queue_revision = revision;
    state.queue_list = list;
}

// Clicks down the middle of the queue panel (the right part of a 960 wide
// window), each click a few pixels below the last, and returns the rows that
// started a jump, in order and once each.
std::vector<std::size_t> click_down_the_queue(Scene& scene) {
    std::vector<std::size_t> jumped;
    for (int y = 30; y < 480; y += 4) {
        const auto before = scene.view.last_queue_edit();
        scene.click({820.0f, static_cast<float>(y)});
        const auto& after = scene.view.last_queue_edit();
        if (after && (!before || after->request != before->request)) {
            CHECK(after->edit.kind == QueueEdit::Kind::Play);
            if (jumped.empty() || jumped.back() != after->edit.index) {
                jumped.push_back(after->edit.index);
            }
        }
    }
    return jumped;
}

// Where row `index` of the queue panel is in a 960 wide window, for a queue that
// isn't scrolled.
ImVec2 queue_row_at(Scene& scene, std::size_t index) {
    scene.frame(); // the click that opened the panel only draws it now
    const ImGuiWindow* panel = nullptr;
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
        if (std::string_view{window->Name}.find("##queue_") != std::string_view::npos) {
            panel = window;
        }
    }
    REQUIRE(panel != nullptr);
    const float em = ImGui::GetFontSize();
    // The rows end an em above the end of what the panel holds.
    const float bottom = panel->DC.CursorMaxPos.y - em;
    const am::client::QueueHeadings headings = am::client::queue_headings(*scene.state.queue_list);
    const auto below = static_cast<float>(scene.state.queue_list->items.size() + headings.count() -
                                          headings.line_of(index));
    return {820.0f, bottom - (below - 0.5f) * std::round(em * 2.7f)};
}

// Drags row `index` of the queue by `rows` rows, calling `held` before letting go.
void drag_queue_row(Scene& scene, std::size_t index, float rows,
                    const std::function<void()>& held = {}) {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 from = queue_row_at(scene, index);
    const float row = std::round(ImGui::GetFontSize() * 2.7f);
    io.AddMousePosEvent(from.x, from.y);
    scene.frame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    scene.frame();
    // Past what counts as a drag, then to where it goes.
    io.AddMousePosEvent(from.x, from.y + row * 0.4f);
    scene.frame();
    io.AddMousePosEvent(from.x, from.y + row * rows);
    scene.frame();
    if (held) {
        held();
        scene.frame();
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    scene.frame();
}

// Opens the menu of row `index` of the queue and picks its item `item`.
void pick_queue_menu(Scene& scene, std::size_t index, int item, bool twice = false) {
    const ImVec2 at = queue_row_at(scene, index);
    scene.right_click(at);
    REQUIRE(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup));
    const ImGuiWindow* menu = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
    REQUIRE(menu != nullptr);
    const float em = ImGui::GetFontSize();
    const ImVec2 on_it{menu->Pos.x + em * 1.5f,
                       menu->Pos.y + em * (1.2f + 1.6f * static_cast<float>(item))};
    scene.click(on_it);
    if (twice) {
        scene.click(on_it);
    }
}

ImGuiWindow& queue_panel() {
    ImGuiWindow* panel = nullptr;
    for (ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
        if (std::string_view{window->Name}.find("##queue_") != std::string_view::npos) {
            panel = window;
        }
    }
    REQUIRE(panel != nullptr);
    return *panel;
}

QueueEdit last_edit(const Scene& scene) {
    REQUIRE(scene.view.last_queue_edit().has_value());
    return scene.view.last_queue_edit()->edit;
}

} // namespace

TEST_CASE("the player bar's Previous and Next buttons skip (#345)", "[library][view]") {
    const ImVec2 size{960.0f, 640.0f};
    const Headless imgui{size};

    SECTION("something loaded") {
        Scene scene;
        scene.frame();
        const PlayerBarLayout bar{size};
        const am::client::RequestId before = scene.link->stop();
        scene.click(bar.previous);
        auto answer = answer_from(*scene.link, before + 1);
        REQUIRE(answer.has_value());
        CHECK(answer->id == before + 1);
        CHECK(answer->command == am::client::Command::Previous);
        scene.click(bar.next);
        answer = answer_from(*scene.link, before + 2);
        REQUIRE(answer.has_value());
        CHECK(answer->id == before + 2);
        CHECK(answer->command == am::client::Command::Next);
        CHECK(scene.screen == Screen::Library);
    }
    SECTION("nothing loaded") {
        Scene scene;
        scene.state.track_source = am::common::TrackSource::None;
        scene.state.playback = am::common::PlaybackState::Stopped;
        scene.state.track_title.clear();
        scene.state.track_duration_micros = 0;
        scene.frame();
        const PlayerBarLayout bar{size};
        const am::client::RequestId before = scene.link->stop();
        scene.click(bar.previous);
        scene.click(bar.next);
        CHECK(scene.link->stop() == before + 1); // nothing asked in between
    }
}

TEST_CASE("dragging the player bar's position sends one seek (#345)", "[library][view]") {
    const ImVec2 size{960.0f, 640.0f};
    const Headless imgui{size};
    Scene scene; // 1:23 into a 4:23 track
    scene.frame();
    const PlayerBarLayout bar{size};
    REQUIRE(bar.seek_width > 0.0f);
    const am::client::RequestId before = scene.link->stop();

    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(bar.seek_left + bar.seek_width * 0.25f, bar.seek_y);
    scene.frame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    scene.frame();
    io.AddMousePosEvent(bar.seek_left + bar.seek_width * 0.5f, bar.seek_y);
    scene.frame();
    scene.frame();
    // Nothing is sent while the bar is held.
    CHECK(scene.link->stop() == before + 1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    scene.frame();

    const auto answer = answer_from(*scene.link, before + 2);
    REQUIRE(answer.has_value());
    CHECK(answer->id == before + 2);
    CHECK(answer->command == am::client::Command::Seek);
    CHECK(scene.screen == Screen::Library);
}

TEST_CASE("a click on the song's length shows the time left, and back (#721)", "[library][view]") {
    const ImVec2 size{960.0f, 640.0f};
    const Headless imgui{size};
    Scene scene; // 1:23 into a 4:23 track
    scene.frame();
    const PlayerBarLayout bar{size};
    const float em = ImGui::GetFontSize();
    const ImVec2 end{bar.seek_left + bar.seek_width + em * 1.2f, bar.seek_y};
    const am::client::RequestId before = scene.link->stop();
    CHECK_FALSE(scene.view.time_left());
    scene.click(end);
    CHECK(scene.view.time_left());
    // The volume beside it stays where it is as the seconds go by.
    const float gap = scene.view.volume_gap();
    scene.state.position_micros = 262'000'000;
    scene.frame();
    CHECK(scene.view.volume_gap() == gap);
    scene.click(end);
    CHECK_FALSE(scene.view.time_left());
    CHECK(scene.link->stop() == before + 1); // it asked the daemon for nothing
    CHECK(scene.screen == Screen::Library);
}

TEST_CASE("the time left of a long song keeps clear of the volume (#721)", "[library][view]") {
    for (const ImVec2 size : {ImVec2{640.0f, 400.0f}, ImVec2{960.0f, 640.0f}}) {
        CAPTURE(size.x);
        const Headless imgui{size};
        Scene scene;
        scene.state.track_duration_micros = 3'723'000'000; // 1:02:03
        scene.state.position_micros = 0;
        scene.view.set_time_left(true);
        scene.frame();
        const float em = ImGui::GetFontSize();
        const PlayerBarLayout bar{size};
        const float width = scene.view.volume_width();
        const float gap = scene.view.volume_gap();
        if (width > 0.0f) {
            const float repeat_right = bar.next.x + em * (0.75f + 0.6f + 1.5f);
            const float clock_right =
                bar.seek_left + bar.seek_width + em * 0.8f +
                ImGui::CalcTextSize("-8:88:88").x * am::client::kBodySize * 0.8f / em;
            CHECK(repeat_right + gap >= clock_right);
        }
        // An hour less, and the minutes: nothing moves.
        for (const std::uint64_t seconds : {123U, 3'000U, 3'722U}) {
            scene.state.position_micros = seconds * 1'000'000;
            scene.frame();
            CHECK(scene.view.volume_width() == width);
            CHECK(scene.view.volume_gap() == gap);
        }
    }
}

TEST_CASE("Space switches the player bar's time when it has the focus (#721)", "[library][view]") {
    const Headless imgui{{960.0f, 640.0f}};
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const auto on_clock = [] {
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        return g.NavWindow != nullptr && g.NavId == g.NavWindow->GetID("##end clock");
    };
    for (int i = 0; i < 60 && !on_clock(); ++i) {
        scene.press(ImGuiKey_Tab);
    }
    REQUIRE(on_clock());
    scene.press(ImGuiKey_Space);
    CHECK(scene.view.time_left());
    scene.press(ImGuiKey_Space);
    CHECK_FALSE(scene.view.time_left());
}

TEST_CASE("the full-screen button on the player bar shows the now-playing view (#376)",
          "[library][view]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    CHECK(scene.screen == Screen::Library);
    scene.click(toggle_at(size, false));
    CHECK(scene.screen == Screen::NowPlaying);
}

TEST_CASE("the queue button opens the queue as a panel on the right and closes it again (#376)",
          "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    SearchScene s;
    am::client::QueueView queue{&s.scene.library, &s.search};
    s.scene.view.set_queue(&queue);
    REQUIRE(s.scene.wait_until_loaded());
    set_queue_state(s.scene.state, 2, 1, 2);

    CHECK_FALSE(s.scene.view.queue_open());
    s.scene.frame();
    CHECK_FALSE(queue.current_row().has_value()); // not drawn while closed

    s.scene.click(toggle_at(size, true));
    REQUIRE(s.scene.view.queue_open());
    CHECK(s.scene.screen == Screen::Library);
    s.scene.frame();
    // The open playlist named the queue's songs, and the panel lit the one that plays.
    REQUIRE(queue.known().find(1001) != nullptr);
    CHECK(queue.known().find(1001)->title == "Sodium Lights");
    CHECK(queue.current_row() == std::optional<std::size_t>{1});

    // The playlist stays in the middle, and can still be switched.
    CHECK(s.scene.view.open_playlist() == 0);
    for (int y = 0; y < 400 && s.scene.view.open_playlist() != 1; y += 6) {
        s.scene.click({80.0f, static_cast<float>(y)});
    }
    CHECK(s.scene.view.open_playlist() == 1);
    CHECK(s.scene.view.queue_open());

    // Search takes the middle and the panel stays beside it.
    for (int y = 0; y < 300 && !s.scene.view.search_open(); y += 6) {
        s.scene.click({80.0f, static_cast<float>(y)});
    }
    CHECK(s.scene.view.search_open());
    CHECK(s.scene.view.queue_open());

    // The same button closes it.
    s.scene.click(toggle_at(size, true));
    CHECK_FALSE(s.scene.view.queue_open());
    CHECK(s.scene.view.search_open());
}

TEST_CASE("a remembered queue panel is open from the start, at the song that plays (#727)",
          "[library][view][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.view.set_queue_open(true);
    CHECK_FALSE(scene.view.queue_open()); // there's no queue to show
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    scene.view.set_queue_open(true);
    CHECK(scene.view.queue_open());
    set_queue_state(scene.state, 60, 40, 2);
    REQUIRE(scene.wait_until_loaded());
    scene.frame();
    CHECK(queue.current_row() == std::optional<std::size_t>{40});
    ImGuiWindow* rows = nullptr;
    for (ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
        if (std::string_view{window->Name}.find("##rows_") != std::string_view::npos) {
            rows = window;
        }
    }
    REQUIRE(rows != nullptr);
    const float at_current = rows->Scroll.y;
    CHECK(at_current > 0.0f);

    // Scrolled away, closed and opened again, it's back at that song.
    ImGui::SetScrollY(rows, 0.0f);
    scene.frame();
    scene.frame();
    REQUIRE(rows->Scroll.y == 0.0f);
    scene.view.set_queue_open(false);
    scene.frame();
    CHECK_FALSE(scene.view.queue_open());
    scene.view.set_queue_open(true);
    scene.frame();
    scene.frame();
    CHECK(rows->Scroll.y == at_current);
}

TEST_CASE("the queue panel and the player bar draw cleanly at the smallest size (#376)",
          "[library][view][queue]") {
    for (const ImVec2 size : {ImVec2{640.0f, 400.0f}, ImVec2{960.0f, 600.0f}}) {
        const Headless imgui{size};
        Scene scene;
        am::client::QueueView queue{&scene.library};
        scene.view.set_queue(&queue);
        REQUIRE(scene.wait_until_loaded());
        set_queue_state(scene.state, 40, 3, 2);
        scene.click(toggle_at(size, true));
        REQUIRE(scene.view.queue_open());
        for (int y = 4; static_cast<float>(y) < size.y; y += 23) {
            for (int x = 4; static_cast<float>(x) < size.x; x += 61) {
                ImGui::GetIO().AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
                scene.frame();
            }
        }
    }
}

TEST_CASE("clicking a queue row plays it, and leaves the queue as it is (#376, #466)",
          "[library][view][queue]") {
    using am::client::Command;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 3, 1, 2);
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());
    CHECK_FALSE(scene.view.last_queue_edit().has_value());

    // Rows 0 and 2 each jump; row 1 plays already, and nothing is sent for it.
    const std::vector<std::size_t> jumped = click_down_the_queue(scene);
    CHECK(jumped == std::vector<std::size_t>{0, 2});
    REQUIRE(scene.view.last_queue_edit().has_value());
    CHECK(scene.view.last_queue_edit()->edit.index == 2);
    CHECK(scene.view.last_queue_edit()->edit.revision == 2);
    const auto answer = scene.wait_for_command(Command::PlayFromQueue);
    REQUIRE(answer);
    CHECK(answer->id == scene.view.last_queue_edit()->request);
}

TEST_CASE("clicking the row that plays sends nothing (#376)", "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 1, 0, 2);
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());
    CHECK(click_down_the_queue(scene).empty());
    CHECK_FALSE(scene.view.last_queue_edit().has_value());
}

TEST_CASE("a queue row only jumps on the newest list, and the list after a jump is again one "
          "(#376)",
          "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 3, 0, 2);
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());

    // The daemon's queue has moved on (revision 3) but its list hasn't come
    // yet: the rows shown are not the ones the daemon has.
    scene.state.queue_revision = 3;
    CHECK(click_down_the_queue(scene).empty());

    // The new list arrives with row 2 playing, as after a jump to it: clicking
    // it sends nothing, and the ones above it do again.
    set_queue_state(scene.state, 3, 2, 3);
    scene.state.track_queue_index = 2;
    scene.state.track_queue_revision = 3;
    scene.frame();
    CHECK(queue.current_row() == std::optional<std::size_t>{2});
    CHECK(click_down_the_queue(scene) == std::vector<std::size_t>{0, 1});
}

TEST_CASE("a jump in the queue keeps naming the playlist it came from (#376)",
          "[library][view][queue]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    scene.state.has_queue = true;
    scene.state.queue_revision = 4;
    REQUIRE(scene.wait_until_loaded());

    // Play p.1, and the daemon takes the queue (revision 5).
    for (int y = 90; y < 260 && !scene.view.asked_queue_request(); y += 8) {
        for (int x = 350; x < 425 && !scene.view.asked_queue_request(); x += 12) {
            scene.click({static_cast<float>(x), static_cast<float>(y)});
        }
    }
    REQUIRE(scene.view.asked_queue_request());
    REQUIRE(scene.wait_for_command(Command::ReplaceQueue).has_value());
    scene.state.last_result = am::client::CommandResult{.id = *scene.view.asked_queue_request(),
                                                        .command = Command::ReplaceQueue,
                                                        .outcome = CommandOutcome::Ok};
    set_queue_state(scene.state, 2, 0, 5);
    scene.frame();
    REQUIRE(scene.view.active_playlist_id() == "p.1");

    // Jump to its second song: the queue is the same, so its revision stays.
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());
    CHECK(click_down_the_queue(scene) == std::vector<std::size_t>{1});
    REQUIRE(scene.view.last_queue_edit().has_value());
    scene.state.last_result = am::client::CommandResult{.id = scene.view.last_queue_edit()->request,
                                                        .command = Command::PlayFromQueue,
                                                        .outcome = CommandOutcome::Ok};
    set_queue_state(scene.state, 2, 1, 5);
    scene.frame();
    CHECK(scene.view.active_playlist_id() == "p.1");

    // Moving a song (revision 6) leaves it that playlist's too.
    drag_queue_row(scene, 1, -1.0f);
    REQUIRE(scene.view.last_queue_edit()->edit.kind == QueueEdit::Kind::Move);
    scene.state.last_result = am::client::CommandResult{.id = scene.view.last_queue_edit()->request,
                                                        .command = Command::MoveInQueue,
                                                        .outcome = CommandOutcome::Ok};
    set_queue_state(scene.state, 2, 0, 6);
    scene.frame();
    CHECK(scene.view.active_playlist_id() == "p.1");
    CHECK(scene.view.active_playlist_name() == "Late Night Drive");

    // And so does shuffling them (revision 7), from either view.
    scene.view.keep_active_playlist(100'000, scene.state);
    scene.state.last_result = am::client::CommandResult{
        .id = 100'000, .command = Command::SetShuffle, .outcome = CommandOutcome::Ok};
    set_queue_state(scene.state, 2, 0, 7);
    scene.frame();
    CHECK(scene.view.active_playlist_id() == "p.1");

    // Another window's change doesn't.
    set_queue_state(scene.state, 2, 0, 8);
    scene.frame();
    CHECK(scene.view.active_playlist_id().empty());
}

TEST_CASE("an album from Home or Search starts with any of its songs while shuffled (#468)",
          "[library][shuffle]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.server.answer("/v1/catalog/ca/playlists/pl.a/tracks?limit=100",
                        {.body = std::string{kTracksP1Json}});
    REQUIRE(scene.wait_until_loaded());
    std::mt19937_64 rng{1}; // NOLINT(bugprone-random-generator-seed) the same picks every run
    am::client::ItemPlayer player{scene.library};
    const auto play = [&](std::mt19937_64* shuffle) -> std::optional<std::size_t> {
        player.ask("/v1/catalog/ca/playlists/pl.a", "pl.a", "A mix");
        for (int i = 0; i < 500 && player.waiting(); ++i) {
            if (const auto ready = player.take(shuffle)) {
                CHECK(ready->queue.items.size() == 2);
                return ready->queue.start_index;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::nullopt;
    };
    CHECK(play(nullptr) == 0);
    std::set<std::optional<std::size_t>> started;
    for (int i = 0; i < 12; ++i) {
        started.insert(play(&rng));
    }
    CHECK(started == std::set<std::optional<std::size_t>>{0, 1});
}

TEST_CASE("a queue row dragged to another place moves there (#466)", "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 5, 0, 2);
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());

    SECTION("down") {
        drag_queue_row(scene, 1, 2.0f);
        const QueueEdit edit = last_edit(scene);
        CHECK(edit.kind == QueueEdit::Kind::Move);
        CHECK(edit.index == 1);
        CHECK(edit.to == 3);
        CHECK(edit.revision == 2);
        CHECK(scene.wait_for_command(am::client::Command::MoveInQueue));
    }
    SECTION("up, the one that plays too") {
        drag_queue_row(scene, 3, -2.0f);
        CHECK(last_edit(scene).index == 3);
        CHECK(last_edit(scene).to == 1);
        drag_queue_row(scene, 0, 1.0f);
        CHECK(last_edit(scene).index == 0);
        CHECK(last_edit(scene).to == 1);
    }
    SECTION("past either end") {
        drag_queue_row(scene, 1, -9.0f);
        CHECK(last_edit(scene).to == 0);
        drag_queue_row(scene, 1, 9.0f);
        CHECK(last_edit(scene).to == 4);
    }
    SECTION("back to where it was: nothing, and no click either") {
        drag_queue_row(scene, 2, 0.2f);
        CHECK_FALSE(scene.view.last_queue_edit().has_value());
    }
    SECTION("the queue changes meanwhile: nothing") {
        drag_queue_row(scene, 1, 2.0f, [&] { set_queue_state(scene.state, 5, 0, 3); });
        CHECK_FALSE(scene.view.last_queue_edit().has_value());
    }
    SECTION("the window loses the focus meanwhile: nothing") {
        // ImGui lets go of the button and forgets where the mouse was.
        drag_queue_row(scene, 2, 1.0f, [] { ImGui::GetIO().AddFocusEvent(false); });
        CHECK_FALSE(scene.view.last_queue_edit().has_value());
    }
    SECTION("a list behind the daemon's queue: nothing") {
        scene.state.queue_revision = 3;
        drag_queue_row(scene, 1, 2.0f);
        CHECK_FALSE(scene.view.last_queue_edit().has_value());
    }
}

TEST_CASE("a row dragged to the edge of a long queue scrolls it (#466)", "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 200, 0, 2);
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());
    // Held at the bottom for two seconds: far past the rows that were in view.
    drag_queue_row(scene, 1, 20.0f, [&] {
        for (int i = 0; i < 120; ++i) {
            scene.frame();
        }
        CHECK(queue.scrolling());
    });
    CHECK(last_edit(scene).index == 1);
    CHECK(last_edit(scene).to > 25);
    CHECK_FALSE(queue.scrolling());
}

TEST_CASE("the queue's list stays where the user put it (#466)", "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 200, 0, 2); // fetched when the first song played
    scene.state.has_track = true;
    scene.state.track_queue_index = 100;
    scene.state.track_queue_revision = 2;
    scene.click(toggle_at(size, true));
    scene.frame();
    scene.frame();
    REQUIRE(queue_panel().Scroll.y > 1000.0f); // at the song that plays
    ImGui::SetScrollY(&queue_panel(), 0.0f);
    scene.frame();
    scene.frame();
    REQUIRE(queue_panel().Scroll.y == 0.0f);

    SECTION("when a song before the one that plays is taken out") {
        auto list = std::make_shared<am::common::QueueList>(*scene.state.queue_list);
        list->items.erase(list->items.begin() + 3);
        list->current_index = 99;
        list->revision = 3;
        scene.state.queue_revision = 3; // the new list comes a moment later
        scene.frame();
        scene.frame();
        CHECK(queue.current_row() == 100);
        CHECK(queue_panel().Scroll.y == 0.0f);
        scene.state.queue_list = list;
        scene.frame();
        scene.frame();
        CHECK(queue.current_row() == 99);
        CHECK(queue_panel().Scroll.y == 0.0f);
    }
    SECTION("but follows the song that plays out of sight") {
        scene.state.track_queue_index = 101;
        scene.frame();
        scene.frame();
        CHECK(queue_panel().Scroll.y > 1000.0f);
    }
    SECTION("when the song ends while a row is dragged") {
        drag_queue_row(scene, 2, 2.0f, [&] {
            scene.state.track_queue_index = 101;
            scene.frame();
            scene.frame();
        });
        CHECK(queue.current_row() == 101);
        CHECK(last_edit(scene).index == 2);
        CHECK(last_edit(scene).to == 4);
    }
}

TEST_CASE("a press on a queue row is dropped when the queue changes under it (#466)",
          "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 5, 0, 2);
    scene.click(toggle_at(size, true));
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 at = queue_row_at(scene, 3);
    io.AddMousePosEvent(at.x, at.y);
    scene.frame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    scene.frame();
    set_queue_state(scene.state, 5, 0, 3);
    scene.frame();
    SECTION("let go") {}
    SECTION("dragged") {
        io.AddMousePosEvent(at.x, at.y - ImGui::GetFontSize() * 5.4f);
        scene.frame();
        scene.frame();
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    scene.frame();
    CHECK_FALSE(scene.view.last_queue_edit().has_value());
    // The next one counts again.
    scene.click(at);
    CHECK(last_edit(scene).kind == QueueEdit::Kind::Play);
}

TEST_CASE("a queue row's menu plays it next or removes it (#466)", "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 5, 2, 2);
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());

    SECTION("Play next") {
        pick_queue_menu(scene, 4, 0);
        CHECK(last_edit(scene).kind == QueueEdit::Kind::Move);
        CHECK(last_edit(scene).index == 4);
        CHECK(last_edit(scene).to == 3);
        // One from before the song that plays: that one moves up a place.
        pick_queue_menu(scene, 0, 0);
        CHECK(last_edit(scene).index == 0);
        CHECK(last_edit(scene).to == 2);
    }
    SECTION("Remove from queue") {
        pick_queue_menu(scene, 4, 1);
        CHECK(last_edit(scene).kind == QueueEdit::Kind::Remove);
        CHECK(last_edit(scene).index == 4);
        CHECK(last_edit(scene).revision == 2);
        CHECK(scene.wait_for_command(am::client::Command::RemoveFromQueue));
        // The song that plays and the one after it have only this.
        pick_queue_menu(scene, 2, 0);
        CHECK(last_edit(scene).kind == QueueEdit::Kind::Remove);
        CHECK(last_edit(scene).index == 2);
        pick_queue_menu(scene, 3, 0);
        CHECK(last_edit(scene).kind == QueueEdit::Kind::Remove);
        CHECK(last_edit(scene).index == 3);
    }
    SECTION("Copy link (#746)") {
        static std::string copied;
        copied.clear();
        ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
            copied = text;
        };
        pick_queue_menu(scene, 0, 2); // named by the open playlist
        CHECK(copied == "https://music.apple.com/song/1001");
        CHECK(scene.view.song_menu().note() ==
              "Copied the link to \xE2\x80\x9CSodium Lights\xE2\x80\x9D");
        pick_queue_menu(scene, 4, 2); // nobody has named this one
        CHECK(copied == "https://music.apple.com/song/1005");
        CHECK(scene.view.song_menu().note() == "Copied the link");
        CHECK_FALSE(scene.view.last_queue_edit()); // the queue stays as it was
        CHECK(Scene::open_popups() == 0);
    }
    SECTION("double-clicking an item does only that") {
        pick_queue_menu(scene, 3, 0, true);
        CHECK(last_edit(scene).kind == QueueEdit::Kind::Remove);
    }
    SECTION("the queue changes with it open: it closes") {
        scene.right_click(queue_row_at(scene, 4));
        REQUIRE(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup));
        set_queue_state(scene.state, 5, 2, 3);
        scene.frame();
        scene.frame();
        CHECK_FALSE(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup));
        CHECK_FALSE(scene.view.last_queue_edit().has_value());
    }
    SECTION("a change the daemon refuses is said") {
        pick_queue_menu(scene, 4, 1);
        scene.state.last_result =
            am::client::CommandResult{.id = scene.view.last_queue_edit()->request,
                                      .command = am::client::Command::RemoveFromQueue,
                                      .outcome = am::client::CommandOutcome::Failed};
        scene.frame();
        CHECK(scene.view.song_menu().note() ==
              "Couldn't remove it from the queue: the queue had just changed.");
    }
}

TEST_CASE("Play next on a playlist's song sends it and says so (#466)", "[library][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const auto item = scene.open_song_menu(500.0f, 200, 420);
    REQUIRE(item.has_value());
    const am::client::RequestId before = scene.link->stop();
    scene.click({item->x, item->y + ImGui::GetFontSize() * 1.6f});
    const auto answer = scene.wait_for_command(am::client::Command::PlayNext);
    REQUIRE(answer);
    CHECK(answer->id == before + 1);
    CHECK(scene.view.song_menu().last_sent() == std::vector<std::uint64_t>{1001});
    scene.state.last_result = am::client::CommandResult{.id = answer->id,
                                                        .command = am::client::Command::PlayNext,
                                                        .outcome = am::client::CommandOutcome::Ok};
    scene.frame();
    CHECK(scene.view.song_menu().note() == "\xE2\x80\x9CSodium Lights\xE2\x80\x9D plays next");
}

TEST_CASE("the player bar keeps its volume at the default and the smallest window (#388)",
          "[library][view][queue]") {
    // The window opens 1024 wide (main_client.cpp), and can shrink to 640.
    for (const ImVec2 size : {ImVec2{1024.0f, 600.0f}, ImVec2{640.0f, 400.0f}}) {
        const Headless imgui{size};
        ImGui::GetStyle().FontSizeBase = am::client::kBodySize;
        Scene scene;
        am::client::QueueView queue{&scene.library};
        scene.view.set_queue(&queue);
        REQUIRE(scene.wait_until_loaded());
        scene.frame();
        const float em = am::client::kBodySize;
        CHECK(scene.view.volume_width() >= em * 3.0f);
        // Wider windows get the full slider, narrow ones a shorter one.
        CHECK(scene.view.volume_width() <= em * 6.5f);
        // Its label starts right of the repeat button, not on top of it (#318).
        CHECK(scene.view.volume_gap() >= em * 0.5f);
        // A length with one more digit takes some of its room.
        scene.state.track_duration_micros = 754'000'000;
        scene.frame();
        CHECK(scene.view.volume_width() >= em * 3.0f);
    }
    const ImVec2 wide{1024.0f, 600.0f};
    const Headless imgui{wide};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    scene.frame();
    CHECK(scene.view.volume_width() == ImGui::GetFontSize() * 6.5f);
}

TEST_CASE("Settings in the side bar opens the themes, and a click picks one (#470)",
          "[library][settings]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    scene.view.set_settings(&settings);
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.settings_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.settings_open());

    // Every theme can be picked, and picking one stays in the settings.
    std::set<am::client::ThemeId> picked;
    for (int y = 60; static_cast<float>(y) < size.y - 80.0f; y += 12) {
        scene.click({size.x * 0.45f, static_cast<float>(y)});
        picked.insert(settings.theme());
    }
    CHECK(picked.size() == am::client::kThemes.size());
    CHECK(scene.view.settings_open());

    // A playlist closes them, the one that was open before too.
    for (int y = 0; y < 400 && scene.view.settings_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    CHECK_FALSE(scene.view.settings_open());
}

TEST_CASE("the equalizer's gains read as dB (#422)", "[library][settings][equalizer]") {
    using am::client::gain_text;
    CHECK(gain_text(0) == "0");
    CHECK(gain_text(35) == "+3.5");
    CHECK(gain_text(-120) == "-12");
    for (const auto& preset : am::client::kEqualizerPresets) {
        for (const std::int16_t gain : preset.gains) {
            CHECK(gain >= -am::common::kMaxEqualizerGain);
            CHECK(gain <= am::common::kMaxEqualizerGain);
        }
    }
}

TEST_CASE("the equalizer's switch, presets and sliders set it (#422)",
          "[library][settings][equalizer]") {
    using am::common::EqualizerBody;
    const ImVec2 size{700.0f, 500.0f};
    const Headless imgui{size};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    am::client::EqualizerPanel panel;
    ImGuiIO& io = ImGui::GetIO();
    const auto frame = [&] {
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0.0f, 0.0f});
        ImGui::SetNextWindowSize(size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::Begin("equalizer", nullptr, ImGuiWindowFlags_NoDecoration);
        ImGui::PopStyleVar();
        ImGui::SetCursorScreenPos({0.0f, 0.0f});
        panel.draw(scene.fonts, scene.state, *scene.link, 600.0f);
        ImGui::End();
        ImGui::Render();
    };
    const auto press = [&](ImVec2 at) {
        io.AddMousePosEvent(at.x, at.y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
    };
    const auto release = [&] {
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    };
    // Below the switch and the row of presets, a slider every 2.7 em, its
    // values on top: `down` goes from 0, its top, to 1.
    const float em = ImGui::GetFontSize();
    const ImGuiStyle& style = ImGui::GetStyle();
    const float gap = em * 0.2f + style.ItemSpacing.y;
    const float chip_row = ImGui::GetFrameHeight() + style.ItemSpacing.y;
    const float chips = 2.0f * chip_row + gap;
    const auto slider = [&](int band, float down) {
        const float top = chips + gap + am::client::kBodySize * 1.04f;
        return ImVec2{em * 2.7f * (static_cast<float>(band) + 0.5f), top + em * 8.0f * down};
    };
    scene.state.has_equalizer = true;
    frame();
    CHECK(panel.shown() == EqualizerBody{});

    // Off, the sliders do nothing.
    press(slider(3, 0.15f));
    release();
    CHECK(panel.shown() == EqualizerBody{});

    press({em, em * 0.6f});
    release();
    CHECK(panel.shown().on == 1);
    const auto asked = scene.wait_for_command(am::client::Command::SetEqualizer);
    REQUIRE(asked);

    // The daemon has it: from now on its state is what shows.
    scene.state.equalizer = panel.shown();
    scene.state.last_result = asked;
    frame();

    // Held near the top, a band goes up, and stays there though the daemon's
    // state is still the old one.
    press(slider(3, 0.15f));
    const std::int16_t raised = panel.shown().gains[3];
    CHECK(raised > 60);
    CHECK(raised % 5 == 0); // half a dB at a time
    CHECK(panel.shown().gains[2] == 0);
    io.AddMousePosEvent(slider(3, 0.85f).x, slider(3, 0.85f).y);
    frame();
    CHECK(panel.shown().gains[3] < -60);
    release();
    frame();
    CHECK(panel.shown().gains[3] < -60);

    // Another window's change arrives with a newer answer.
    scene.state.last_result = am::client::CommandResult{.id = asked->id + 100,
                                                        .command = am::client::Command::Play,
                                                        .outcome = am::client::CommandOutcome::Ok};
    scene.state.equalizer.gains.fill(20);
    frame();
    CHECK(panel.shown().gains[3] == 20);

    // With the keyboard, each press of Up on it is half a dB.
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    const auto key = [&](ImGuiKey which) {
        io.AddKeyEvent(which, true);
        frame();
        io.AddKeyEvent(which, false);
        frame();
    };
    key(ImGuiKey_RightArrow); // a key has to move the focus before Space takes the slider
    key(ImGuiKey_LeftArrow);
    key(ImGuiKey_Space);
    key(ImGuiKey_UpArrow);
    CHECK(panel.shown().gains[3] == 25);
    key(ImGuiKey_UpArrow);
    CHECK(panel.shown().gains[3] == 30);
    // Another client changes it while the slider is still taken: only its own
    // band is kept, so the next press doesn't send back the rest.
    scene.state.equalizer = panel.shown();
    frame();
    scene.state.equalizer.gains.fill(-60);
    frame();
    key(ImGuiKey_UpArrow);
    CHECK(panel.shown().gains[3] == 35);
    CHECK(panel.shown().gains[2] == -60);
    scene.state.equalizer = panel.shown();
    scene.state.equalizer.on = 0;
    frame();
    frame();
    CHECK(panel.shown().on == 0);
    scene.state.equalizer.on = 1;
    frame();
    key(ImGuiKey_Space);
    frame();

    // Every preset can be picked, and turns it on.
    scene.state.equalizer = {};
    frame();
    const float presets_y = chips - chip_row * 0.6f;
    std::set<std::size_t> picked;
    for (int step = 1; static_cast<float>(step) * em < 600.0f; ++step) {
        press({static_cast<float>(step) * em, presets_y});
        release();
        for (std::size_t i = 0; i < am::client::kEqualizerPresets.size(); ++i) {
            if (panel.shown().on == 1 &&
                panel.shown().gains == am::client::kEqualizerPresets[i].gains) {
                picked.insert(i);
            }
        }
    }
    CHECK(picked.size() == am::client::kEqualizerPresets.size());
}

TEST_CASE("Search and Settings take turns in the middle (#470)", "[library][settings]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    s.scene.view.set_settings(&settings);
    s.open_search();
    for (int y = 0; y < 300 && !s.scene.view.settings_open(); y += 6) {
        s.scene.click({80.0f, static_cast<float>(y)});
    }
    CHECK(s.scene.view.settings_open());
    CHECK_FALSE(s.scene.view.search_open());
}

TEST_CASE("the settings say why a sign-in or sign-out didn't work (#464)", "[library][settings]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    const Headless imgui{{960.0f, 900.0f}};
    Scene scene;
    scene.state.connection_count = 1;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    scene.view.set_settings(&settings);
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.settings_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.settings_open());
    static std::string drawn;
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        drawn = text;
    };
    const auto says = [&scene](std::string_view words) {
        drawn.clear();
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::LogToClipboard();
        scene.view.draw(scene.fonts, scene.state, scene.telemetry, *scene.link, {}, scene.screen);
        ImGui::LogFinish();
        ImGui::Render();
        CHECK(drawn.find("Settings") != std::string::npos);
        return drawn.find(words) != std::string::npos;
    };
    CHECK_FALSE(says("keyring"));

    SECTION("the keyring refuses the sign-out") {
        scene.state.auth_problem = am::common::AuthProblem::VaultRefused;
        CHECK(says("didn't let the daemon in"));
        scene.state.auth_problem = am::common::AuthProblem::None;
        CHECK_FALSE(says("didn't let the daemon in"));
    }
    SECTION("the daemon says no") {
        scene.state.last_result = am::client::CommandResult{
            .id = 7, .command = Command::SignOut, .outcome = CommandOutcome::Failed};
        CHECK(says("Couldn't sign out"));
        ++scene.state.connection_count; // another daemon didn't
        CHECK_FALSE(says("Couldn't sign out"));
        // Nothing about the rest: that has places of its own.
        scene.state.last_result->id = 8;
        scene.state.last_result->command = Command::Play;
        CHECK_FALSE(says("Couldn't"));
    }
}

TEST_CASE("the settings sign in, and ask before signing out (#464)", "[library][settings]") {
    using am::client::Command;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    scene.view.set_settings(&settings);
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.settings_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.settings_open());
    const auto popup_open = [] { return ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup); };
    // The chip, down the left of the pane under the themes.
    const float x = size.x * 0.24f + ImGui::GetFontSize() * 3.5f;

    SECTION("signed in: a click asks first, and Escape sends nothing") {
        for (int y = 200; y < 520 && !popup_open(); y += 6) {
            scene.click({x, static_cast<float>(y)});
        }
        REQUIRE(popup_open());
        const am::client::RequestId before = scene.link->stop();
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
        scene.frame();
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
        scene.frame();
        CHECK_FALSE(popup_open());
        CHECK(scene.view.settings_open());
        CHECK(scene.link->stop() == before + 1); // nothing in between
    }
    SECTION("signed in: Sign out in the question signs out") {
        for (int y = 200; y < 520 && !popup_open(); y += 6) {
            scene.click({x, static_cast<float>(y)});
        }
        REQUIRE(popup_open());
        // From the right, the first of its two buttons is Sign out.
        for (int dy = -80; dy < 80 && popup_open(); dy += 6) {
            for (int dx = 280; dx > -280 && popup_open(); dx -= 6) {
                scene.click({size.x * 0.5f + static_cast<float>(dx),
                             size.y * 0.5f + static_cast<float>(dy)});
            }
        }
        CHECK_FALSE(popup_open());
        CHECK(scene.wait_for_command(Command::SignOut).has_value());
    }
    SECTION("signed out: a click signs in") {
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        scene.frame();
        std::optional<am::client::CommandResult> asked;
        for (int y = 200; y < 520 && !asked; y += 6) {
            scene.click({x, static_cast<float>(y)});
            const auto last = scene.link->state().last_result;
            if (last && last->command == Command::SignIn) {
                asked = last;
            }
        }
        if (!asked) {
            asked = scene.wait_for_command(Command::SignIn);
        }
        CHECK(asked.has_value());
        CHECK_FALSE(popup_open());
    }
}

TEST_CASE("the settings turn starting at login on and off (#444)", "[library][settings]") {
    const Headless imgui{{960.0f, 700.0f}};
    static std::string words;
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        words = text;
    };
    using Answer = std::expected<bool, std::error_code>;
    using Done = std::expected<void, std::error_code>;
    Answer enabled = false;
    int reads = 0;
    std::vector<bool> asked;
    Done done;
    Scene scene;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    scene.view.set_settings(&settings);
    REQUIRE(scene.wait_until_loaded());
    const auto shown = [&] {
        words.clear();
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::Begin("settings alone");
        ImGui::LogToClipboard();
        settings.draw(scene.fonts, scene.state, *scene.link);
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        return words;
    };
    const auto away = [] {
        ImGui::NewFrame();
        ImGui::Render();
    };
    CHECK_FALSE(shown().contains("START AT LOGIN")); // nothing to change it with

    settings.set_login_start({.enabled =
                                  [&] {
                                      ++reads;
                                      return enabled;
                                  },
                              .set =
                                  [&](bool on) {
                                      asked.push_back(on);
                                      if (done) {
                                          enabled = on;
                                      }
                                      return done;
                                  }});
    away();

    SECTION("where the platform can't, it isn't there") {
        enabled = std::unexpected(std::make_error_code(std::errc::function_not_supported));
        CHECK_FALSE(shown().contains("START AT LOGIN"));
    }
    SECTION("it's read once each time the page opens") {
        CHECK(shown().contains("START AT LOGIN"));
        CHECK(shown().contains("START AT LOGIN"));
        CHECK(reads == 1);
        away();
        CHECK(shown().contains("START AT LOGIN"));
        CHECK(reads == 2);
    }
    SECTION("On and Off change it, and a failure says so") {
        CHECK_FALSE(shown().contains("Couldn't"));
        const auto press = [&](const char* label) {
            ImGuiWindow* window = ImGui::FindWindowByName("settings alone");
            REQUIRE(window != nullptr);
            const ImGuiID id = ImHashStr(label, 0, ImHashStr("login start", 0, window->ID));
            ImGui::GetCurrentContext()->NavNextActivateId = id;
            ImGui::GetCurrentContext()->NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
            shown();
            return shown();
        };
        press("On");
        CHECK(asked == std::vector{true});
        CHECK(enabled == Answer{true});
        press("Off");
        CHECK(asked == std::vector{true, false});
        CHECK(enabled == Answer{false});
        done = std::unexpected(std::make_error_code(std::errc::permission_denied));
        CHECK(press("On").contains("Couldn't change it: "));
        CHECK(enabled == Answer{false});
        away();
        CHECK_FALSE(shown().contains("Couldn't"));
    }
    SECTION("so does one that can't be read") {
        enabled = std::unexpected(std::make_error_code(std::errc::permission_denied));
        CHECK(shown().contains("Couldn't check it: "));
    }
}

TEST_CASE("the settings list the keyboard shortcuts (#640)", "[library][settings]") {
    const Headless imgui{{960.0f, 700.0f}};
    // ImGui's log of the words drawn ends up here, not on the real clipboard.
    static std::string words;
    words.clear();
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        words = text;
    };
    Scene scene;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    ImGui::NewFrame();
    ImGui::SetNextWindowSize({900.0f, 2000.0f});
    ImGui::Begin("settings");
    ImGui::LogToClipboard();
    settings.draw(scene.fonts, scene.state, *scene.link);
    ImGui::LogFinish();
    ImGui::End();
    ImGui::Render();
    for (const char* keys :
         {"Space", "Left, Right", "Shift+Left, Right", "Up, Down", "Mute", "S, R", "Q", "Ctrl+F",
          "Ctrl+Shift+F", "Ctrl+1 to 5", "Ctrl+M", "Tab", "Esc"}) {
        CHECK(words.find(keys) != std::string::npos);
    }
}

TEST_CASE("signing in offers the page's address when the browser didn't open (#853)",
          "[library][settings]") {
    using am::client::Command;
    const Headless imgui{{960.0f, 1000.0f}};
    // ImGui's log of the words drawn ends up here, not on the real clipboard.
    static std::string words;
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        words = text;
    };
    Scene scene;
    am::client::SignInPage page;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    settings.set_sign_in_page(&page);
    scene.view.set_settings(&settings);
    scene.view.set_sign_in_page(&page);
    REQUIRE(scene.wait_until_loaded());
    scene.state.auth = am::common::AuthState::SigningIn;
    scene.state.sign_in_page_url = "http://127.0.0.1:50000/made-up";
    scene.state.sign_in_page_count = 1;
    CHECK(page.follow(scene.state) == am::client::SignInPage::Step::Open);

    SECTION("in the library") {}
    SECTION("in the settings") {
        for (int y = 0; y < 300 && !scene.view.settings_open(); y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
            scene.screen = Screen::Library;
        }
        REQUIRE(scene.view.settings_open());
    }
    const auto drawn = [&scene] {
        words.clear();
        ImGui::NewFrame();
        ImGui::LogToClipboard();
        scene.view.draw(scene.fonts, scene.state, scene.telemetry, *scene.link, scene.keys,
                        scene.screen);
        ImGui::LogFinish();
        ImGui::Render();
        return words;
    };
    CHECK(drawn().find("Copy address") != std::string::npos);
    CHECK(drawn().find("127.0.0.1") == std::string::npos);

    // Down the left of the pane, until a click asks the daemon for another address.
    const float x = 960.0f * 0.24f + ImGui::GetFontSize() * 3.5f;
    std::optional<am::client::CommandResult> asked;
    for (int y = 80; y < 900 && !asked; y += 6) {
        scene.click({x, static_cast<float>(y)});
        const auto last = scene.link->state().last_result;
        if (last && last->command == Command::SignIn) {
            asked = last;
        }
    }
    if (!asked) {
        asked = scene.wait_for_command(Command::SignIn);
    }
    REQUIRE(asked.has_value());
    ++scene.state.sign_in_page_count;
    CHECK(page.follow(scene.state) == am::client::SignInPage::Step::Copy);
    page.set_copied();
    CHECK(drawn().find("Copied") != std::string::npos);
    CHECK(drawn().find("127.0.0.1") == std::string::npos);
}

TEST_CASE("only the address asked for is copied (#853)", "[library][settings]") {
    using Step = am::client::SignInPage::Step;
    am::client::DaemonLinkOptions options;
    options.name = "no_daemon_sip";
    const auto link = am::client::DaemonLink::start(std::move(options), [] {});
    REQUIRE(link);
    am::client::SignInPage page;
    am::client::DaemonState state;
    CHECK(page.follow(state) == Step::Nothing);

    state.auth = am::common::AuthState::SigningIn;
    state.sign_in_page_count = 1;
    CHECK(page.follow(state) == Step::Open);
    CHECK(page.follow(state) == Step::Nothing);

    page.copy(state, **link);
    CHECK(page.follow(state) == Step::Nothing); // not answered yet
    CHECK_FALSE(page.copied());
    state.sign_in_page_count = 2;
    CHECK(page.follow(state) == Step::Copy);
    CHECK_FALSE(page.copied()); // the clipboard may refuse it
    page.set_copied();
    CHECK(page.follow(state) == Step::Nothing);
    CHECK(page.copied());

    // A copy never answered ends with its sign-in: the next one opens as usual.
    page.copy(state, **link);
    state.auth = am::common::AuthState::SignedOut;
    CHECK(page.follow(state) == Step::Nothing);
    CHECK_FALSE(page.copied());
    state.auth = am::common::AuthState::SigningIn;
    state.sign_in_page_count = 3;
    CHECK(page.follow(state) == Step::Open);
}

TEST_CASE("Copy address waits for an address on its way (#853)", "[library][settings]") {
    using Step = am::client::SignInPage::Step;
    am::client::DaemonLinkOptions options;
    options.name = "no_daemon_sip2";
    const auto link = am::client::DaemonLink::start(std::move(options), [] {});
    REQUIRE(link);
    am::client::SignInPage page;
    am::client::DaemonState state;
    state.auth = am::common::AuthState::SigningIn;
    const auto asked = [&link] { return (*link)->state().last_result.has_value(); };

    // The browser's own address hasn't come yet: that one is copied, not a second one.
    state.sign_in_page_due = true;
    page.copy(state, **link);
    page.copy(state, **link);
    CHECK(page.follow(state) == Step::Nothing);
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    CHECK_FALSE(asked());
    state.sign_in_page_count = 1;
    state.sign_in_page_due = false;
    CHECK(page.follow(state) == Step::Copy);

    // Two clicks before the next one comes: one address, copied.
    page.copy(state, **link);
    state.sign_in_page_due = true;
    page.copy(state, **link);
    CHECK(page.follow(state) == Step::Nothing);
    state.sign_in_page_count = 2;
    state.sign_in_page_due = false;
    CHECK(page.follow(state) == Step::Copy);
    CHECK(page.follow(state) == Step::Nothing);
}

TEST_CASE("an address whose sign-in has ended isn't opened or copied (#853)",
          "[library][settings]") {
    using Step = am::client::SignInPage::Step;
    am::client::SignInPage page;
    am::client::DaemonState state;
    state.auth = am::common::AuthState::SigningIn;
    CHECK(page.follow(state) == Step::Nothing);
    state.sign_in_page_count = 1;
    state.auth = am::common::AuthState::SignedOut;
    CHECK(page.follow(state) == Step::Nothing);
    state.auth = am::common::AuthState::SigningIn;
    CHECK(page.follow(state) == Step::Nothing); // the next sign-in doesn't open it either
    state.sign_in_page_count = 2;
    CHECK(page.follow(state) == Step::Open);
}

TEST_CASE("the settings link to the privacy page and the license (#464)", "[library][settings]") {
    const ImVec2 size{960.0f, 700.0f};
    const Headless imgui{size};
    static std::set<std::string> opened;
    opened.clear();
    ImGui::GetPlatformIO().Platform_OpenInShellFn = [](ImGuiContext*, const char* url) {
        opened.insert(url);
        return true;
    };
    Scene scene;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3",
                                      "https://example.invalid/repo"};
    scene.view.set_settings(&settings);
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.settings_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.settings_open());

    // The bottom of the pane, where About is.
    for (int i = 0; i < 20; ++i) {
        ImGui::GetIO().AddMousePosEvent(size.x * 0.5f, size.y * 0.4f);
        ImGui::GetIO().AddMouseWheelEvent(0.0f, -5.0f);
        scene.frame();
    }
    scene.state.auth = am::common::AuthState::SigningIn; // no sign-out question in the way
    for (int y = 300; static_cast<float>(y) < size.y - 80.0f; y += 6) {
        for (int x = 0; x < 160; x += 20) {
            scene.click({size.x * 0.24f + static_cast<float>(x), static_cast<float>(y)});
        }
    }
    CHECK(opened == std::set<std::string>{"https://example.invalid/repo/blob/main/PRIVACY.md",
                                          "https://example.invalid/repo/blob/main/LICENSE"});
}

TEST_CASE("Home lists what Apple put together, and a click plays it (#484)", "[library][home]") {
    using am::client::Command;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    // A mix, and a group with only a station, which isn't shown.
    scene.server.answer(
        am::net::recommendations_request("dev", "usr", "").url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"6-a","attributes":{"title":{"stringForDisplay":"Made for You"}},"relationships":{"contents":{"data":[)"
                R"({"id":"pl.a","type":"playlists","href":"/v1/catalog/ca/playlists/pl.a","attributes":{"name":"Sample Mix","curatorName":"Apple"}}]}}},)"
                R"({"id":"6-b","relationships":{"contents":{"data":[{"id":"ra.1","type":"stations","href":"/v1/catalog/ca/stations/ra.1"}]}}}]})"});
    const std::string songs = "/v1/catalog/ca/playlists/pl.a/tracks?limit=100";
    am::client::HomeView home{scene.library, nullptr, std::chrono::milliseconds{100}};
    scene.view.set_home(&home);
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.home_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.home_open());
    for (int i = 0; i < 500 && !scene.library.state().home.page; ++i) {
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(scene.library.state().home.page);

    const auto click_the_mix = [&] {
        const std::uint64_t before = scene.library.state().item_songs.id;
        for (int y = 160; y < 480 && scene.library.state().item_songs.id == before; y += 12) {
            scene.click({size.x * 0.24f + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)});
        }
        CHECK(scene.library.state().item_songs.id == before + 1);
        for (int i = 0;
             i < 500 && scene.library.state().item_songs.status == am::client::FetchStatus::Loading;
             ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        scene.frame();
    };

    SECTION("its songs become the queue, named after the mix") {
        scene.state.has_queue = true;
        scene.state.queue_revision = 4;
        scene.server.answer(songs, {.body = std::string{kTracksP1Json}});
        click_the_mix();
        const auto answer = scene.wait_for_command(Command::ReplaceQueue);
        REQUIRE(answer);
        scene.state.last_result =
            am::client::CommandResult{.id = answer->id,
                                      .command = Command::ReplaceQueue,
                                      .outcome = am::client::CommandOutcome::Ok};
        scene.state.queue_revision = 5;
        scene.frame();
        CHECK(scene.view.active_playlist_name() == "Sample Mix");
        CHECK(scene.view.home_open());
        // And the page is fetched again a little later, for "Recently Played".
        const auto page = scene.library.state().home.page;
        for (int i = 0; i < 500 && scene.library.state().home.page == page; ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(scene.library.state().home.page != page);
    }
    SECTION("it plays while something else is shown") {
        scene.server.answer(
            songs, {.body = std::string{kTracksP1Json}, .delay = std::chrono::milliseconds{300}});
        const std::uint64_t before = scene.library.state().item_songs.id;
        for (int y = 160; y < 480 && scene.library.state().item_songs.id == before; y += 12) {
            scene.click({size.x * 0.24f + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)});
        }
        CHECK_FALSE(scene.view.asked_queue_request());
        // Now playing is up: this view isn't drawn.
        for (int i = 0; i < 500 && !scene.view.asked_queue_request(); ++i) {
            scene.view.play_when_ready(scene.state, *scene.link);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(scene.view.asked_queue_request());
    }
    SECTION("a jump in the queue calls it off") {
        am::client::QueueView queue{&scene.library};
        scene.view.set_queue(&queue);
        set_queue_state(scene.state, 3, 1, 2);
        scene.click(toggle_at(size, true));
        REQUIRE(scene.view.queue_open());
        scene.server.answer(
            songs, {.body = std::string{kTracksP1Json}, .delay = std::chrono::milliseconds{1500}});
        const std::uint64_t before = scene.library.state().item_songs.id;
        for (int y = 160; y < 480 && scene.library.state().item_songs.id == before; y += 12) {
            scene.click({size.x * 0.24f + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)});
        }
        CHECK(click_down_the_queue(scene) == std::vector<std::size_t>{0, 2});
        CHECK(scene.library.state().item_songs.status == am::client::FetchStatus::Loading);
        for (int i = 0;
             i < 500 && scene.library.state().item_songs.status == am::client::FetchStatus::Loading;
             ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        scene.frame();
        CHECK_FALSE(scene.view.asked_queue_request());
    }
    SECTION("nothing is played when its songs can't be had") {
        scene.server.answer(songs, {.status = 404});
        click_the_mix();
        CHECK_FALSE(scene.view.asked_queue_request());
    }
    SECTION("a playlist closes it") {
        for (int y = 0; y < 400 && scene.view.home_open(); y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
            scene.screen = Screen::Library;
        }
        CHECK_FALSE(scene.view.home_open());
    }
}

TEST_CASE("Home plays a station, once at a time (#484)", "[library][home]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    // A live one, which can't be played, and one that can.
    scene.server.answer(
        am::net::recommendations_request("dev", "usr", "").url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"6-b","relationships":{"contents":{"data":[)"
                R"({"id":"ra.9","type":"stations","attributes":{"name":"Live Radio","isLive":true}},)"
                R"({"id":"ra.1","type":"stations","attributes":{"name":"Sample Mood"}}]}}}]})"});
    am::client::HomeView home{scene.library};
    scene.view.set_home(&home);
    const bool offered = GENERATE(true, false);
    scene.state.autoplay = offered ? am::common::AutoplayState::Off
                                   : am::common::AutoplayState::Unsupported; // an older daemon
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.home_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.home_open());
    for (int i = 0; i < 500 && !scene.library.state().home.page; ++i) {
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(scene.library.state().home.page);

    int y = 130;
    const auto click = [&] {
        scene.click({size.x * 0.24f + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)});
    };
    for (; y < 480 && home.asked_station() == 0; y += 12) {
        click();
    }
    REQUIRE((home.asked_station() != 0) == offered);
    if (!offered) {
        return;
    }
    CHECK(home.asked_id() == "ra.1");
    const auto sent = scene.wait_for_command(Command::PlayStation);
    REQUIRE(sent);
    CHECK(sent->id == home.asked_station());
    CHECK(scene.library.state().item_songs.id == 0); // its songs aren't ours to fetch
    click();
    CHECK(home.asked_station() == sent->id); // still waiting for that one

    SECTION("it plays") {
        scene.state.station_result = am::client::CommandResult{
            .id = sent->id, .command = Command::PlayStation, .outcome = CommandOutcome::Ok};
    }
    const auto fails = [&](CommandOutcome outcome, bool at_once) {
        const am::client::CommandResult result{
            .id = sent->id, .command = Command::PlayStation, .outcome = outcome};
        scene.state.station_result = result;
        scene.state.station_refused = at_once;
        // Another command can have finished since.
        scene.state.last_result = am::client::CommandResult{
            .id = sent->id + 1, .command = Command::Pause, .outcome = CommandOutcome::Ok};
    };
    static std::string drawn;
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* words) {
        drawn = words;
    };
    const auto says = [&scene](std::string_view words) {
        drawn.clear();
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::LogToClipboard();
        scene.view.draw(scene.fonts, scene.state, scene.telemetry, *scene.link, {}, scene.screen);
        ImGui::LogFinish();
        ImGui::Render();
        CHECK(drawn.find("Refresh") != std::string::npos);
        return drawn.find(words) != std::string::npos;
    };
    constexpr std::string_view kProblem = "\xE2\x80\x9CSample Mood\xE2\x80\x9D: ";
    SECTION("no songs are said to be missing") {
        fails(CommandOutcome::Failed, false);
        CHECK(says(std::string{kProblem} + "couldn't load its songs right now"));
    }
    SECTION("the daemon can't ask") {
        fails(CommandOutcome::Failed, true);
        CHECK(says(std::string{kProblem} + "Couldn't play the station: "));
    }
    SECTION("a daemon that can't play songs") {
        fails(CommandOutcome::NotSupported, true);
        CHECK(says(std::string{kProblem} + "Couldn't play the station: this daemon was built"));
    }
    SECTION("the daemon never says") {
        fails(CommandOutcome::TimedOut, false);
        CHECK(says("Couldn't play the station: the daemon didn't answer in time"));
    }
    SECTION("signing out takes the message away") {
        fails(CommandOutcome::Failed, false);
        CHECK(says(kProblem));
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        scene.state.auth = am::common::AuthState::SignedIn;
        for (int i = 0; i < 500 && !scene.library.state().home.page; ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK_FALSE(says(kProblem));
    }
    SECTION("the daemon goes away meanwhile") {
        fails(CommandOutcome::ConnectionLost, false);
        CHECK(says("Couldn't play the station: the connection dropped"));
    }
    SECTION("a playlist was played meanwhile") {
        // The lowest one in the side bar has no songs.
        for (int at = 300; at > 0 && !scene.view.asked_queue_request(); at -= 12) {
            scene.click({80.0f, static_cast<float>(at)});
            scene.screen = Screen::Library;
            for (int row = 180; row < 480 && !scene.view.home_open() &&
                                !scene.view.asked_queue_request() && scene.wait_until_loaded();
                 row += 32) {
                scene.double_click({500.0f, static_cast<float>(row)});
            }
        }
        REQUIRE_FALSE(scene.view.home_open());
        REQUIRE(scene.view.asked_queue_request());
        fails(CommandOutcome::Failed, false);
        for (int at = 0; at < 300 && !scene.view.home_open(); at += 6) {
            scene.click({80.0f, static_cast<float>(at)});
            scene.screen = Screen::Library;
        }
        REQUIRE(scene.view.home_open());
        CHECK_FALSE(says(kProblem));
        return;
    }
    SECTION("signed out meanwhile") {
        scene.state.auth = am::common::AuthState::SignedOut;
        SECTION("here") { scene.frame(); }
        SECTION("from Now playing") { scene.follow_only(); }
        fails(CommandOutcome::Failed, false);
        scene.state.auth = am::common::AuthState::SignedIn;
        for (int i = 0; i < 500 && !scene.library.state().home.page; ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK_FALSE(says(kProblem));
    }
    scene.frame();
    for (y = 130; y < 480 && home.asked_station() == sent->id; y += 12) {
        click();
    }
    CHECK(home.asked_station() > sent->id);
}

TEST_CASE("Home shows what was played last first, and only once (#680)", "[library][home]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    const bool apple_has_it = GENERATE(false, true);
    const bool ours_comes = GENERATE(false, true);
    INFO(apple_has_it << ' ' << ours_comes);
    const std::string group = apple_has_it ? "Recently Played" : "Made for You";
    scene.server.answer(
        am::net::recommendations_request("dev", "usr", "").url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"6-a","attributes":{"title":{"stringForDisplay":")" + group +
                R"("}},"relationships":{"contents":{"data":[{"id":"pl.a","type":"playlists","href":"/v1/catalog/ca/playlists/pl.a","attributes":{"name":"Sample Mix"}}]}}}]})"});
    scene.server.answer(
        am::net::recently_played_request("dev", "usr", "").url,
        am::test::Answer{
            .status = ours_comes ? 200 : 500,
            .body =
                R"({"data":[{"id":"ra.1","type":"stations","href":"/v1/catalog/ca/stations/ra.1"},)"
                R"({"id":"l.r","type":"library-albums","href":"/v1/me/library/albums/l.r","attributes":{"name":"Last Played"}}]})"});
    scene.server.answer("/v1/me/library/albums/l.r/tracks?limit=100",
                        {.body = std::string{kTracksP1Json}});
    am::client::HomeView home{scene.library};
    scene.view.set_home(&home);
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.home_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.home_open());
    for (int i = 0; i < 500; ++i) {
        const auto state = scene.library.state().home;
        if (state.page && !state.recent_loading) {
            break;
        }
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE((scene.library.state().home.recent != nullptr) == ours_comes);
    scene.frame();

    // The first cover on the page.
    int y = 130;
    const auto click = [&] {
        scene.click({size.x * 0.24f + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)});
    };
    for (; y < 480 && home.asked_id().empty(); y += 12) {
        click();
    }
    CHECK(home.asked_id() == (ours_comes ? "l.r" : "pl.a"));
    // Apple's own group isn't there a second time; any other one is.
    for (; y < 480; y += 12) {
        click();
    }
    CHECK(home.asked_id() == (ours_comes && apple_has_it ? "l.r" : "pl.a"));
}

TEST_CASE("a click on an album or a playlist in Search plays it (#502, #503)",
          "[library][search]") {
    using am::client::Command;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    const std::string_view kind = GENERATE("albums", "playlists");
    INFO(kind);
    SearchScene s;
    s.server.answer(am::net::catalog_search_request("token", "us", "hallway", 25, "").url,
                    am::test::Answer{.body = R"({"results":{")" + std::string{kind} +
                                             R"(":{"data":[{"id":"55","type":")" +
                                             std::string{kind} + R"(","href":"/v1/catalog/us/)" +
                                             std::string{kind} +
                                             R"(/55","attributes":{"name":"Sampler"}}]}}})"});
    const std::string songs = "/v1/catalog/us/" + std::string{kind} + "/55/tracks?limit=100";
    s.scene.state.has_queue = true;
    s.scene.state.queue_revision = 4;
    s.open_search();
    s.type_and_enter("hallway");
    REQUIRE(s.wait_until_done());

    const auto click_it = [&] {
        for (int y = 100; y < 500 && s.scene.library.state().item_songs.id == 0; y += 8) {
            s.scene.click({size.x * 0.6f, static_cast<float>(y)});
        }
    };
    const auto wait_for_songs = [&] {
        for (int i = 0; i < 500 && s.scene.library.state().item_songs.status ==
                                       am::client::FetchStatus::Loading;
             ++i) {
            s.scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        s.scene.frame();
    };

    SECTION("its songs become the queue, named after it") {
        s.scene.server.answer(songs, {.body = std::string{kTracksP1Json}});
        click_it();
        REQUIRE(s.scene.library.state().item_songs.id == 1);
        wait_for_songs();
        const auto answer = s.scene.wait_for_command(Command::ReplaceQueue);
        REQUIRE(answer);
        s.scene.state.last_result =
            am::client::CommandResult{.id = answer->id,
                                      .command = Command::ReplaceQueue,
                                      .outcome = am::client::CommandOutcome::Ok};
        s.scene.state.queue_revision = 5;
        s.scene.frame();
        CHECK(s.scene.view.active_playlist_name() == "Sampler");
        CHECK(s.scene.view.search_open());
    }
    SECTION("nothing is played when its songs can't be had") {
        s.scene.server.answer(songs, {.status = 404});
        click_it();
        REQUIRE(s.scene.library.state().item_songs.id == 1);
        wait_for_songs();
        CHECK_FALSE(s.scene.view.asked_queue_request());
    }
    SECTION("a jump in the queue calls it off") {
        am::client::QueueView queue{&s.scene.library};
        s.scene.view.set_queue(&queue);
        set_queue_state(s.scene.state, 3, 1, 2);
        s.scene.click(toggle_at(size, true));
        REQUIRE(s.scene.view.queue_open());
        s.scene.server.answer(
            songs, {.body = std::string{kTracksP1Json}, .delay = std::chrono::milliseconds{1500}});
        click_it();
        CHECK(click_down_the_queue(s.scene) == std::vector<std::size_t>{0, 2});
        CHECK(s.scene.library.state().item_songs.status == am::client::FetchStatus::Loading);
        wait_for_songs();
        CHECK_FALSE(s.scene.view.asked_queue_request());
    }
    SECTION("signed out, it isn't asked for") {
        s.scene.state.auth = am::common::AuthState::SignedOut;
        click_it();
        CHECK(s.scene.library.state().item_songs.id == 0);
        CHECK_FALSE(s.scene.view.asked_queue_request());
    }
}

TEST_CASE("the song that plays is marked in its playlist (#636)", "[library][view]") {
    using am::common::PlaybackState;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    scene.state.track_source = am::common::TrackSource::Catalog;
    // How much is drawn: a mark takes fewer points than the number it stands for.
    const auto drawn = [&](std::uint64_t song, PlaybackState playback) {
        scene.state.track_catalog_id = song;
        scene.state.playback = playback;
        scene.frame();
        scene.frame();
        return ImGui::GetDrawData()->TotalVtxCount;
    };
    CHECK(drawn(1001, PlaybackState::Playing) != drawn(9999, PlaybackState::Playing));
    CHECK(drawn(1001, PlaybackState::Paused) != drawn(9999, PlaybackState::Paused));
    CHECK(drawn(1001, PlaybackState::Stopped) == drawn(9999, PlaybackState::Stopped));
}

TEST_CASE("Show playing song scrolls the playlist to it (#724)", "[library][view]") {
    ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{nullptr, false};
    scene.server.answer(
        am::net::library_playlists_request("dev", "usr", 100, "").url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"p.1","type":"library-playlists","attributes":{"name":"Long"}}]})"});
    std::string body = R"({"data":[)";
    for (int i = 0; i < 90; ++i) {
        const std::string id = std::to_string(2001 + i);
        body += i == 0 ? "" : ",";
        body += R"({"id":"i.)";
        body += id;
        body += R"(","type":"library-songs","attributes":{"name":"Song )";
        body += std::to_string(100 + i);
        body += R"(","playParams":{"id":"i.1","kind":"song","catalogId":")";
        body += id;
        body += R"("}}})";
    }
    body += "]}";
    scene.server.answer(am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
                        am::test::Answer{.body = body});
    REQUIRE(scene.wait_until_loaded());
    scene.state.track_source = am::common::TrackSource::Catalog;
    scene.state.track_catalog_id = 2061;
    scene.frame();

    const ImGuiWindow* pane = nullptr;
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
        if (std::string_view{window->Name}.find("##playlist_") != std::string_view::npos) {
            pane = window;
        }
    }
    REQUIRE(pane != nullptr);
    // Clicks the button when it's there, and says where the playlist is scrolled to.
    const auto click_it = [&] {
        for (int y = 120; y < 330; y += 16) { // steps that can't miss it
            for (int across = 20; across < static_cast<int>(pane->Size.x); across += 100) {
                const float x = pane->Pos.x + static_cast<float>(across);
                ImGui::GetIO().AddMousePosEvent(x, static_cast<float>(y));
                scene.frame();
                scene.frame();
                const ImGuiContext& g = *ImGui::GetCurrentContext();
                if (g.HoveredWindow == pane &&
                    g.HoveredIdPreviousFrame == g.HoveredWindow->GetID("Show playing song")) {
                    scene.click({x, static_cast<float>(y)});
                    scene.frame();
                    return pane->Scroll.y;
                }
            }
        }
        return pane->Scroll.y;
    };

    SECTION("far down") {
        const float row = ImGui::GetFontSize() * 2.7f;
        const float scroll = click_it();
        CHECK(scroll > row * 55.0f);
        CHECK(scroll < row * 65.0f);
        CHECK_FALSE(scene.view.asked_queue_request());
        CHECK(scene.view.take_scrolled());
        CHECK_FALSE(scene.view.take_scrolled()); // told once
    }
    SECTION("with the queue panel beside it") {
        am::client::QueueView queue{&scene.library};
        scene.view.set_queue(&queue);
        scene.click(toggle_at(size, true));
        REQUIRE(scene.view.queue_open());
        CHECK(click_it() > 0.0f);
    }
    SECTION("near the top") {
        scene.state.track_catalog_id = 2003;
        CHECK(click_it() < ImGui::GetFontSize() * 2.7f * 4.0f);
    }
    SECTION("a song that isn't in it has no button") {
        scene.state.track_catalog_id = 9999;
        CHECK(click_it() == 0.0f);
        CHECK_FALSE(scene.view.take_scrolled());
    }
    SECTION("nothing plays") {
        scene.state.playback = am::common::PlaybackState::Stopped;
        CHECK(click_it() == 0.0f);
    }
    const auto find = [&](const char* words) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        scene.press(ImGuiKey_F);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        scene.frame();
        scene.type(words);
    };
    SECTION("to its place among those the find box found") {
        am::client::QueueView queue{&scene.library};
        scene.view.set_queue(&queue);
        SECTION("the whole width") {}
        SECTION("the queue panel beside it") { scene.view.set_queue_open(true); }
        scene.state.track_catalog_id = 2070; // Song 169, the 70th of all
        find("6");
        REQUIRE(scene.view.found());
        CHECK(scene.view.found()->size() == 18);
        CHECK(scene.view.found()->at(15) == 69);
        const float row = ImGui::GetFontSize() * 2.7f;
        const float scroll = click_it(); // "18 of 90" is beside it
        CHECK(scroll > row * 4.0f);
        CHECK(scroll < row * 16.0f);
    }
    SECTION("only the find box when there's no room") {
        size = {640.0f, 400.0f};
        ImGui::GetIO().DisplaySize = size;
        am::client::QueueView queue{&scene.library};
        scene.view.set_queue(&queue);
        scene.view.set_queue_open(true);
        scene.frame();
        scene.frame();
        CHECK(click_it() == 0.0f);
        find("song 160");
        REQUIRE(scene.view.found());
        CHECK(scene.view.found()->size() == 1);
        CHECK(click_it() == 0.0f);
    }
    SECTION("the next song that plays") {
        scene.state.track_catalog_id = 2031; // after a frame with another
        const float scroll = click_it();
        CHECK(scroll > ImGui::GetFontSize() * 2.7f * 25.0f);
        CHECK(scroll < ImGui::GetFontSize() * 2.7f * 35.0f);
    }
    SECTION("not when the find box leaves it out") {
        find("song 18");
        REQUIRE(scene.view.found());
        CHECK(scene.view.found()->size() == 11);
        CHECK(click_it() == 0.0f);
        CHECK_FALSE(scene.view.take_scrolled());
    }
}

TEST_CASE("Add to queue on a playlist's song adds it and says so (#466)", "[library][queue]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    using am::client::CommandResult;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    REQUIRE(scene.add_to_queue(500.0f, 200, 420));
    // Nothing else was asked for: not a play, not a jump.
    CHECK_FALSE(scene.view.asked_queue_request());
    const auto answer = scene.wait_for_command(Command::AppendQueue);
    REQUIRE(answer);
    CHECK(scene.view.song_menu().note().empty()); // no answer drawn yet

    SECTION("added") {
        scene.state.last_result = CommandResult{
            .id = answer->id, .command = Command::AppendQueue, .outcome = CommandOutcome::Ok};
        scene.frame();
        CHECK(scene.view.song_menu().note() ==
              "Added \xE2\x80\x9CSodium Lights\xE2\x80\x9D to the queue");
        // Gone by itself after a few seconds.
        for (int i = 0; i < 60 * 4; ++i) {
            scene.frame();
        }
        CHECK(scene.view.song_menu().note().empty());
    }
    SECTION("refused") {
        scene.state.last_result = CommandResult{
            .id = answer->id, .command = Command::AppendQueue, .outcome = CommandOutcome::Failed};
        scene.frame();
        CHECK(scene.view.song_menu().note() ==
              "Couldn't add to the queue: the queue is full, or the song couldn't start.");
    }
    SECTION("the answer went by unseen") {
        scene.state.last_result = CommandResult{
            .id = answer->id + 1, .command = Command::Toggle, .outcome = CommandOutcome::Ok};
        scene.frame();
        CHECK(scene.view.song_menu().note().empty());
    }
}

TEST_CASE("Copy link on a song copies its page at Apple and says so (#637)", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    // Not the real clipboard.
    static std::string copied;
    copied.clear();
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        copied = text;
    };
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    REQUIRE(scene.open_song_menu(500.0f, 200, 420));
    const ImGuiWindow* menu = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
    const float em = ImGui::GetFontSize();
    scene.click({menu->Pos.x + em * 1.5f, menu->Pos.y + menu->Size.y - em * 1.2f}); // the last one
    CHECK(copied == "https://music.apple.com/song/1001");
    CHECK(Scene::open_popups() == 0);
    CHECK(scene.view.song_menu().note() ==
          "Copied the link to \xE2\x80\x9CSodium Lights\xE2\x80\x9D");
    CHECK_FALSE(scene.view.asked_queue_request());
    CHECK(scene.view.song_menu().last_sent().empty());
}

TEST_CASE("the song in the player bar has its menu there (#750)", "[library][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const float em = ImGui::GetFontSize();
    const ImVec2 song{em * 8.0f, size.y - em * 2.8f};

    // Nothing plays, then the test tone: neither is a song at Apple.
    scene.right_click(song);
    CHECK(Scene::open_popups() == 0);
    scene.state.has_track = true;
    scene.state.playback = am::common::PlaybackState::Playing;
    scene.state.track_source = am::common::TrackSource::Tone;
    scene.state.track_title = "Last Bus";
    scene.right_click(song);
    CHECK(Scene::open_popups() == 0);

    scene.state.track_source = am::common::TrackSource::Catalog;
    scene.state.track_catalog_id = 1004;
    scene.right_click(song);
    REQUIRE(Scene::open_popups() == 1);
    CHECK(scene.screen == Screen::Library); // only a left click opens the player

    // The next song starts while the menu is up: it stays about this one.
    scene.state.track_catalog_id = 1005;
    scene.state.track_title = "Graph Theory";
    scene.frame();
    REQUIRE(Scene::open_popups() == 1);
    const ImGuiWindow* menu = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
    scene.click({menu->Pos.x + em * 1.5f, menu->Pos.y + em * 1.2f}); // Add to queue
    CHECK(Scene::open_popups() == 0);
    CHECK(scene.view.song_menu().last_sent() == std::vector<std::uint64_t>{1004});
    CHECK(scene.wait_for_command(am::client::Command::AppendQueue));
}

TEST_CASE("the Menu key opens a song's menu, and Enter picks from it", "[library][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const auto item = scene.open_song_menu(500.0f, 200, 420);
    REQUIRE(item);
    scene.press(ImGuiKey_Escape);
    REQUIRE(Scene::open_popups() == 0);
    // A click picks the song and puts the keyboard on it.
    scene.click({item->x, item->y - ImGui::GetFontSize() * 1.2f});

    scene.press(ImGuiKey_Menu);
    CHECK(Scene::open_popups() == 1);
    scene.press(ImGuiKey_Enter);
    CHECK(Scene::open_popups() == 0);
    CHECK(scene.wait_for_command(am::client::Command::AppendQueue));
}

TEST_CASE("a key pressed any time after a click on Search is the box's", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    s.open_search();
    // An event buys two frames (FramePacer). The first ended open_search(); after
    // the second the window sleeps until the next event, which can be the key.
    s.scene.frame();
    CHECK_FALSE(am::client::player_takes_keys());
}

TEST_CASE("so is one pressed after a tap on Search", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    REQUIRE(s.scene.wait_until_loaded());
    const auto two_frames = [&] { // what an event buys (FramePacer)
        s.scene.frame();
        s.scene.frame();
    };
    // A tap's press and release come together, and ImGui spreads them over both.
    ImGuiIO& io = ImGui::GetIO();
    bool more = false;
    for (int y = 0; y < 300 && !s.scene.view.search_open(); y += 6) {
        io.AddMousePosEvent(80.0f, static_cast<float>(y));
        two_frames();
        (void)s.search_view.take_focus_asked();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        two_frames();
        more = s.search_view.take_focus_asked();
    }
    REQUIRE(s.scene.view.search_open());
    if (more) {
        two_frames();
    }
    CHECK_FALSE(am::client::player_takes_keys());
}

TEST_CASE("Tab works again after Escape, and the player gets its keys back", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    scene.press(ImGuiKey_Tab);
    scene.press(ImGuiKey_Tab);
    CHECK(ImGui::IsAnyItemFocused());
    CHECK_FALSE(am::client::player_takes_keys());
    scene.press(ImGuiKey_Escape);
    CHECK_FALSE(ImGui::IsAnyItemFocused());
    CHECK(am::client::player_takes_keys());
    scene.press(ImGuiKey_Tab);
    CHECK(ImGui::IsAnyItemFocused());
    const ImGuiID first = ImGui::GetFocusID();
    scene.press(ImGuiKey_Tab);
    CHECK(ImGui::GetFocusID() != first);
}

TEST_CASE("the note goes by itself while nothing plays (#466)", "[library][queue]") {
    using am::client::Command;
    using am::client::FramePacer;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.state.playback = am::common::PlaybackState::Paused;
    REQUIRE(scene.wait_until_loaded());
    REQUIRE(scene.add_to_queue(500.0f, 200, 420));
    const auto answer = scene.wait_for_command(Command::AppendQueue);
    REQUIRE(answer);
    scene.state.last_result = am::client::CommandResult{.id = answer->id,
                                                        .command = Command::AppendQueue,
                                                        .outcome = am::client::CommandOutcome::Ok};

    // The window's loop, with nothing happening after the answer: it sleeps as
    // long as the pacer says, and draws when the pacer wants a frame.
    FramePacer pacer;
    std::uint64_t now_ms = 0;
    std::uint64_t drawn_ms = 0;
    bool shown = false;
    std::int32_t wait = 0;
    for (int i = 0; i < 100 && wait != FramePacer::kWaitForever; ++i) {
        now_ms += static_cast<std::uint64_t>(wait);
        pacer.set_ticking(scene.view.note_shown());
        if (pacer.should_draw(now_ms)) {
            scene.frame(static_cast<float>(now_ms - drawn_ms + 1) / 1000.0f);
            drawn_ms = now_ms;
            pacer.on_frame_drawn(now_ms);
            shown = shown || scene.view.note_shown();
        }
        wait = pacer.wait_ms(now_ms);
    }
    CHECK(shown);
    CHECK(wait == FramePacer::kWaitForever); // and then it sleeps again
    CHECK_FALSE(scene.view.note_shown());
    CHECK(now_ms < 6000);
}

TEST_CASE("Add to queue on a search result adds it and doesn't play it (#466)",
          "[library][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    SearchScene s;
    s.open_search();
    s.type_and_enter("hallway");
    REQUIRE(s.wait_until_done());
    REQUIRE(s.scene.add_to_queue(size.x * 0.6f, 100, 520));
    CHECK(s.scene.wait_for_command(am::client::Command::AppendQueue).has_value());
    CHECK_FALSE(s.search_view.asked_for());
}

TEST_CASE("double-clicking Add to queue only adds the song (#466)", "[library][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};

    SECTION("over a playlist") {
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        const auto item = scene.open_song_menu(500.0f, 200, 420);
        REQUIRE(item);
        scene.double_click(*item);
        CHECK(scene.wait_for_command(am::client::Command::AppendQueue).has_value());
        CHECK_FALSE(scene.view.asked_queue_request()); // the row under it didn't play
        // The next double-click is one again.
        scene.frame(1.0f);
        for (int y = 180; y < 380 && !scene.view.asked_queue_request(); y += 16) {
            scene.double_click({500.0f, static_cast<float>(y)});
        }
        CHECK(scene.view.asked_queue_request());
    }
    SECTION("over the search") {
        SearchScene s;
        s.open_search();
        s.type_and_enter("hallway");
        REQUIRE(s.wait_until_done());
        // Low on its row, so the menu's item isn't over the empty space below:
        // from there up, the first row found is the one song's.
        const auto item = s.scene.open_song_menu(size.x * 0.6f, 100, 520);
        REQUIRE(item);
        s.scene.double_click(*item);
        CHECK(s.scene.wait_for_command(am::client::Command::AppendQueue).has_value());
        CHECK_FALSE(s.search_view.asked_for());
    }
}

TEST_CASE("the menu adds the song it was opened on, whatever comes in under it (#466)",
          "[library][queue]") {
    using am::client::Command;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    SearchScene s;
    s.server.answer(
        am::net::catalog_search_request("token", "us", "other", 25, "").url,
        am::test::Answer{
            .body =
                R"({"results":{"songs":{"data":[{"id":"77","type":"songs","attributes":{"name":"Other Song","artistName":"B","albumName":"C","durationInMillis":120000}}]}}})"});
    s.open_search();
    s.type_and_enter("hallway");
    REQUIRE(s.wait_until_done());
    const auto item = s.scene.open_song_menu(size.x * 0.6f, 100, 520);
    REQUIRE(item);
    s.search.search("other");
    REQUIRE(s.wait_until_done());
    REQUIRE(s.search.state().page->results.songs.front().title == "Other Song");
    s.scene.click(*item);
    const auto answer = s.scene.wait_for_command(Command::AppendQueue);
    REQUIRE(answer);
    s.scene.state.last_result =
        am::client::CommandResult{.id = answer->id,
                                  .command = Command::AppendQueue,
                                  .outcome = am::client::CommandOutcome::Ok};
    s.scene.frame();
    CHECK(s.scene.view.song_menu().note() ==
          "Added \xE2\x80\x9CHallway Light\xE2\x80\x9D to the queue");
}

TEST_CASE("a song that can't be played has no menu (#466)", "[library][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene{nullptr, false};
    scene.server.answer(am::net::library_playlists_request("dev", "usr", 100, "").url,
                        am::test::Answer{.body = std::string{kPlaylistsJson}});
    scene.server.answer(
        am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"i.up","type":"library-songs","attributes":{"name":"Upload","artistName":"Me","albumName":"Local","durationInMillis":120000}}]})"});
    REQUIRE(scene.wait_until_loaded());
    CHECK_FALSE(scene.add_to_queue(500.0f, 200, 420));
}

TEST_CASE("songs added in quick succession keep the playlist's name (#466)", "[library][queue]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    using am::client::CommandResult;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.state.has_queue = true;
    scene.state.queue_revision = 4;
    REQUIRE(scene.wait_until_loaded());
    const auto answer = [&](am::client::RequestId id, Command command, CommandOutcome outcome) {
        scene.state.last_result = CommandResult{.id = id, .command = command, .outcome = outcome};
    };
    // Adds a song and gives back the request, before anyone answered it here.
    am::client::RequestId last = 0;
    const auto add = [&] {
        REQUIRE(scene.add_to_queue(500.0f, 200, 420));
        for (int i = 0; i < 400; ++i) {
            const auto r = scene.link->state().last_result;
            if (r && r->command == Command::AppendQueue && r->id > last) {
                last = r->id;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        FAIL("the song wasn't added");
    };
    for (int y = 180; y < 380 && !scene.view.asked_queue_request(); y += 16) {
        scene.double_click({500.0f, static_cast<float>(y)});
    }
    REQUIRE(scene.view.asked_queue_request());
    const am::client::RequestId played = *scene.view.asked_queue_request();
    CHECK(scene.view.active_playlist_name().empty());

    SECTION("one before the playlist's own answer") {
        add();
        SECTION("both work") {
            answer(played, Command::ReplaceQueue, CommandOutcome::Ok);
            scene.state.queue_revision = 5;
            scene.frame();
            answer(last, Command::AppendQueue, CommandOutcome::Ok);
            scene.frame();
            scene.state.queue_revision = 6;
            scene.frame();
            CHECK(scene.view.active_playlist_name() == "Late Night Drive");
        }
        SECTION("the playlist doesn't start") {
            answer(played, Command::ReplaceQueue, CommandOutcome::Failed);
            scene.frame();
            answer(last, Command::AppendQueue, CommandOutcome::Ok);
            scene.state.queue_revision = 5;
            scene.frame();
            CHECK(scene.view.active_playlist_name().empty());
        }
        SECTION("the song isn't added") {
            answer(played, Command::ReplaceQueue, CommandOutcome::Ok);
            scene.state.queue_revision = 5;
            scene.frame();
            answer(last, Command::AppendQueue, CommandOutcome::Failed);
            scene.frame();
            CHECK(scene.view.active_playlist_name() == "Late Night Drive");
        }
    }
    SECTION("two while it plays") {
        answer(played, Command::ReplaceQueue, CommandOutcome::Ok);
        scene.state.queue_revision = 5;
        scene.frame();
        REQUIRE(scene.view.active_playlist_name() == "Late Night Drive");
        add();
        const am::client::RequestId first = last;
        add();
        scene.state.queue_revision = 6; // the first song's, before its answer
        scene.frame();
        answer(first, Command::AppendQueue, CommandOutcome::Ok);
        scene.frame();
        scene.state.queue_revision = 7;
        answer(last, Command::AppendQueue, CommandOutcome::Ok);
        scene.frame();
        CHECK(scene.view.active_playlist_name() == "Late Night Drive");
    }
    // Someone else's change still clears it.
    scene.state.queue_revision += 1;
    scene.frame();
    CHECK(scene.view.active_playlist_name().empty());
}

TEST_CASE("adding a song keeps naming the playlist that plays (#466)", "[library][queue]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    using am::client::CommandResult;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    scene.state.has_queue = true;
    scene.state.queue_revision = 4;
    REQUIRE(scene.wait_until_loaded());
    for (int y = 180; y < 380 && !scene.view.asked_queue_request(); y += 16) {
        scene.double_click({500.0f, static_cast<float>(y)});
    }
    REQUIRE(scene.view.asked_queue_request());
    scene.state.last_result = CommandResult{.id = *scene.view.asked_queue_request(),
                                            .command = Command::ReplaceQueue,
                                            .outcome = CommandOutcome::Ok};
    scene.state.queue_revision = 5;
    scene.frame();
    REQUIRE(scene.view.active_playlist_name() == "Late Night Drive");

    REQUIRE(scene.add_to_queue(500.0f, 200, 420));
    const auto answer = scene.wait_for_command(Command::AppendQueue);
    REQUIRE(answer);
    // The answer comes before the queue's new revision, in either frame.
    scene.state.last_result = CommandResult{
        .id = answer->id, .command = Command::AppendQueue, .outcome = CommandOutcome::Ok};
    scene.frame();
    CHECK(scene.view.active_playlist_name() == "Late Night Drive");
    scene.state.queue_revision = 6;
    scene.frame();
    CHECK(scene.view.active_playlist_name() == "Late Night Drive");
    // Someone else's change still clears it.
    scene.state.queue_revision = 7;
    scene.frame();
    CHECK(scene.view.active_playlist_name().empty());
}

TEST_CASE("Add to playlist lists the playlists that can be edited and says how it went (#467)",
          "[library][add]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene{nullptr, false};
    // The first can't be edited, so the only one in the list is the second.
    scene.server.answer(
        am::net::library_playlists_request("dev", "usr", 100, "").url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"p.1","type":"library-playlists","attributes":{"name":"Theirs","canEdit":false}},)"
                R"({"id":"p.2","type":"library-playlists","attributes":{"name":"Mine ## too","canEdit":true}}]})"});
    scene.server.answer(am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
                        am::test::Answer{.body = std::string{kTracksP1Json}});
    const std::string added_to = "/v1/me/library/playlists/p.2/tracks";
    REQUIRE(scene.wait_until_loaded());
    const int before = scene.server.requests();

    auto wait_for_note = [&] {
        for (int i = 0; i < 500 && scene.view.song_menu().note().empty(); ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return scene.view.song_menu().note();
    };

    SECTION("added") {
        scene.server.answer(added_to, {.status = 204});
        REQUIRE(scene.add_to_playlist(500.0f, 200, 420));
        CHECK(wait_for_note() == "Added \xE2\x80\x9CSodium Lights\xE2\x80\x9D to "
                                 "\xE2\x80\x9CMine ## too\xE2\x80\x9D");
        CHECK(scene.server.requests() == before + 1);
        CHECK(scene.server.last_request().ends_with(R"({"data":[{"id":"1001","type":"songs"}]})"));
    }
    SECTION("the answer waits for this view to be back") {
        scene.server.answer(added_to, {.status = 204});
        REQUIRE(scene.add_to_playlist(500.0f, 200, 420));
        for (int i = 0; i < 500 && scene.view.song_menu().note().empty(); ++i) {
            scene.follow_only();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        for (int i = 0; i < 60 * 10; ++i) {
            scene.follow_only();
        }
        CHECK_FALSE(scene.view.song_menu().note().empty());
        for (int i = 0; i < 60 * 4; ++i) {
            scene.frame();
        }
        CHECK(scene.view.song_menu().note().empty()); // seen, and gone
    }
    SECTION("turned down") {
        scene.server.answer(added_to, {.status = 403});
        REQUIRE(scene.add_to_playlist(500.0f, 200, 420));
        CHECK(wait_for_note() ==
              "Didn't add \xE2\x80\x9CSodium Lights\xE2\x80\x9D: Apple didn't allow it (403)");
    }
    SECTION("no clear answer") {
        scene.server.answer(added_to, {.hang_up = true});
        REQUIRE(scene.add_to_playlist(500.0f, 200, 420));
        CHECK(wait_for_note() ==
              "No clear answer from Apple. Look in \xE2\x80\x9CMine ## too\xE2\x80\x9D for "
              "\xE2\x80\x9CSodium Lights\xE2\x80\x9D before adding it again");
        CHECK(scene.server.requests() == before + 1);
    }
}

TEST_CASE("New playlist... makes one with the song in it, and says how it went (#467)",
          "[library][add]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene; // none of its playlists can be edited: the list still opens
    const std::string create_at = "/v1/me/library/playlists";
    REQUIRE(scene.wait_until_loaded());
    const int before = scene.server.requests();

    auto wait_for_note = [&] {
        for (int i = 0; i < 500 && scene.view.song_menu().note().empty(); ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return scene.view.song_menu().note();
    };
    REQUIRE(scene.new_playlist(500.0f, 200, 420));
    REQUIRE(Scene::dialog() != nullptr);
    CHECK(ImGui::GetIO().WantTextInput);
    // With these, the player takes no keys (player_takes_keys()).
    CHECK(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup));

    SECTION("Enter makes it, and the list is fetched again") {
        scene.server.answer(create_at, {.status = 201});
        scene.type("Road \"trip\"");
        scene.press(ImGuiKey_Enter);
        CHECK(Scene::dialog() == nullptr);
        CHECK(wait_for_note() ==
              "Made \xE2\x80\x9CRoad \"trip\"\xE2\x80\x9D. It can take a moment to show");
        CHECK(scene.server.wait_for_requests(before + 2, std::chrono::seconds{5}));
    }
    SECTION("the name and the song, as sent") {
        scene.server.answer(create_at, {.status = 403});
        scene.type("  Road \\ \xC3\xA9  ");
        scene.press(ImGuiKey_Enter);
        CHECK(wait_for_note() == "Didn't make \xE2\x80\x9CRoad \\ \xC3\xA9\xE2\x80\x9D: "
                                 "Apple didn't allow it (403)");
        CHECK(scene.server.requests() == before + 1);
        CHECK(scene.server.last_request().starts_with("POST " + create_at + " HTTP/1.1\r\n"));
        CHECK(scene.server.last_request().ends_with(
            "{\"attributes\":{\"name\":\"Road \\\\ \xC3\xA9\"},\"relationships\":{\"tracks\":"
            "{\"data\":[{\"id\":\"1001\",\"type\":\"songs\"}]}}}"));
    }
    SECTION("no clear answer") {
        scene.server.answer(create_at, {.hang_up = true});
        scene.type("Road");
        scene.press(ImGuiKey_Enter);
        CHECK(wait_for_note() ==
              "No clear answer from Apple (network error). Press Refresh and look for "
              "\xE2\x80\x9CRoad\xE2\x80\x9D before trying again");
        // Sent once; then the playlists are fetched again, to see.
        CHECK(scene.server.wait_for_requests(before + 2, std::chrono::seconds{5}));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(scene.server.requests() == before + 2);
    }
    SECTION("an empty or only-spaces name can't be created") {
        scene.press(ImGuiKey_Enter);
        CHECK(Scene::dialog() != nullptr);
        scene.type("   ");
        scene.press(ImGuiKey_Enter);
        CHECK(Scene::dialog() != nullptr);
        CHECK(scene.server.requests() == before);
        // The box keeps the keyboard: what's typed next is the name.
        scene.server.answer(create_at, {.status = 403});
        scene.frame();
        scene.frame();
        CHECK(ImGui::GetIO().WantTextInput);
        scene.type("Road");
        scene.press(ImGuiKey_Enter);
        CHECK(Scene::dialog() == nullptr);
        CHECK_FALSE(wait_for_note().empty());
        CHECK(scene.server.last_request().find("Road") != std::string::npos);
    }
    SECTION("Escape cancels") {
        scene.type("Road");
        scene.press(ImGuiKey_Escape);
        CHECK(Scene::dialog() == nullptr);
        CHECK(scene.server.requests() == before);
        CHECK(scene.view.song_menu().note().empty());
    }
    SECTION("a long name is cut at a whole character") {
        scene.server.answer(create_at, {.status = 403}); // so the POST stays the last request
        std::string name;
        for (int i = 0; i < 150; ++i) {
            name += "\xC3\xA9";
        }
        scene.type(name.c_str());
        scene.press(ImGuiKey_Enter);
        CHECK(Scene::dialog() == nullptr);
        CHECK_FALSE(wait_for_note().empty());
        const std::string sent = scene.server.last_request();
        CHECK(sent.find(name.substr(0, am::net::kMaxPlaylistNameBytes) + "\"}") !=
              std::string::npos);
    }
    SECTION("signing out closes it") {
        scene.type("Road");
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        scene.frame();
        CHECK(Scene::dialog() == nullptr);
        CHECK(scene.server.requests() == before);
    }
    SECTION("a click beside it doesn't reach what's beneath") {
        const std::size_t open = scene.view.open_playlist();
        for (int y = 40; y < 560; y += 40) {
            scene.click({80.0f, static_cast<float>(y)});
        }
        CHECK(scene.view.open_playlist() == open);
        CHECK_FALSE(scene.view.asked_queue_request());
        CHECK(Scene::dialog() != nullptr);
        CHECK(scene.server.requests() == before);
    }
}

namespace {

using Ids = std::vector<std::uint64_t>;

// A search that finds album 55, "Sampler", and playlist 66, "Road Mix".
struct ItemSearchScene : SearchScene {
    ItemSearchScene() {
        server.answer(
            am::net::catalog_search_request("token", "us", "items", 25, "").url,
            am::test::Answer{
                .body =
                    R"({"results":{"albums":{"data":[{"id":"55","type":"albums","href":"/v1/catalog/us/albums/55","attributes":{"name":"Sampler"}}]},)"
                    R"("playlists":{"data":[{"id":"66","type":"playlists","href":"/v1/catalog/us/playlists/66","attributes":{"name":"Road Mix"}}]}}})"});
    }

    void show_items() {
        open_search();
        type_and_enter("items");
        REQUIRE(wait_until_done());
    }

    // Opens the album's menu; the playlist's row is the next one down.
    [[nodiscard]] ImVec2 open_album_menu() {
        const auto item = scene.open_song_menu(960.0f * 0.6f, 100, 520);
        REQUIRE(item);
        return *item;
    }

    [[nodiscard]] ImVec2 open_playlist_menu(ImVec2 album_item) {
        const int below = static_cast<int>(album_item.y + ImGui::GetFontSize() * 2.0f);
        const auto item = scene.open_song_menu(960.0f * 0.6f, below, 560);
        REQUIRE(item);
        return *item;
    }

    void songs_at(std::string_view kind, std::string_view id, std::string_view body,
                  std::chrono::milliseconds delay = {}) {
        scene.server.answer("/v1/catalog/us/" + std::string{kind} + "/" + std::string{id} +
                                "/tracks?limit=100",
                            {.body = std::string{body}, .delay = delay});
    }

    void wait_for_sent(const Ids& ids) {
        for (int i = 0; i < 500 && scene.view.song_menu().last_sent() != ids; ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(scene.view.song_menu().last_sent() == ids);
    }

    // The daemon's Ok to the append the window sent last.
    void answer_append(am::client::RequestId after = 0) {
        std::optional<am::client::CommandResult> result;
        for (int i = 0;
             i < 400 &&
             !(result && result->command == am::client::Command::AppendQueue && result->id > after);
             ++i) {
            result = scene.link->state().last_result;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(result);
        REQUIRE(result->id > after);
        scene.state.last_result =
            am::client::CommandResult{.id = result->id,
                                      .command = result->command,
                                      .outcome = am::client::CommandOutcome::Ok};
    }
};

} // namespace

TEST_CASE("Add to queue on an album or a playlist in Search adds all its songs (#466)",
          "[library][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    s.songs_at("albums", "55", kTracksP1Json);
    s.songs_at("playlists", "66", kTracksP2Json);
    s.show_items();

    SECTION("the album") {
        s.scene.click(s.open_album_menu());
        s.wait_for_sent({1001, 1002});
        CHECK_FALSE(s.scene.view.asked_queue_request()); // nothing is played
        s.answer_append();
        s.scene.frame();
        CHECK(s.scene.view.song_menu().note() ==
              "Added \xE2\x80\x9CSampler\xE2\x80\x9D to the queue");
    }
    SECTION("the playlist") {
        const ImVec2 album = s.open_album_menu();
        s.scene.click({900.0f, 20.0f}); // closes the album's menu
        s.scene.click(s.open_playlist_menu(album));
        s.wait_for_sent({2001});
        CHECK_FALSE(s.scene.view.asked_queue_request());
    }
}

TEST_CASE("an album's menu doesn't offer Add to playlist (#467)", "[library][add]") {
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    // One that could take a song, so it isn't just grayed out.
    s.scene.server.answer(
        am::net::library_playlists_request("dev", "usr", 100, "").url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"p.1","type":"library-playlists","attributes":{"name":"Mine","canEdit":true}}]})"});
    s.show_items();
    CHECK_FALSE(s.scene.add_to_playlist(960.0f * 0.6f, 100, 520));
    CHECK(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)); // the menu itself is there
}

TEST_CASE("what's added to the queue goes in the order it was picked (#466)", "[library][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    s.songs_at("albums", "55", kTracksP1Json, std::chrono::milliseconds{700});
    s.songs_at("playlists", "66", kTracksP2Json);
    s.show_items();
    const ImVec2 album = s.open_album_menu();
    s.scene.click(album);
    s.scene.click(s.open_playlist_menu(album));
    // The playlist is quick to come, but it was picked second.
    CHECK(s.scene.view.song_menu().last_sent().empty());
    s.wait_for_sent({1001, 1002});
    // And waits for the daemon's answer to the first.
    for (int i = 0; i < 10; ++i) {
        s.scene.frame();
    }
    CHECK(s.scene.view.song_menu().last_sent() == Ids{1001, 1002});
    s.answer_append();
    s.wait_for_sent({2001});
}

TEST_CASE("the menu adds the album it was opened on, whatever comes in under it (#466)",
          "[library][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    s.songs_at("albums", "55", kTracksP1Json);
    s.songs_at("albums", "77", kTracksP2Json);
    s.server.answer(
        am::net::catalog_search_request("token", "us", "other", 25, "").url,
        am::test::Answer{
            .body =
                R"({"results":{"albums":{"data":[{"id":"77","type":"albums","href":"/v1/catalog/us/albums/77","attributes":{"name":"Another"}}]}}})"});
    s.show_items();
    const ImVec2 item = s.open_album_menu();
    s.search.search("other");
    REQUIRE(s.wait_until_done());
    REQUIRE(s.search.state().page->results.albums.front().title == "Another");
    s.scene.click(item);
    s.wait_for_sent({1001, 1002});
}

TEST_CASE("double-clicking an album's Add to queue doesn't play the row under it (#466)",
          "[library][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    s.songs_at("albums", "55", kTracksP1Json);
    s.songs_at("playlists", "66", kTracksP2Json);
    s.show_items();
    s.scene.double_click(s.open_album_menu());
    s.wait_for_sent({1001, 1002});
    CHECK(s.scene.library.state().item_songs.id == 0); // nothing was asked to play
    CHECK_FALSE(s.scene.view.asked_queue_request());
}

TEST_CASE("signing out calls off an album on its way to the queue (#466)", "[library][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    s.songs_at("albums", "55", kTracksP1Json, std::chrono::milliseconds{500});
    s.show_items();
    s.scene.click(s.open_album_menu());
    REQUIRE(s.scene.library.state().queued_songs.status == am::client::FetchStatus::Loading);

    SECTION("with the library shown") {
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.frame();
    }
    SECTION("with another view shown, as the window's loop does it") {
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.library.clear();
        s.scene.view.play_when_ready(s.scene.state, *s.scene.link);
    }
    // Signed in again before the songs would have come.
    s.scene.state.auth = am::common::AuthState::SignedIn;
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    for (int i = 0; i < 10; ++i) {
        s.scene.frame();
    }
    CHECK(s.scene.view.song_menu().last_sent().empty());
    CHECK(s.scene.view.song_menu().note().empty());
}

TEST_CASE("an album added to the queue and one clicked to play don't call each other off (#466)",
          "[library][queue]") {
    using am::client::Command;
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    s.songs_at("albums", "55", kTracksP1Json, std::chrono::milliseconds{700});
    s.songs_at("playlists", "66", kTracksP2Json);
    s.scene.state.has_queue = true;
    s.scene.state.queue_revision = 4;
    s.show_items();
    const ImVec2 album = s.open_album_menu();
    s.scene.click({900.0f, 20.0f});
    const ImVec2 playlist = s.open_playlist_menu(album);
    s.scene.click({900.0f, 20.0f});
    s.scene.click(s.open_album_menu());
    // The playlist's row, a little left of where its menu was opened.
    s.scene.click(
        {playlist.x - ImGui::GetFontSize() * 1.5f, playlist.y - ImGui::GetFontSize() * 1.2f});
    (void)s.scene.wait_for_command(Command::ReplaceQueue);
    for (int i = 0; i < 500 && !s.scene.view.asked_queue_request(); ++i) {
        s.scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(s.scene.view.asked_queue_request());
    s.wait_for_sent({1001, 1002});
    // The playlist that was played stays named once both are answered.
    const am::client::RequestId played = *s.scene.view.asked_queue_request();
    s.scene.state.last_result = am::client::CommandResult{
        .id = played, .command = Command::ReplaceQueue, .outcome = am::client::CommandOutcome::Ok};
    s.scene.state.queue_revision = 5;
    s.scene.frame();
    s.answer_append(played);
    s.scene.state.queue_revision = 6;
    s.scene.frame();
    CHECK(s.scene.view.active_playlist_name() == "Road Mix");
}

TEST_CASE("an album that can't be added says why (#466)", "[library][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;

    SECTION("Apple has no songs to give") {
        s.scene.server.answer("/v1/catalog/us/albums/55/tracks?limit=100", {.status = 404});
        s.show_items();
        s.scene.click(s.open_album_menu());
    }
    SECTION("none of them can be played") {
        s.songs_at("albums", "55",
                   R"({"data":[{"id":"i.up","type":"songs","attributes":{"name":"Upload"}}]})");
        s.show_items();
        s.scene.click(s.open_album_menu());
    }
    SECTION("signed out") {
        s.show_items();
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.click(s.open_album_menu());
        CHECK(s.scene.library.state().queued_songs.id == 0);
    }
    const auto said = [&] {
        const std::string& note = s.scene.view.song_menu().note();
        return !note.empty() && !note.starts_with("Adding");
    };
    for (int i = 0; i < 500 && !said(); ++i) {
        s.scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(said());
    CHECK(s.scene.view.song_menu().note().find("Added") == std::string::npos);
    CHECK(s.scene.view.song_menu().last_sent().empty());
}

TEST_CASE("adding an album keeps naming the playlist that plays (#466)", "[library][queue]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    using am::client::CommandResult;
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    s.songs_at("albums", "55", kTracksP1Json);
    s.scene.state.has_queue = true;
    s.scene.state.queue_revision = 4;
    REQUIRE(s.scene.wait_until_loaded());
    for (int y = 180; y < 380 && !s.scene.view.asked_queue_request(); y += 16) {
        s.scene.double_click({500.0f, static_cast<float>(y)});
    }
    REQUIRE(s.scene.view.asked_queue_request());
    s.scene.state.last_result = CommandResult{.id = *s.scene.view.asked_queue_request(),
                                              .command = Command::ReplaceQueue,
                                              .outcome = CommandOutcome::Ok};
    s.scene.state.queue_revision = 5;
    s.scene.frame();
    REQUIRE(s.scene.view.active_playlist_name() == "Late Night Drive");

    s.show_items();
    REQUIRE(s.scene.view.active_playlist_name() == "Late Night Drive");
    s.scene.click(s.open_album_menu());
    s.wait_for_sent({1001, 1002});
    s.answer_append();
    s.scene.state.queue_revision = 6;
    s.scene.frame();
    CHECK(s.scene.view.active_playlist_name() == "Late Night Drive");
}

TEST_CASE("Add to queue on Home adds a mix, and a station has no menu (#466)",
          "[library][home][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    const std::string_view mix =
        R"({"data":[{"id":"6-a","relationships":{"contents":{"data":[{"id":"pl.a","type":"playlists","href":"/v1/catalog/ca/playlists/pl.a","attributes":{"name":"Sample Mix"}}]}}}]})";
    const std::string_view station =
        R"({"data":[{"id":"6-b","relationships":{"contents":{"data":[{"id":"ra.1","type":"stations","href":"/v1/catalog/ca/stations/ra.1","attributes":{"name":"Radio"}}]}}}]})";
    const bool has_mix = GENERATE(true, false);
    INFO(has_mix);
    scene.server.answer(am::net::recommendations_request("dev", "usr", "").url,
                        am::test::Answer{.body = std::string{has_mix ? mix : station}});
    scene.server.answer("/v1/catalog/ca/playlists/pl.a/tracks?limit=100",
                        {.body = std::string{kTracksP1Json}});
    am::client::HomeView home{scene.library};
    scene.view.set_home(&home);
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.home_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.home_open());
    for (int i = 0; i < 500 && !scene.library.state().home.page; ++i) {
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(scene.library.state().home.page);
    scene.frame();

    const float x = size.x * 0.24f + ImGui::GetFontSize() * 5.0f;
    const auto item = scene.open_song_menu(x, 100, 480);
    REQUIRE(item.has_value() == has_mix);
    if (!item) {
        return;
    }
    scene.click(*item);
    for (int i = 0; i < 500 && scene.view.song_menu().last_sent().empty(); ++i) {
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(scene.view.song_menu().last_sent() == Ids{1001, 1002});
    CHECK(scene.library.state().item_songs.id == 0);
    CHECK_FALSE(scene.view.asked_queue_request());
}

namespace {

// The library with Albums in its side bar, and two albums from the server.
// Clicks down the side bar until Songs is open, and waits for them. Returns where
// it was, or nothing.
std::optional<float> open_songs(Scene& scene) {
    for (int y = 0; y < 400; y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        if (!scene.view.songs_open()) {
            continue;
        }
        for (int i = 0; i < 500; ++i) {
            scene.frame();
            if (scene.library.state().tracks_status == am::client::TracksStatus::Ready) {
                return static_cast<float>(y);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::nullopt;
    }
    return std::nullopt;
}

struct AlbumsScene {
    static constexpr ImVec2 kSize{960.0f, 600.0f};
    static constexpr std::string_view kAlbums = "/v1/me/library/albums?limit=100";
    static constexpr std::string_view kSongs = "/v1/me/library/albums/l.1/tracks?limit=100";

    AlbumsScene() {
        scene.server.answer(
            std::string{kAlbums},
            {.body =
                 R"({"data":[{"id":"l.1","type":"library-albums","href":"/v1/me/library/albums/l.1",)"
                 R"("attributes":{"name":"Overpass","artistName":"The Quiet Hours"}},)"
                 R"({"id":"l.2","type":"library-albums","href":"/v1/me/library/albums/l.2",)"
                 R"("attributes":{}}]})"});
        scene.server.answer(std::string{kSongs}, {.body = std::string{kTracksP1Json}});
        scene.view.set_albums(&albums);
    }

    // Opens Albums from the side bar and waits for the answer.
    void open() {
        REQUIRE(scene.wait_until_loaded());
        for (int y = 0; y < 300 && !scene.view.albums_open(); y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
            scene.screen = Screen::Library;
            side_bar_y = static_cast<float>(y);
        }
        REQUIRE(scene.view.albums_open());
        wait([&] {
            return scene.library.state().albums.status != am::client::FetchStatus::Loading;
        });
    }

    // Clicks down over the first cover until its page is open.
    void open_first() {
        for (int y = 100; y < 480 && albums.open_id().empty(); y += 12) {
            scene.click({kSize.x * 0.24f + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)});
        }
        REQUIRE(albums.open_id() == "l.1");
        wait([&] {
            return scene.library.state().shown_songs.status != am::client::FetchStatus::Loading;
        });
    }

    template <typename F> void wait(const F& done) {
        for (int i = 0; i < 500 && !done(); ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(done());
        scene.frame();
        scene.frame();
    }

    // Clicks over the album's page, from the top, until `done`.
    template <typename F> bool click_page_until(int from_x, int to_x, const F& done) {
        for (int y = 20; y < 480; y += 8) {
            for (int x = from_x; x < to_x; x += 24) {
                scene.click({static_cast<float>(x), static_cast<float>(y)});
                if (done()) {
                    return true;
                }
            }
        }
        return false;
    }

    const Headless imgui{kSize};
    Scene scene;
    am::client::AlbumsView albums{scene.library};
    float side_bar_y = 0.0f;
};

} // namespace

namespace {

using Indexes = std::vector<std::size_t>;

[[nodiscard]] std::string
albums_json(const std::vector<std::pair<std::string_view, std::string_view>>& albums,
            std::string_view next = {}) {
    std::string json = R"({"data":[)";
    for (std::size_t i = 0; i < albums.size(); ++i) {
        const std::string id = "l." + std::to_string(i + 1);
        for (const std::string_view part :
             {std::string_view{i == 0 ? "" : ","}, std::string_view{R"({"id":")"},
              std::string_view{id},
              std::string_view{R"(","type":"library-albums","href":"/v1/me/library/albums/)"},
              std::string_view{id}, std::string_view{R"(","attributes":{"name":")"},
              albums[i].first, std::string_view{R"(","dateAdded":"2026-11-0)"},
              std::string_view{"132"}.substr(i % 3, 1),
              std::string_view{R"(T10:00:00Z","artistName":")"}, albums[i].second,
              std::string_view{R"("}})"}}) {
            json += part;
        }
    }
    json += ']';
    if (!next.empty()) {
        json += R"(,"next":")";
        json += next;
        json += '"';
    }
    json += '}';
    return json;
}

const std::vector<std::pair<std::string_view, std::string_view>> kThreeAlbums{
    {"Zenith", "Abel"}, {"The Meadow", "Cora"}, {"apple", "The Byrds"}};

void chord(Scene& scene, bool shift) {
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiMod_Shift, shift);
    scene.press(ImGuiKey_F);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    scene.frame();
}

// Clicks along a column until a sort menu opens, then picks its `row` of `rows`.
bool pick_sort(Scene& scene, float x, int from_y, int to_y, int row, int rows) {
    for (int y = from_y; y < to_y; y += 6) {
        scene.click({x, static_cast<float>(y)});
        if (Scene::open_popups() == 0) {
            continue;
        }
        scene.frame();
        const ImGuiWindow* list = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
        const float down = (static_cast<float>(row) + 0.5f) / static_cast<float>(rows);
        scene.click({list->Pos.x + 20.0f, list->Pos.y + list->Size.y * down});
        return true;
    }
    return false;
}

// Clicks down over the first cover until a page is open, and says which.
std::string open_first_shown(AlbumsScene& s) {
    for (int y = 100; y < 480 && s.albums.open_id().empty(); y += 12) {
        s.scene.click(
            {AlbumsScene::kSize.x * 0.24f + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)});
    }
    return std::string{s.albums.open_id()};
}

} // namespace

TEST_CASE("the box on Albums narrows them by name and artist, and sorting keeps the right one "
          "under the mouse (#666)",
          "[library][albums][find]") {
    using am::client::ListSort;
    AlbumsScene s;
    s.scene.server.answer(std::string{AlbumsScene::kAlbums}, {.body = albums_json(kThreeAlbums)});
    s.open();
    CHECK(s.albums.shown() == Indexes{0, 1, 2});

    SECTION("typing narrows, and Escape empties it and gives the keyboard back") {
        chord(s.scene, false);
        REQUIRE(ImGui::GetIO().WantTextInput);
        s.scene.type("byrds");
        CHECK(s.albums.shown() == Indexes{2});
        CHECK(open_first_shown(s) == "l.3");
        // Back: the words are still there.
        s.albums.show_all();
        s.scene.frame();
        s.scene.frame();
        CHECK(s.albums.shown() == Indexes{2});
        chord(s.scene, false);
        s.scene.press(ImGuiKey_Escape);
        CHECK(s.albums.shown() == Indexes{0, 1, 2});
        s.scene.press(ImGuiKey_Escape);
        CHECK_FALSE(ImGui::GetIO().WantTextInput);
        CHECK(am::client::player_takes_keys());
    }
    SECTION("no match shows none") {
        chord(s.scene, false);
        s.scene.type("nowhere");
        CHECK(s.albums.shown().empty());
        CHECK(open_first_shown(s).empty());
    }
    SECTION("the newest first, picked in the menu") {
        REQUIRE(pick_sort(s.scene, 540.0f, 50, 200, 1, 3));
        CHECK(s.albums.sort() == ListSort::Added);
        CHECK(s.albums.shown() == Indexes{1, 2, 0});
        CHECK(open_first_shown(s) == "l.2");
    }
    SECTION("by artist") {
        REQUIRE(pick_sort(s.scene, 540.0f, 50, 200, 2, 3));
        CHECK(s.albums.sort() == ListSort::Artist);
        CHECK(s.albums.shown() == Indexes{0, 2, 1});
        CHECK(open_first_shown(s) == "l.1");
    }
    SECTION("a list that comes in while there are words is narrowed too") {
        chord(s.scene, false);
        s.scene.type("me");
        CHECK(s.albums.shown() == Indexes{1});
        constexpr std::string_view kNext = "/v1/me/library/albums?offset=1";
        s.scene.server.answer(std::string{AlbumsScene::kAlbums},
                              {.body = albums_json({{"Zenith", "Abel"}}, kNext)});
        s.scene.server.answer(std::string{kNext} + "&limit=100",
                              {.body = albums_json({{"Home", "Cora"}, {"Meridian", "Dot"}})});
        s.scene.library.refresh_albums();
        s.wait([&] {
            return s.scene.library.state().albums.status == am::client::FetchStatus::Ready;
        });
        REQUIRE(s.scene.library.state().albums.page->albums.size() == 3);
        CHECK(s.albums.shown() == Indexes{1, 2});
    }
    SECTION("signing out empties it") {
        chord(s.scene, false);
        s.scene.type("byrds"); // and it still has the keyboard
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.frame();
        s.scene.state.auth = am::common::AuthState::SignedIn;
        s.wait([&] {
            return s.scene.library.state().albums.status == am::client::FetchStatus::Ready;
        });
        CHECK(s.albums.shown() == Indexes{0, 1, 2});
    }
}

TEST_CASE("the playlists in the side bar can be narrowed and sorted (#666)", "[library][find]") {
    using am::client::ListSort;
    const Headless imgui{{960.0f, 700.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    CHECK(scene.view.playlists_shown() == Indexes{0, 1, 2});
    // The first row listed under the menu.
    const auto click_first_row = [&] {
        for (int y = 0; y < 400 && scene.view.open_playlist() == 0; y += 6) {
            scene.click({80.0f, static_cast<float>(y)});
        }
        return scene.view.open_playlist();
    };

    SECTION("Ctrl+Shift+F, words, a click, and Escape") {
        chord(scene, true);
        REQUIRE(ImGui::GetIO().WantTextInput);
        CHECK_FALSE(scene.view.found()); // not the songs' box
        scene.type("focus");
        CHECK(scene.view.playlists_shown() == Indexes{1});
        CHECK(click_first_row() == 1);
        CHECK(scene.view.playlists_shown() == Indexes{1});
        chord(scene, true);
        scene.press(ImGuiKey_Escape);
        CHECK(scene.view.playlists_shown() == Indexes{0, 1, 2});
        scene.press(ImGuiKey_Escape);
        CHECK(am::client::player_takes_keys());
    }
    SECTION("no match lists none, and the open one stays open") {
        chord(scene, true);
        scene.type("nowhere");
        CHECK(scene.view.playlists_shown().empty());
        CHECK(scene.view.open_playlist() == 0);
    }
    SECTION("signing out empties it") {
        chord(scene, true);
        scene.type("focus");
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        scene.state.auth = am::common::AuthState::SignedIn;
        REQUIRE(scene.wait_until_loaded());
        CHECK(scene.view.playlists_shown() == Indexes{0, 1, 2});
    }
    SECTION("the newest first, picked in the menu") {
        REQUIRE(pick_sort(scene, 80.0f, 0, 400, 1, 2));
        CHECK(scene.view.playlist_sort() == ListSort::Added);
        CHECK(scene.view.playlists_shown() == Indexes{1, 0, 2});
        CHECK(click_first_row() == 1);
    }
}

TEST_CASE("Albums lists the library's, and a click opens one with its songs (#607)",
          "[library][albums]") {
    AlbumsScene s;
    s.open();
    REQUIRE(s.scene.library.state().albums.page);
    CHECK(s.scene.library.state().albums.page->albums.size() == 2);
    CHECK(s.albums.open_id().empty());
    CHECK(s.scene.library.state().shown_songs.id == 0); // nothing fetched until it's opened
    s.open_first();
    CHECK(s.scene.library.state().shown_songs.status == am::client::FetchStatus::Ready);
    CHECK_FALSE(s.scene.view.asked_queue_request()); // opening it plays nothing

    SECTION("All albums goes back") {
        const float left = AlbumsScene::kSize.x * 0.24f + ImGui::GetFontSize() * 2.6f;
        for (int y = 20; y < 120 && !s.albums.open_id().empty(); y += 6) {
            s.scene.click({left, static_cast<float>(y)});
        }
        CHECK(s.albums.open_id().empty());
        CHECK(s.scene.view.albums_open());
    }
    SECTION("so does Albums in the side bar") {
        s.scene.click({80.0f, s.side_bar_y});
        CHECK(s.albums.open_id().empty());
        CHECK(s.scene.view.albums_open());
    }
    SECTION("a playlist closes it") {
        for (int y = 0; y < 400 && s.scene.view.albums_open(); y += 6) {
            s.scene.click({80.0f, static_cast<float>(y)});
            s.scene.screen = Screen::Library;
        }
        CHECK_FALSE(s.scene.view.albums_open());
    }
    SECTION("signing out closes the album") {
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.frame();
        s.scene.state.auth = am::common::AuthState::SignedIn;
        s.scene.frame();
        CHECK(s.albums.open_id().empty());
    }
}

TEST_CASE("a chip goes under the one before it when there's no room beside it (#751)",
          "[library][view]") {
    const Headless imgui{{640.0f, 400.0f}};
    // How far down the second chip is from the first, in a window `width` wide.
    const auto drop = [](float width) {
        ImGui::NewFrame();
        ImGui::SetNextWindowSize({width, 200.0f});
        ImGui::Begin("chips", nullptr, ImGuiWindowFlags_NoSavedSettings);
        am::client::chip("Play###play", true);
        const float first = ImGui::GetItemRectMin().y;
        am::client::chip_beside("Shuffle");
        am::client::chip("Shuffle", false);
        const float down = ImGui::GetItemRectMin().y - first;
        CHECK(ImGui::GetItemRectMax().x <= ImGui::GetWindowPos().x + width);
        ImGui::End();
        ImGui::Render();
        return down;
    };
    CHECK(drop(400.0f) == 0.0f);
    CHECK(drop(110.0f) > 0.0f);
}

TEST_CASE("Shuffle on an album turns shuffle on and plays it (#751)",
          "[library][albums][shuffle]") {
    using am::client::Command;
    AlbumsScene s;
    s.open();
    s.open_first();
    const auto chip = find_chip(s.scene, "Shuffle");
    REQUIRE(chip);
    CHECK_FALSE(s.scene.view.shuffle_shown());
    const am::client::RequestId before = s.scene.link->stop();
    s.scene.click(*chip);
    CHECK(s.scene.view.shuffle_shown());
    CHECK(s.scene.view.asked_queue_request() == before + 2);
    CHECK(s.scene.wait_for_command(Command::ReplaceQueue));

    // While it plays, Shuffle starts it over; shuffle is on by now.
    s.scene.state.shuffle = true;
    s.scene.state.has_queue = true;
    s.scene.state.queue_revision = 5;
    s.scene.state.playback = am::common::PlaybackState::Playing;
    s.scene.state.last_result =
        am::client::CommandResult{.id = before + 2,
                                  .command = Command::ReplaceQueue,
                                  .outcome = am::client::CommandOutcome::Ok};
    s.scene.frame();
    REQUIRE(s.scene.view.active_playlist_id() == "l.1");
    const auto again = find_chip(s.scene, "Shuffle"); // "Playing" is wider than "Play"
    REQUIRE(again);
    const am::client::RequestId stopped = s.scene.link->stop();
    s.scene.click(*again);
    CHECK(s.scene.view.asked_queue_request() == stopped + 1);
}

TEST_CASE("an album plays from Play and from a double-clicked song (#607)", "[library][albums]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    AlbumsScene s;
    s.scene.state.has_queue = true;
    s.scene.state.queue_revision = 4;
    s.open();
    s.open_first();
    const float em = ImGui::GetFontSize();
    const auto from_pane = [em](float ems) {
        return static_cast<int>(AlbumsScene::kSize.x * 0.24f + em * ems);
    };

    SECTION("Play") {
        // Right of the cover, left of where the songs' lengths are.
        REQUIRE(s.click_page_until(from_pane(12.0f), from_pane(19.0f),
                                   [&] { return s.scene.view.asked_queue_request().has_value(); }));
        const auto answer = s.scene.wait_for_command(Command::ReplaceQueue);
        REQUIRE(answer);
        s.scene.state.last_result = am::client::CommandResult{
            .id = answer->id, .command = Command::ReplaceQueue, .outcome = CommandOutcome::Ok};
        s.scene.state.queue_revision = 5;
        s.scene.frame();
        CHECK(s.scene.view.active_playlist_id() == "l.1");
        CHECK(s.scene.view.active_playlist_name() == "Overpass");
        s.scene.frame(); // it says Playing now
        s.scene.state.playback = am::common::PlaybackState::Paused;
        s.scene.frame();
    }
    SECTION("a song") {
        for (int y = 200; y < 460 && !s.scene.view.asked_queue_request(); y += 12) {
            s.scene.double_click({AlbumsScene::kSize.x - em * 14.0f, static_cast<float>(y)});
        }
        REQUIRE(s.scene.view.asked_queue_request());
        // A daemon that says no is worded on the page.
        const auto asked = *s.scene.view.asked_queue_request();
        s.scene.state.last_result = am::client::CommandResult{
            .id = asked, .command = Command::ReplaceQueue, .outcome = CommandOutcome::Failed};
        s.scene.frame();
        s.scene.frame();
        CHECK(s.scene.view.active_playlist_id().empty());
    }
}

namespace {

// The last item in the menu that's open: Show songs, on an album or a playlist.
ImVec2 last_in_menu() {
    const ImGuiWindow* menu = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
    const float em = ImGui::GetFontSize();
    return {menu->Pos.x + em * 1.5f, menu->Pos.y + menu->Size.y - em * 1.2f};
}

} // namespace

TEST_CASE("Show songs in Search opens an album's or a playlist's page (#638)",
          "[library][albums]") {
    using am::client::Command;
    using am::client::FetchStatus;
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    am::client::AlbumsView albums{s.scene.library};
    s.scene.view.set_albums(&albums);
    s.songs_at("albums", "55", kTracksP1Json);
    s.songs_at("playlists", "66", kTracksP2Json);
    s.show_items();
    const auto wait = [&](const auto& done) {
        for (int i = 0; i < 500 && !done(); ++i) {
            s.scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(done());
        s.scene.frame();
        s.scene.frame();
    };
    const auto songs_here = [&] {
        return s.scene.library.state().shown_songs.status == FetchStatus::Ready;
    };
    const ImVec2 album = s.open_album_menu();

    SECTION("the playlist") {
        s.scene.click({900.0f, 20.0f}); // closes the album's menu
        (void)s.open_playlist_menu(album);
        s.scene.click(last_in_menu());
        wait(songs_here);
        CHECK(albums.open_id() == "66");
        CHECK(s.scene.library.state().shown_songs.songs->tracks.size() == 1);
    }
    SECTION("the album") {
        s.scene.click(last_in_menu());
        CHECK(s.scene.view.item_page_open());
        CHECK(albums.open_id() == "55");
        CHECK(s.scene.view.search_open()); // still where the side bar says it is
        CHECK_FALSE(s.scene.view.albums_open());
        wait(songs_here);
        // Nothing plays or is added by it.
        CHECK_FALSE(s.scene.view.asked_queue_request());
        CHECK(s.scene.view.song_menu().last_sent().empty());

        // A song on it plays the album from there.
        for (int y = 200; y < 460 && !s.scene.view.asked_queue_request(); y += 12) {
            s.scene.double_click({760.0f, static_cast<float>(y)});
        }
        CHECK(s.scene.view.asked_queue_request());

        SECTION("and Back goes to the search") {
            const float left = 960.0f * 0.24f + ImGui::GetFontSize() * 2.6f;
            for (int y = 20; y < 120 && s.scene.view.item_page_open(); y += 6) {
                s.scene.click({left, static_cast<float>(y)});
            }
            CHECK_FALSE(s.scene.view.item_page_open());
            CHECK(s.scene.view.search_open());
            CHECK(s.search.state().term == "items");
            s.scene.frame();
            CHECK(s.scene.view.take_scrolled());
            CHECK_FALSE(s.scene.view.take_scrolled());
        }
        SECTION("and so does Search in the side bar") {
            for (int y = 0; y < 200 && s.scene.view.item_page_open(); y += 6) {
                s.scene.click({80.0f, static_cast<float>(y)});
                s.scene.screen = Screen::Library;
            }
            CHECK_FALSE(s.scene.view.item_page_open());
        }
        SECTION("and signing out closes it") {
            s.scene.state.auth = am::common::AuthState::SignedOut;
            s.scene.frame();
            CHECK_FALSE(s.scene.view.item_page_open());
            s.scene.state.auth = am::common::AuthState::SignedIn;
            s.scene.frame();
            CHECK_FALSE(s.scene.view.item_page_open());
        }
    }
    SECTION("signed out it only says to sign in") {
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.frame();
        s.scene.click(last_in_menu());
        CHECK_FALSE(s.scene.view.item_page_open());
        CHECK(s.scene.view.song_menu().note() ==
              "Sign in to see the songs of albums and playlists");
    }
}

TEST_CASE("albums that can't be shown say why and can be tried again (#607)", "[library][albums]") {
    using am::client::FetchStatus;
    AlbumsScene s;
    const float left = AlbumsScene::kSize.x * 0.24f + ImGui::GetFontSize() * 2.6f;

    SECTION("the list") {
        s.scene.server.answer(std::string{AlbumsScene::kAlbums}, {.status = 429});
        s.open();
        CHECK(s.scene.library.state().albums.status == FetchStatus::Failed);
        s.scene.server.answer(std::string{AlbumsScene::kAlbums}, {.body = R"({"data":[]})"});
        for (int y = 40; y < 260 && s.scene.library.state().albums.status == FetchStatus::Failed;
             y += 6) {
            s.scene.click({left, static_cast<float>(y)});
        }
        s.wait([&] { return s.scene.library.state().albums.status == FetchStatus::Ready; });
        CHECK(s.scene.library.state().albums.page->albums.empty());
    }
    SECTION("an album's songs") {
        s.scene.server.answer(std::string{AlbumsScene::kSongs}, {.status = 404});
        s.open();
        s.open_first();
        CHECK(s.scene.library.state().shown_songs.status == FetchStatus::Failed);
        const std::uint64_t first = s.scene.library.state().shown_songs.id;
        s.scene.server.answer(std::string{AlbumsScene::kSongs}, {.body = R"({"data":[]})"});
        for (int y = 200; y < 470 && s.scene.library.state().shown_songs.id == first; y += 6) {
            s.scene.click({left, static_cast<float>(y)});
        }
        s.wait([&] { return s.scene.library.state().shown_songs.status == FetchStatus::Ready; });
        CHECK(s.albums.open_id() == "l.1");
    }
}

TEST_CASE("a big library of albums only lays out the covers on screen (#607)",
          "[library][albums]") {
    AlbumsScene s;
    std::string many = R"({"data":[)";
    for (int i = 0; i < 1000; ++i) {
        many += (i == 0 ? "" : ",") + std::string{R"({"id":"l.)"} + std::to_string(i + 1) +
                R"(","type":"library-albums","href":"/v1/me/library/albums/l.)" +
                std::to_string(i + 1) + R"(","attributes":{"name":"Album"}})";
    }
    s.scene.server.answer(std::string{AlbumsScene::kAlbums}, {.body = many + "]}"});
    s.open();
    REQUIRE(s.scene.library.state().albums.page);
    CHECK(s.scene.library.state().albums.page->albums.size() == 1000);
    CHECK(ImGui::GetDrawData()->TotalVtxCount < 20'000);

    // Scrolled down, then an album and back: the covers are where they were.
    const auto scroll = [] {
        for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
            if (std::string_view{window->Name}.contains("##playlist")) {
                return window->Scroll.y;
            }
        }
        return -1.0f;
    };
    ImGui::GetIO().AddMousePosEvent(AlbumsScene::kSize.x * 0.5f, 300.0f);
    ImGui::GetIO().AddMouseWheelEvent(0.0f, -20.0f);
    for (int i = 0; i < 30; ++i) {
        s.scene.frame();
    }
    const float before = scroll();
    REQUIRE(before > 300.0f);
    for (int y = 100; y < 480 && s.albums.open_id().empty(); y += 12) {
        s.scene.click(
            {AlbumsScene::kSize.x * 0.24f + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)});
    }
    REQUIRE_FALSE(s.albums.open_id().empty());
    s.scene.frame();
    CHECK(scroll() < 1.0f);
    CHECK_FALSE(s.albums.take_scrolled());
    s.scene.click({80.0f, s.side_bar_y});
    CHECK(s.albums.take_scrolled()); // the window draws one more for it
    CHECK_FALSE(s.albums.take_scrolled());
    s.scene.frame();
    s.scene.frame();
    CHECK(scroll() == before);
}

TEST_CASE("a double-click's second click doesn't count on the page the first put there (#607)",
          "[library][albums]") {
    AlbumsScene s;
    std::string many = R"({"data":[)";
    for (int i = 0; i < 200; ++i) {
        many +=
            (i == 0 ? "" : ",") +
            std::string{R"({"id":"l.1","type":"library-albums","href":"/v1/me/library/albums/l.1",)"
                        R"("attributes":{"name":"Album"}})"};
    }
    s.scene.server.answer(std::string{AlbumsScene::kAlbums}, {.body = many + "]}"});
    s.open();
    ImGui::GetIO().AddMousePosEvent(AlbumsScene::kSize.x * 0.5f, 300.0f);
    ImGui::GetIO().AddMouseWheelEvent(0.0f, -20.0f);
    const auto settle = [&] {
        for (int i = 0; i < 60; ++i) {
            s.scene.frame(); // longer than a double-click's time
        }
    };
    settle();
    s.open_first();

    // Where All albums is, which a cover is under once it's been clicked.
    ImVec2 chip{AlbumsScene::kSize.x * 0.24f + ImGui::GetFontSize() * 2.6f, 0.0f};
    for (int y = 20; y < 120 && !s.albums.open_id().empty(); y += 6) {
        settle();
        chip.y = static_cast<float>(y);
        s.scene.click(chip);
    }
    REQUIRE(s.albums.open_id().empty());
    settle();

    s.scene.double_click(chip); // a cover, then All albums under the mouse
    CHECK(s.albums.open_id() == "l.1");
    settle();
    s.scene.double_click(chip); // All albums, then a cover
    CHECK(s.albums.open_id().empty());
    settle();
    s.scene.click(chip); // the next click is one again
    CHECK(s.albums.open_id() == "l.1");
    s.wait([&] {
        return s.scene.library.state().shown_songs.status == am::client::FetchStatus::Ready;
    });
    settle();
    s.scene.click(chip);
    CHECK(s.albums.open_id().empty());
}

TEST_CASE("the player bar's volume mutes and follows the wheel (#612)", "[library][view]") {
    const ImVec2 size{1024.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    scene.frame();
    // How many requests `act` makes: their ids only go up.
    const auto sends = [&](const auto& act) {
        const am::client::RequestId before = scene.link->stop();
        act();
        return scene.link->stop() - before - 1;
    };
    CHECK(sends([&] { scene.frame(); }) == 0);
    CHECK(sends([&] {
              scene.keys.mute = true;
              scene.frame();
          }) == 1);
    CHECK(scene.link->mute_or_unmute(0) == 40); // it remembered the volume

    // Along the player bar, from the right: the wheel only counts over the
    // volume.
    const float em = ImGui::GetFontSize();
    const float y = size.y - em * 2.8f;
    float left = 0.0f;
    int over = 0;
    for (int column = 1020; column > 512; column -= 4) {
        const auto x = static_cast<float>(column);
        ImGui::GetIO().AddMousePosEvent(x, y);
        scene.frame();
        const auto sent = sends([&] {
            ImGui::GetIO().AddMouseWheelEvent(0.0f, 1.0f);
            scene.frame();
            scene.frame();
        });
        CHECK(sent <= 1);
        if (sent == 1) {
            left = x;
            ++over;
        }
    }
    REQUIRE(over > 0);
    CHECK(static_cast<float>(over) * 4.0f <= scene.view.volume_width() + 8.0f);

    // Parts of a step, from a touchpad, add up.
    ImGui::GetIO().AddMousePosEvent(left + 8.0f, y);
    scene.frame();
    CHECK(sends([&] {
              for (int i = 0; i < 5; ++i) {
                  ImGui::GetIO().AddMouseWheelEvent(0.0f, 0.25f);
                  scene.frame();
              }
          }) == 1);

    // "VOL" is just left of it.
    CHECK(scene.link->mute_or_unmute(77) == 0);
    scene.state.volume_percent = 30;
    CHECK(sends([&] { scene.click({left - em * 2.0f, y}); }) == 1);
    CHECK(scene.link->mute_or_unmute(0) == 30);
    scene.state.volume_percent = 0;
    CHECK(sends([&] { scene.click({left - em * 2.0f, y}); }) == 1);

    // Turned down to 0 by hand after that, the loud volume from before the mute
    // is forgotten.
    CHECK(scene.link->mute_or_unmute(90) == 0);
    (void)scene.link->set_volume(0);
    CHECK(scene.link->mute_or_unmute(0) == 90);
    (void)scene.link->set_volume(90);
    (void)scene.link->set_volume(10);
    (void)scene.link->set_volume(0);
    CHECK(scene.link->mute_or_unmute(0) == 25);
}

TEST_CASE("Settings offers the text sizes, and a click picks one (#683)", "[library][settings]") {
    const ImVec2 size{960.0f, 900.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::SettingsView settings{
        am::client::kThemes[0].id, "1.2.3", {}, am::client::TextSize::Large};
    CHECK(settings.text_size() == am::client::TextSize::Large);
    scene.view.set_settings(&settings);
    REQUIRE(scene.wait_until_loaded());
    for (int y = 0; y < 300 && !scene.view.settings_open(); y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        scene.screen = Screen::Library;
    }
    REQUIRE(scene.view.settings_open());

    std::set<am::client::TextSize> picked;
    for (int y = 150; y < 600 && picked.size() < am::client::kTextSizes.size(); y += 8) {
        for (int x = 0; x < 400; x += 24) {
            scene.click({size.x * 0.24f + static_cast<float>(x), static_cast<float>(y)});
            picked.insert(settings.text_size());
        }
    }
    CHECK(picked.size() == am::client::kTextSizes.size());
}

TEST_CASE("the largest text fits the smallest window (#683)", "[library][view]") {
    const Headless imgui{{640.0f, 400.0f}};
    ImGui::GetStyle().FontSizeBase = am::client::kBodySize;
    ImGui::GetStyle().FontScaleDpi = am::client::text_factor(am::client::TextSize::Larger);
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const float em = ImGui::GetStyle().FontSizeBase * ImGui::GetStyle().FontScaleDpi;

    // Shuffle's left edge is shuffle's, not the title's.
    const float shuffle_left = 320.0f - em * (1.05f + 0.9f + 0.75f + 0.75f * 3.0f + 0.6f);
    scene.click({shuffle_left + 3.0f, 400.0f - em * (0.5f + 4.6f * 0.6f)});
    CHECK(scene.screen == Screen::Library);

    // Now playing draws its column smaller, and leaves the size as it was.
    am::client::NowPlayingView now{"test", nullptr};
    ImGui::NewFrame();
    now.draw(scene.fonts, scene.state, scene.telemetry, *scene.link, {}, scene.screen, "Mix");
    CHECK(ImGui::GetFontSize() == std::round(em));
    ImGui::Render();
    CHECK(ImGui::GetStyle().FontScaleMain == 1.0f);
}

TEST_CASE("the player bar's mini player button asks for it once (#672)", "[library][view]") {
    for (const ImVec2 size : {ImVec2{1024.0f, 600.0f}, ImVec2{640.0f, 400.0f}}) {
        const Headless imgui{size};
        Scene scene;
        am::client::QueueView queue{&scene.library};
        scene.view.set_queue(&queue);
        REQUIRE(scene.wait_until_loaded());
        scene.frame();
        CHECK_FALSE(scene.view.take_mini_request());
        const ImGuiID button = ImGui::FindWindowByName("library")->GetID("##mini player toggle");
        std::optional<ImVec2> at;
        for (int up = 4; !at && up < 120; up += 8) {
            for (int in = 4; !at && in < static_cast<int>(size.x) / 2; in += 8) {
                const ImVec2 mouse{size.x - static_cast<float>(in),
                                   size.y - static_cast<float>(up)};
                ImGui::GetIO().AddMousePosEvent(mouse.x, mouse.y);
                scene.frame();
                if (ImGui::GetCurrentContext()->HoveredIdPreviousFrame == button) {
                    at = mouse;
                }
            }
        }
        REQUIRE(at.has_value());
        scene.click(*at);
        CHECK(scene.view.take_mini_request());
        CHECK_FALSE(scene.view.take_mini_request());
        CHECK(scene.screen == Screen::Library);
    }
}

namespace {

// Clicks a row of the open menu, under Add to queue and Play next: Add to library
// is 2, Favorite 3.
void pick_row(Scene& scene, int row) {
    const ImGuiWindow* menu = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
    REQUIRE(menu != nullptr);
    const float em = ImGui::GetFontSize();
    scene.click(
        {menu->Pos.x + em * 1.5f, menu->Pos.y + em * (1.2f + 1.6f * static_cast<float>(row))});
}

[[nodiscard]] float open_menu_height() {
    return ImGui::GetCurrentContext()->OpenPopupStack.back().Window->Size.y;
}

std::string wait_for_saved_note(Scene& scene) {
    for (int i = 0; i < 500 && scene.view.song_menu().note().empty(); ++i) {
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return scene.view.song_menu().note();
}

} // namespace

TEST_CASE("Add to library and Favorite on a song send it once and say how it went (#674)",
          "[library][save]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const int before = scene.server.requests();
    const std::string add = "/v1/me/library?ids[songs]=1001";
    const std::string favorite = "/v1/me/favorites?ids[songs]=1001";
    int row = 3; // Favorite
    std::string path;
    std::string said;

    SECTION("added to the library") {
        row = 2;
        path = add;
        scene.server.answer(path, {.status = 202});
        said = "Added \xE2\x80\x9CSodium Lights\xE2\x80\x9D to your library";
    }
    SECTION("made a favorite") {
        path = favorite;
        scene.server.answer(path, {.status = 202});
        said = "\xE2\x80\x9CSodium Lights\xE2\x80\x9D is a favorite now";
    }
    SECTION("not added") {
        row = 2;
        path = add;
        scene.server.answer(path, {.status = 429});
        said = "Didn't add \xE2\x80\x9CSodium Lights\xE2\x80\x9D to your library: "
               "too many requests (429), wait a moment";
    }
    SECTION("not made a favorite") {
        path = favorite;
        scene.server.answer(path, {.status = 403});
        said = "Didn't make \xE2\x80\x9CSodium Lights\xE2\x80\x9D a favorite: "
               "Apple didn't allow it (403)";
    }
    SECTION("no clear answer") {
        path = favorite;
        scene.server.answer(path, {.hang_up = true});
        said = "No clear answer from Apple. Look in your favorites for "
               "\xE2\x80\x9CSodium Lights\xE2\x80\x9D before trying again";
    }
    REQUIRE(scene.open_song_menu(500.0f, 200, 420));
    pick_row(scene, row);
    CHECK(wait_for_saved_note(scene) == said);
    CHECK(scene.server.requests() == before + 1);
    CHECK(scene.server.last_request().starts_with("POST " + path + " HTTP/1.1\r\n"));
    CHECK_FALSE(scene.view.asked_queue_request());
}

TEST_CASE("a song menu's entries turn gray while they can't be used", "[library][save]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    scene.server.answer("/v1/me/favorites?ids[songs]=1001",
                        {.status = 202, .delay = std::chrono::seconds{2}});
    const auto alphas = [] {
        std::set<ImU32> seen;
        const ImGuiWindow* menu = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
        for (const ImDrawVert& vertex : menu->DrawList->VtxBuffer) {
            seen.insert(vertex.col >> IM_COL32_A_SHIFT);
        }
        return seen;
    };
    const auto gray = static_cast<ImU32>(std::lround(ImGui::GetStyle().DisabledAlpha * 255.0f));

    REQUIRE(scene.open_song_menu(500.0f, 200, 420));
    CHECK_FALSE(alphas().contains(gray));
    pick_row(scene, 3); // Favorite
    REQUIRE(scene.library.state().add.status == am::client::SongAddStatus::Adding);
    REQUIRE(scene.open_song_menu(500.0f, 200, 420));
    CHECK(alphas().contains(gray));
}

TEST_CASE("an album and a playlist from the catalog can be saved (#674)", "[library][save]") {
    const Headless imgui{{960.0f, 600.0f}};
    ItemSearchScene s;
    s.server.answer(
        am::net::catalog_search_request("token", "us", "items", 25, "").url,
        am::test::Answer{
            .body =
                R"({"results":{"albums":{"data":[{"id":"55","type":"albums","href":"/v1/catalog/us/albums/55","attributes":{"name":"Sampler"}}]},)"
                R"("playlists":{"data":[{"id":"pl.66","type":"playlists","href":"/v1/catalog/us/playlists/pl.66","attributes":{"name":"Road Mix"}}]}}})"});
    s.show_items();
    const ImVec2 album = s.open_album_menu();

    SECTION("the album") {
        s.scene.server.answer("/v1/me/library?ids[albums]=55", {.status = 202});
        pick_row(s.scene, 2);
        CHECK(wait_for_saved_note(s.scene) ==
              "Added \xE2\x80\x9CSampler\xE2\x80\x9D to your library");
    }
    SECTION("the playlist") {
        s.scene.server.answer("/v1/me/favorites?ids[playlists]=pl.66", {.status = 202});
        s.scene.click({900.0f, 20.0f}); // closes the album's menu
        (void)s.open_playlist_menu(album);
        pick_row(s.scene, 3);
        CHECK(wait_for_saved_note(s.scene) == "\xE2\x80\x9CRoad Mix\xE2\x80\x9D is a favorite now");
    }
}

TEST_CASE("an album's and a playlist's link is their page at Apple, if they have one (#722)",
          "[library][view]") {
    using am::client::item_link;
    CHECK(item_link("/v1/catalog/us/albums/55") == "https://music.apple.com/album/55");
    CHECK(item_link("/v1/catalog/ca/playlists/pl.66") == "https://music.apple.com/playlist/pl.66");
    CHECK(item_link("/v1/catalog/ca/playlists/pl.pm-20e9f373").empty()); // one user's mix
    CHECK(item_link("/v1/me/library/albums/l.5").empty());
    CHECK(item_link("/v1/me/library/playlists/p.5").empty());
    CHECK(item_link("").empty());
}

TEST_CASE("Copy link on an album copies its page at Apple and says so (#722)", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    // Not the real clipboard.
    static std::string copied;
    copied.clear();
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        copied = text;
    };
    ItemSearchScene s;
    s.show_items();
    (void)s.open_album_menu();
    pick_row(s.scene, 4); // after Favorite
    CHECK(copied == "https://music.apple.com/album/55");
    CHECK(Scene::open_popups() == 0);
    CHECK(s.scene.view.song_menu().note() == "Copied the link to \xE2\x80\x9CSampler\xE2\x80\x9D");
    CHECK_FALSE(s.scene.view.asked_queue_request());
    CHECK_FALSE(s.scene.view.item_page_open());
}

TEST_CASE("what can't be saved has no entries for it (#674)", "[library][save]") {
    const Headless imgui{{960.0f, 600.0f}};

    SECTION("an album that's in the library already") {
        ItemSearchScene s;
        s.server.answer(
            am::net::catalog_search_request("token", "us", "items", 25, "").url,
            am::test::Answer{
                .body =
                    R"({"results":{"albums":{"data":[{"id":"55","type":"albums","href":"/v1/catalog/us/albums/55","attributes":{"name":"Sampler"}},)"
                    R"({"id":"l.5","type":"library-albums","href":"/v1/me/library/albums/l.5","attributes":{"name":"Mine"}}]}}})"});
        s.show_items();
        const ImVec2 catalog = s.open_album_menu();
        const float in_catalog = open_menu_height();
        s.scene.click({900.0f, 20.0f});
        (void)s.open_playlist_menu(catalog); // the row under it: the library's album
        // Two entries fewer.
        CHECK(open_menu_height() < in_catalog - ImGui::GetFontSize() * 2.0f);
    }
    SECTION("signed out, a song's menu is as it was") {
        SearchScene s;
        s.open_search();
        s.type_and_enter("hallway");
        REQUIRE(s.wait_until_done());
        REQUIRE(s.scene.open_song_menu(960.0f * 0.6f, 100, 520));
        const float signed_in = open_menu_height();
        s.scene.click({900.0f, 20.0f});
        s.scene.state.auth = am::common::AuthState::SignedOut;
        REQUIRE(s.scene.open_song_menu(960.0f * 0.6f, 100, 520));
        CHECK(open_menu_height() < signed_in - ImGui::GetFontSize() * 2.0f);
    }
}

namespace {

// A search that finds artist 5, whose page is up to each test, and enough songs
// under them to scroll.
struct ArtistScene : SearchScene {
    static constexpr ImVec2 kSize{960.0f, 600.0f};
    static constexpr float kPaneLeft = kSize.x * 0.24f;

    ArtistScene() {
        std::string body =
            R"({"results":{"artists":{"data":[{"id":"5","type":"artists","attributes":{"name":"Tessellate"}}]},"songs":{"data":[)";
        for (int i = 0; i < 25; ++i) {
            body += i == 0 ? "" : ",";
            body += R"({"id":")";
            body += std::to_string(3001 + i);
            body += R"(","type":"songs","attributes":{"name":"Found"}})";
        }
        server.answer(am::net::catalog_search_request("token", "us", "tess", 25, "").url,
                      {.body = body + "]}}}"});
        scene.state.has_queue = true;
        scene.state.queue_revision = 4;
    }

    void artist_is(std::string_view rest, std::chrono::milliseconds delay = {}) {
        server.answer(am::net::catalog_artist_request("token", "us", 5, "").url,
                      {.body = R"({"data":[{"id":"5","type":"artists","attributes":)"
                               R"({"name":"Tessellate"})" +
                               std::string{rest} + "}]}",
                       .delay = delay});
    }

    static constexpr std::string_view kSongs =
        R"(,"views":{"top-songs":{"data":[)"
        R"({"id":"2001","type":"songs","attributes":{"name":"Grid Paper"}},)"
        R"({"id":"2002","type":"songs","attributes":{"name":"Hexagon"}},)"
        R"({"id":"2003","type":"songs","attributes":{"name":"Tile"}}]}})";
    static constexpr std::string_view kAlbums =
        R"(,"relationships":{"albums":{"data":[{"id":"55","type":"albums",)"
        R"("href":"/v1/catalog/us/albums/55","attributes":{"name":"Graph"}}]}})";

    void find_artist() {
        open_search();
        type_and_enter("tess");
        REQUIRE(wait_until_done());
    }

    // Longer than a double-click's time.
    void settle() {
        for (int i = 0; i < 60; ++i) {
            scene.frame();
        }
    }

    // Clicks down over the artist's tile until their page is open.
    void click_artist() {
        for (int y = 130; y < 480 && !search_view.artist_open(); y += 12) {
            tile = {kPaneLeft + ImGui::GetFontSize() * 5.0f, static_cast<float>(y)};
            scene.click(tile);
        }
        REQUIRE(search_view.artist_open());
        CHECK_FALSE(search_view.asked_for()); // no song under it was clicked
    }

    void open_artist() {
        find_artist();
        click_artist();
        wait_for_artist();
        settle();
    }

    void wait_for_artist() {
        for (int i = 0; i < 500 && search.artist().status == am::client::SearchStatus::Searching;
             ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(search.artist().status != am::client::SearchStatus::Searching);
        scene.frame();
        scene.frame();
    }

    void click_back() {
        for (int y = 20; y < 120 && search_view.artist_open(); y += 6) {
            settle();
            scene.click({kPaneLeft + ImGui::GetFontSize() * 2.6f, static_cast<float>(y)});
        }
        CHECK_FALSE(search_view.artist_open());
    }

    // Clicks down the page at `x` until `done`.
    template <typename F> void click_page(float x, int from_y, const F& done) {
        for (int y = from_y; y < 500 && !done(); y += 8) {
            settle();
            scene.click({x, static_cast<float>(y)});
        }
        REQUIRE(done());
    }

    // The middle pane, which the results and the artist's page scroll in.
    [[nodiscard]] static float scroll() {
        for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
            if (std::string_view{window->Name}.contains("##playlist")) {
                return window->Scroll.y;
            }
        }
        return -1.0f;
    }

    const Headless imgui{kSize};
    ImVec2 tile{};
};

} // namespace

TEST_CASE("an artist in Search opens their page, and Back returns to the results (#665)",
          "[library][search][artist]") {
    ArtistScene s;
    s.artist_is(std::string{ArtistScene::kSongs} + std::string{ArtistScene::kAlbums});
    s.find_artist();
    ImGui::GetIO().AddMousePosEvent(600.0f, 300.0f);
    s.scene.frame();
    ImGui::GetIO().AddMouseWheelEvent(0.0f, -1.0f);
    s.settle();
    const float scrolled = ArtistScene::scroll();
    REQUIRE(scrolled > 0.0f);
    s.click_artist();
    s.wait_for_artist();
    REQUIRE(s.search.artist().page);
    CHECK(s.search.artist().id == 5);
    CHECK(ArtistScene::scroll() == 0.0f);
    CHECK_FALSE(s.search_view.take_scrolled());
    CHECK_FALSE(s.scene.view.asked_queue_request()); // opening it plays nothing

    SECTION("Back to Search, where it was scrolled to") {
        s.click_back();
        s.scene.frame();
        CHECK(s.search_view.take_scrolled()); // the window draws one more frame for it
        CHECK_FALSE(s.search_view.take_scrolled());
        s.scene.frame();
        CHECK(ArtistScene::scroll() == scrolled);
        CHECK(s.scene.view.search_open());
        CHECK(s.search.state().searches == 1); // the results are still there
    }
    SECTION("Search in the side bar goes back too") {
        for (int y = 0; y < 300 && s.search_view.artist_open(); y += 6) {
            s.scene.click({80.0f, static_cast<float>(y)});
            s.scene.screen = Screen::Library;
        }
        CHECK_FALSE(s.search_view.artist_open());
        CHECK(s.scene.view.search_open());
    }
    SECTION("signing out leaves it open: it needs no Apple ID") {
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.frame();
        s.scene.frame();
        CHECK(s.search_view.artist_open());
    }
}

namespace {

// Picks Go to artist or Go to album, the two entries over Copy link, in the menu of
// the open playlist's first song.
void go_to(ArtistScene& s, am::net::SongParent parent) {
    REQUIRE(s.scene.open_song_menu(500.0f, 200, 420));
    const ImGuiWindow* menu = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
    const float em = ImGui::GetFontSize();
    const float up = parent == am::net::SongParent::Album ? 1.6f : 3.2f;
    s.scene.click({menu->Pos.x + em * 1.5f, menu->Pos.y + menu->Size.y - em * (1.2f + up)});
    REQUIRE(Scene::open_popups() == 0);
}

template <typename F> [[nodiscard]] bool frames_until(ArtistScene& s, const F& done) {
    for (int i = 0; i < 300; ++i) {
        if (done()) {
            return true;
        }
        s.scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

std::string parent_url(am::net::SongParent parent) {
    return am::net::catalog_song_parent_request("token", "us", 1001, parent, "").url;
}

} // namespace

TEST_CASE("Go to artist in a song's menu opens the artist's page (#726)",
          "[library][search][artist]") {
    using am::net::SongParent;
    ArtistScene s;
    s.artist_is(ArtistScene::kAlbums);
    REQUIRE(s.scene.wait_until_loaded());
    const std::string artist =
        R"({"data":[{"id":"5","type":"artists","attributes":{"name":"Tessellate"}}]})";

    SECTION("from a playlist") {
        s.server.answer(parent_url(SongParent::Artist), {.body = artist});
        go_to(s, SongParent::Artist);
        CHECK(s.scene.view.song_menu().note() ==
              "Looking for the artist of \xE2\x80\x9CSodium Lights\xE2\x80\x9D\xE2\x80\xA6");
        REQUIRE(frames_until(s, [&] { return s.search_view.artist_open(); }));
        CHECK(s.scene.view.take_scrolled()); // the window draws one more frame for it
        CHECK(s.scene.view.search_open());
        CHECK(s.scene.view.song_menu().note().empty());
        s.wait_for_artist();
        CHECK(s.search.artist().id == 5);
        CHECK(s.search.artist().page);
        CHECK_FALSE(s.scene.view.asked_queue_request()); // it plays nothing
    }
    SECTION("from an artist's page, Back still returns to where the results were") {
        s.artist_is(ArtistScene::kSongs);
        for (const std::uint64_t song : {2001U, 2002U, 2003U}) { // whichever is clicked
            const auto request =
                am::net::catalog_song_parent_request("token", "us", song, SongParent::Artist, "");
            s.server.answer(request.url, {.body = artist});
        }
        s.find_artist();
        ImGui::GetIO().AddMousePosEvent(600.0f, 300.0f);
        s.scene.frame();
        ImGui::GetIO().AddMouseWheelEvent(0.0f, -1.0f);
        s.settle();
        const float scrolled = ArtistScene::scroll();
        REQUIRE(scrolled > 0.0f);
        s.click_artist();
        s.wait_for_artist();
        s.settle();
        go_to(s, SongParent::Artist);
        REQUIRE(frames_until(s, [&] { return s.scene.view.take_scrolled(); }));
        s.wait_for_artist();
        s.click_back();
        s.scene.frame();
        s.scene.frame();
        CHECK(ArtistScene::scroll() == scrolled);
    }
    SECTION("not once another part of the window was opened") {
        s.server.answer(parent_url(SongParent::Artist),
                        {.body = artist, .delay = std::chrono::milliseconds{300}});
        go_to(s, SongParent::Artist);
        s.settle();
        s.open_search();
        CHECK(s.scene.view.song_menu().note().empty());
        std::this_thread::sleep_for(std::chrono::milliseconds{500});
        s.settle();
        CHECK_FALSE(s.search_view.artist_open());
    }
    SECTION("not when it's found in the frame another part is opened in") {
        s.open_search(); // finds where Search is in the side bar
        const ImVec2 search_at = ImGui::GetIO().MousePos;
        const auto on_playlist = [&] {
            return !s.scene.view.search_open() && !s.scene.view.songs_open();
        };
        for (int down = 0; down < 300 && !on_playlist(); down += 6) {
            s.settle();
            s.scene.click({search_at.x, search_at.y + static_cast<float>(down)});
        }
        REQUIRE(on_playlist());
        s.settle();
        s.server.answer(parent_url(SongParent::Artist),
                        {.body = artist, .delay = std::chrono::milliseconds{300}});
        go_to(s, SongParent::Artist);
        s.scene.frame();
        ImGui::GetIO().AddMousePosEvent(search_at.x, search_at.y);
        s.scene.frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        s.scene.frame();
        REQUIRE_FALSE(s.scene.view.search_open());
        REQUIRE_FALSE(s.search_view.artist_open());
        std::this_thread::sleep_for(std::chrono::milliseconds{600});
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        s.scene.frame();
        CHECK(s.scene.view.search_open());
        s.settle();
        CHECK_FALSE(s.search_view.artist_open());
    }
    SECTION("not once Back was clicked") {
        s.artist_is(ArtistScene::kSongs);
        for (const std::uint64_t song : {2001U, 2002U, 2003U}) {
            const auto request =
                am::net::catalog_song_parent_request("token", "us", song, SongParent::Artist, "");
            s.server.answer(request.url, {.body = artist, .delay = std::chrono::milliseconds{800}});
        }
        s.open_artist();
        go_to(s, SongParent::Artist);
        s.click_back();
        CHECK(s.scene.view.song_menu().note().empty());
        std::this_thread::sleep_for(std::chrono::milliseconds{1000});
        s.settle();
        CHECK_FALSE(s.search_view.artist_open());
    }
    SECTION("Apple doesn't say") {
        go_to(s, SongParent::Artist); // the server answers 404
        REQUIRE(frames_until(s, [&] {
            return s.scene.view.song_menu().note().starts_with("Couldn't find the artist of ");
        }));
        CHECK(s.scene.view.song_menu().note().ends_with("Apple answered HTTP 404"));
        CHECK_FALSE(s.scene.view.search_open());
    }
}

TEST_CASE("Go to album in a song's menu opens the album (#726)", "[library][search][album]") {
    using am::net::SongParent;
    ArtistScene s;
    am::client::AlbumsView albums{s.scene.library};
    s.scene.view.set_albums(&albums);
    REQUIRE(s.scene.wait_until_loaded());
    s.server.answer(parent_url(SongParent::Album),
                    {.body = R"({"data":[{"id":"55","type":"albums",)"
                             R"("href":"/v1/catalog/us/albums/55",)"
                             R"("attributes":{"name":"Graph"}}]})"});

    SECTION("over the playlist it was picked in") {
        s.scene.server.answer("/v1/catalog/us/albums/55/tracks?limit=100",
                              {.body = R"({"data":[{"id":"2001","type":"songs",)"
                                       R"("attributes":{"name":"Grid Paper"}}]})"});
        go_to(s, SongParent::Album);
        REQUIRE(frames_until(s, [&] { return s.scene.view.item_page_open(); }));
        CHECK(albums.open_id() == "55");
        CHECK_FALSE(s.scene.view.search_open());
        CHECK(s.scene.view.song_menu().note().empty());
        // Back returns to that playlist, not to the albums.
        for (int y = 20; y < 120 && s.scene.view.item_page_open(); y += 6) {
            s.settle();
            s.scene.click(
                {ArtistScene::kPaneLeft + ImGui::GetFontSize() * 2.6f, static_cast<float>(y)});
        }
        CHECK_FALSE(s.scene.view.item_page_open());
        CHECK_FALSE(s.scene.view.albums_open());
    }
    SECTION("not once Albums was clicked on another album's page") {
        const auto click_down = [&](const auto& done) {
            for (int y = 20; y < 320 && !done(); y += 6) {
                s.settle();
                s.scene.click({80.0f, static_cast<float>(y)});
            }
        };
        click_down([&] { return s.scene.view.albums_open(); });
        REQUIRE(s.scene.view.albums_open());
        const ImVec2 albums_at = ImGui::GetIO().MousePos;
        s.server.answer(parent_url(SongParent::Album),
                        {.body = R"({"data":[{"id":"55","type":"albums",)"
                                 R"("href":"/v1/catalog/us/albums/55",)"
                                 R"("attributes":{"name":"Graph"}}]})",
                         .delay = std::chrono::milliseconds{300}});
        s.scene.server.answer("/v1/catalog/us/albums/44/tracks?limit=100",
                              {.body = R"({"data":[{"id":"1001","type":"songs",)"
                                       R"("attributes":{"name":"Sodium Lights"}}]})"});
        albums.show({.id = "44",
                     .name = "Paper",
                     .by = "",
                     .href = "/v1/catalog/us/albums/44",
                     .artwork_url = ""},
                    "All albums");
        REQUIRE(albums.page_open());
        REQUIRE(frames_until(s, [&] { return s.scene.open_song_menu(500.0f, 200, 420); }));
        s.scene.press(ImGuiKey_Escape);
        go_to(s, SongParent::Album);
        s.scene.frame();
        CHECK_FALSE(s.scene.view.song_menu().note().empty());
        s.scene.click(albums_at);
        CHECK_FALSE(albums.page_open());
        CHECK(s.scene.view.song_menu().note().empty());
        std::this_thread::sleep_for(std::chrono::milliseconds{600});
        s.settle();
        CHECK_FALSE(albums.page_open());
    }
    SECTION("not once signed out") {
        s.server.answer(parent_url(SongParent::Album),
                        {.body = R"({"data":[{"id":"55","type":"albums",)"
                                 R"("href":"/v1/catalog/us/albums/55",)"
                                 R"("attributes":{"name":"Graph"}}]})",
                         .delay = std::chrono::milliseconds{300}});
        go_to(s, SongParent::Album);
        s.scene.frame();
        CHECK_FALSE(s.scene.view.song_menu().note().empty());
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.frame();
        CHECK(s.scene.view.song_menu().note().empty());
        std::this_thread::sleep_for(std::chrono::milliseconds{600});
        s.settle();
        CHECK(albums.open_id().empty());
        CHECK_FALSE(s.scene.view.item_page_open());
    }
    SECTION("Apple doesn't say") {
        s.server.answer(parent_url(SongParent::Album), {.status = 404, .body = ""});
        go_to(s, SongParent::Album);
        REQUIRE(frames_until(s, [&] {
            return s.scene.view.song_menu().note().starts_with("Couldn't find the album of ");
        }));
        CHECK_FALSE(s.scene.view.item_page_open());
    }
    SECTION("signed out, it says to sign in") {
        s.find_artist();
        s.scene.state.auth = am::common::AuthState::SignedOut;
        s.scene.frame();
        go_to(s, SongParent::Album);
        CHECK(s.scene.view.song_menu().note() ==
              "Sign in to see the songs of albums and playlists");
        CHECK_FALSE(s.scene.view.item_page_open());
    }
}

TEST_CASE("a click on an artist's song plays their top songs from there (#665)",
          "[library][search][artist]") {
    using am::client::Command;
    using am::client::CommandOutcome;
    ArtistScene s;
    s.artist_is(ArtistScene::kSongs);
    s.open_artist();
    s.click_page(ArtistScene::kSize.x * 0.6f, 100,
                 [&] { return s.scene.view.asked_queue_request().has_value(); });
    const auto asked = *s.scene.view.asked_queue_request();
    const auto answer = s.scene.wait_for_command(Command::ReplaceQueue);
    REQUIRE(answer);
    CHECK_FALSE(s.search_view.asked_for()); // the list, not the one song

    SECTION("named after the artist") {
        s.scene.state.last_result = am::client::CommandResult{
            .id = asked, .command = Command::ReplaceQueue, .outcome = CommandOutcome::Ok};
        s.scene.state.queue_revision = 5;
        s.scene.frame();
        CHECK(s.scene.view.active_playlist_name() == "Tessellate");
        CHECK(s.search_view.artist_open());
    }
    SECTION("a daemon that says no is worded on the page") {
        s.scene.state.last_result = am::client::CommandResult{
            .id = asked, .command = Command::ReplaceQueue, .outcome = CommandOutcome::Failed};
        s.scene.frame();
        s.scene.frame();
        CHECK(s.scene.view.active_playlist_name().empty());
        CHECK(s.search_view.asked_id() == "5"); // what the page's line is matched by
    }
    SECTION("a double-click asks once") {
        s.settle();
        s.scene.double_click(ImGui::GetIO().MousePos);
        CHECK(*s.scene.view.asked_queue_request() == asked + 1);
    }
}

TEST_CASE("the song clicked is the one the artist's queue starts at (#665)",
          "[library][search][artist]") {
    ArtistScene s;
    s.artist_is(ArtistScene::kSongs);
    s.open_artist();
    // Drawn without the library view, which would take the play itself.
    std::optional<am::client::ItemPlayer::Play> play;
    am::client::SongMenu menu{s.scene.library};
    const auto frame = [&] {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0.0f, 0.0f});
        ImGui::SetNextWindowSize(ArtistScene::kSize);
        ImGui::Begin("artist alone", nullptr, ImGuiWindowFlags_NoDecoration);
        s.search_view.draw(s.scene.fonts, s.scene.state, *s.scene.link, menu);
        ImGui::End();
        ImGui::Render();
        if (auto taken = s.search_view.take_artist_play()) {
            play = std::move(taken);
        }
    };
    std::set<std::size_t> starts;
    for (int y = 60; y < 400; y += 12) {
        for (int i = 0; i < 60; ++i) {
            frame();
        }
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(ArtistScene::kSize.x * 0.5f, static_cast<float>(y));
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
        if (play) {
            CHECK(play->id == "5");
            CHECK(play->name == "Tessellate");
            REQUIRE(play->queue.items.size() == 3);
            CHECK(play->queue.items[1].catalog_id == 2002);
            starts.insert(play->queue.start_index);
            play.reset();
        }
    }
    CHECK(starts == std::set<std::size_t>{0, 1, 2});
}

TEST_CASE("an artist's album plays as one in Search does (#665)", "[library][search][artist]") {
    ArtistScene s;
    s.artist_is(ArtistScene::kAlbums);
    s.scene.server.answer("/v1/catalog/us/albums/55/tracks?limit=100",
                          {.body = std::string{kTracksP1Json}});
    s.open_artist();
    const float x = ArtistScene::kPaneLeft + ImGui::GetFontSize() * 5.0f;

    SECTION("signed in") {
        s.click_page(x, 120, [&] { return s.scene.library.state().item_songs.id != 0; });
        for (int i = 0; i < 500 && !s.scene.view.asked_queue_request(); ++i) {
            s.scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(s.scene.view.asked_queue_request());
        CHECK(s.search_view.asked_id() == "55");
        CHECK(s.search_view.artist_open());
    }
    SECTION("its menu adds it to the queue") {
        const auto item = s.scene.open_song_menu(x, 120, 480);
        REQUIRE(item);
        s.scene.click(*item);
        for (int i = 0; i < 500 && s.scene.view.song_menu().last_sent().empty(); ++i) {
            s.scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(s.scene.view.song_menu().last_sent() == Ids{1001, 1002});
    }
    SECTION("signed out, nothing is asked for") {
        s.scene.state.auth = am::common::AuthState::SignedOut;
        for (int y = 120; y < 480; y += 16) {
            s.settle();
            s.scene.click({x, static_cast<float>(y)});
        }
        CHECK(s.scene.library.state().item_songs.id == 0);
        const auto item = s.scene.open_song_menu(x, 120, 480);
        REQUIRE(item);
        s.scene.click(*item);
        CHECK(s.scene.view.song_menu().note() == "Sign in to add whole albums and playlists");
    }
}

TEST_CASE("an artist's page draws while it loads, when it fails and with nothing on it (#665)",
          "[library][search][artist]") {
    ArtistScene s;
    SECTION("nothing on it") {
        s.artist_is("");
        s.open_artist();
        CHECK(s.search.artist().status == am::client::SearchStatus::Done);
    }
    SECTION("a slow one that's left before it's there") {
        s.artist_is(ArtistScene::kSongs, std::chrono::milliseconds{300});
        s.find_artist();
        s.click_artist();
        CHECK(s.search.artist().status == am::client::SearchStatus::Searching);
        s.click_back();
        s.wait_for_artist();
        CHECK_FALSE(s.search_view.artist_open()); // the answer doesn't bring it back
    }
    SECTION("a failed one can be tried again") {
        s.open_artist(); // the server answers 404
        REQUIRE(s.search.artist().status == am::client::SearchStatus::Failed);
        s.artist_is(ArtistScene::kSongs);
        s.click_page(ArtistScene::kPaneLeft + ImGui::GetFontSize() * 4.0f, 110,
                     [&] { return s.search.artist().status != am::client::SearchStatus::Failed; });
        s.wait_for_artist();
        CHECK(s.search.artist().status == am::client::SearchStatus::Done);
    }
}

TEST_CASE("a double-click on an artist only opens their page (#665)", "[library][search][artist]") {
    ArtistScene s;
    s.artist_is(std::string{ArtistScene::kSongs} + std::string{ArtistScene::kAlbums});
    s.open_artist(); // so the page is there at once the next time
    s.click_back();
    s.settle();
    s.scene.double_click(s.tile);
    s.wait_for_artist();
    CHECK(s.search_view.artist_open());
    CHECK_FALSE(s.scene.view.asked_queue_request());
    CHECK(s.scene.library.state().item_songs.id == 0);
}

TEST_CASE("the library opens on the remembered screen and fetches only its data (#684)",
          "[library][view]") {
    using am::client::LibraryScreen;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    am::client::AlbumsView albums{scene.library};
    scene.view.set_albums(&albums);
    scene.view.open_screen(LibraryScreen::Albums);
    CHECK(scene.view.albums_open());
    CHECK(scene.view.screen_to_remember() == LibraryScreen::Albums);

    // The playlists are still listed in the side bar, without their songs.
    for (int i = 0;
         i < 500 && (scene.library.state().status != am::client::LibraryStatus::Ready ||
                     scene.library.state().albums.status == am::client::FetchStatus::Loading);
         ++i) {
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    scene.frame();
    REQUIRE(scene.library.state().status == am::client::LibraryStatus::Ready);
    CHECK(scene.library.state().tracks_status == am::client::TracksStatus::Idle);
    CHECK(scene.library.state().open_playlist_id.empty());
}

TEST_CASE("a screen there's no view for leaves the playlists (#684)", "[library][view]") {
    using am::client::LibraryScreen;
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    for (const LibraryScreen gone :
         {LibraryScreen::Home, LibraryScreen::Search, LibraryScreen::Albums}) {
        scene.view.open_screen(gone);
        CHECK(scene.view.screen_to_remember() == LibraryScreen::Playlists);
    }
    REQUIRE(scene.wait_until_loaded());
    CHECK(scene.library.state().tracks_status == am::client::TracksStatus::Ready);
}

namespace {

// Presses `key` with Ctrl, and `other` if there's one, and draws until it's done.
void press_with_ctrl(Scene& scene, ImGuiKey key, ImGuiKey other = ImGuiKey_None) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    if (other != ImGuiKey_None) {
        io.AddKeyEvent(other, true);
    }
    io.AddKeyEvent(key, true);
    scene.frame();
    io.AddKeyEvent(key, false);
    if (other != ImGuiKey_None) {
        io.AddKeyEvent(other, false);
    }
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    scene.frame();
    scene.frame();
}

} // namespace

TEST_CASE("Ctrl+1 to Ctrl+5 open the side bar's screens (#723)", "[library][view]") {
    const Headless imgui{{960.0f, 600.0f}};
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    SearchScene s;
    Scene& scene = s.scene;
    am::client::HomeView home{scene.library};
    am::client::AlbumsView albums{scene.library};
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    scene.view.set_home(&home);
    scene.view.set_albums(&albums);
    scene.view.set_settings(&settings);
    REQUIRE(scene.wait_until_loaded());
    const auto ctrl = [&](ImGuiKey key) { press_with_ctrl(scene, key); };

    SECTION("each opens its own") {
        ctrl(ImGuiKey_1);
        CHECK(scene.view.home_open());
        CHECK(am::client::player_takes_keys());
        ctrl(ImGuiKey_3);
        CHECK(scene.view.albums_open());
        CHECK_FALSE(scene.view.home_open());
        ctrl(ImGuiKey_5);
        CHECK(scene.view.settings_open());
        CHECK_FALSE(scene.view.albums_open());
        ctrl(ImGuiKey_4);
        CHECK(scene.view.songs_open());
        CHECK_FALSE(scene.view.settings_open());
        CHECK(am::client::player_takes_keys());
    }
    SECTION("Search takes the keyboard, and gives it back") {
        ctrl(ImGuiKey_2);
        CHECK(scene.view.search_open());
        CHECK(io.WantTextInput);
        scene.press(ImGuiKey_Escape);
        CHECK_FALSE(io.WantTextInput);
        CHECK(am::client::player_takes_keys());
        ctrl(ImGuiKey_2); // open already
        CHECK(io.WantTextInput);
        // From the box, too.
        ctrl(ImGuiKey_3);
        CHECK(scene.view.albums_open());
        CHECK_FALSE(io.WantTextInput);
        CHECK(am::client::player_takes_keys());
    }
    SECTION("signed out there are no songs to open") {
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        ctrl(ImGuiKey_4);
        CHECK_FALSE(scene.view.songs_open());
        ctrl(ImGuiKey_5);
        CHECK(scene.view.settings_open());
    }
    SECTION("the player only makes way for one that can be opened") {
        // What Ctrl+`key` says to the window while Now playing is up.
        const auto pressed = [&](ImGuiKey key) {
            io.AddKeyEvent(ImGuiMod_Ctrl, true);
            io.AddKeyEvent(key, true);
            ImGui::NewFrame();
            const auto section = scene.view.section_pressed(scene.state);
            ImGui::Render();
            io.AddKeyEvent(key, false);
            io.AddKeyEvent(ImGuiMod_Ctrl, false);
            scene.frame();
            scene.frame();
            return section;
        };
        CHECK(pressed(ImGuiKey_4) == am::client::Section::Songs);
        scene.state.auth = am::common::AuthState::SignedOut;
        CHECK_FALSE(pressed(ImGuiKey_4));
        CHECK(pressed(ImGuiKey_1) == am::client::Section::Home);
        scene.state.has_auth = false; // not known yet
        CHECK_FALSE(pressed(ImGuiKey_4));
    }
    SECTION("not while a slider is held") {
        const PlayerBarLayout bar{{960.0f, 600.0f}};
        io.AddMousePosEvent(bar.seek_left + bar.seek_width * 0.5f, bar.seek_y);
        scene.frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        scene.frame();
        REQUIRE(ImGui::IsAnyItemActive());
        ctrl(ImGuiKey_5);
        CHECK_FALSE(scene.view.settings_open());
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        scene.frame();
        scene.frame();
        ctrl(ImGuiKey_5);
        CHECK(scene.view.settings_open());
    }
    SECTION("not with Shift or Alt too") {
        for (const ImGuiKey other : {ImGuiMod_Shift, ImGuiMod_Alt}) {
            press_with_ctrl(scene, ImGuiKey_1, other);
            CHECK_FALSE(scene.view.home_open());
        }
    }
    SECTION("not under a menu") {
        REQUIRE(scene.open_song_menu(500.0f, 200, 420));
        ctrl(ImGuiKey_5);
        CHECK_FALSE(scene.view.settings_open());
    }
    SECTION("without Ctrl they do nothing") {
        scene.press(ImGuiKey_5);
        CHECK_FALSE(scene.view.settings_open());
    }
}

TEST_CASE("Ctrl+2 goes back to Search from the pages opened over it (#723)", "[library][view]") {
    SECTION("an artist's") {
        ArtistScene s;
        s.artist_is(ArtistScene::kSongs);
        s.open_artist();
        press_with_ctrl(s.scene, ImGuiKey_2);
        CHECK_FALSE(s.search_view.artist_open());
        CHECK(s.scene.view.search_open());
        CHECK(ImGui::GetIO().WantTextInput);
    }
    SECTION("an album's") {
        const Headless imgui{{960.0f, 600.0f}};
        ItemSearchScene s;
        am::client::AlbumsView albums{s.scene.library};
        s.scene.view.set_albums(&albums);
        s.songs_at("albums", "55", kTracksP1Json);
        s.show_items();
        (void)s.open_album_menu();
        s.scene.click(last_in_menu());
        REQUIRE(s.scene.view.item_page_open());
        press_with_ctrl(s.scene, ImGuiKey_2);
        CHECK_FALSE(s.scene.view.item_page_open());
        CHECK(s.scene.view.search_open());
        CHECK(ImGui::GetIO().WantTextInput);
    }
}

TEST_CASE("the screen to remember follows the side bar, but not to Settings (#684)",
          "[library][view]") {
    using am::client::LibraryScreen;
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    am::client::SettingsView settings{am::client::kThemes[0].id, "1.2.3"};
    s.scene.view.set_settings(&settings);
    CHECK(s.scene.view.screen_to_remember() == LibraryScreen::Playlists);
    s.open_search();
    CHECK(s.scene.view.screen_to_remember() == LibraryScreen::Search);
    int settings_y = 0;
    for (; settings_y < 300 && !s.scene.view.settings_open(); settings_y += 6) {
        s.scene.click({80.0f, static_cast<float>(settings_y)});
    }
    REQUIRE(s.scene.view.settings_open());
    // Again from Search: the clicks may have opened what's above Settings.
    s.open_search();
    s.scene.click({80.0f, static_cast<float>(settings_y - 6)});
    REQUIRE(s.scene.view.settings_open());
    CHECK(s.scene.view.screen_to_remember() == LibraryScreen::Search);
    // A playlist, below Settings.
    for (int y = settings_y + 30; y < 400 && s.scene.view.settings_open(); y += 6) {
        s.scene.click({80.0f, static_cast<float>(y)});
        s.scene.screen = Screen::Library;
    }
    REQUIRE_FALSE(s.scene.view.settings_open());
    CHECK(s.scene.view.screen_to_remember() == LibraryScreen::Playlists);
}

TEST_CASE("Songs in the side bar shows all the library's songs and plays them (#679)") {
    const Headless imgui{{960.0f, 600.0f}};
    constexpr std::string_view kSongsPath = "/v1/me/library/songs?limit=100";
    SECTION("next to the playlists") {
        Scene scene;
        scene.server.answer(std::string{kSongsPath}, {.body = std::string{kTracksP2Json}});
        REQUIRE(scene.wait_until_loaded());
        CHECK_FALSE(scene.view.songs_open());
        const auto y = open_songs(scene);
        REQUIRE(y);
        const am::client::LibraryState lib = scene.library.state();
        REQUIRE(lib.tracks_status == am::client::TracksStatus::Ready);
        REQUIRE(lib.tracks->tracks.size() == 1);
        CHECK(lib.tracks->tracks[0].title == "Grid Paper");
        for (int row = 200; !scene.view.asked_queue_request() && row < 480; row += 8) {
            scene.double_click({500.0f, static_cast<float>(row)});
        }
        CHECK(scene.view.asked_queue_request());
        CHECK(scene.view.picked_song() == 0);

        // The first playlist, which was open before, and a song isn't picked in it.
        for (int at = static_cast<int>(*y); scene.view.songs_open() && at < 400; at += 6) {
            scene.click({80.0f, static_cast<float>(at)});
        }
        CHECK_FALSE(scene.view.songs_open());
        CHECK(scene.view.open_playlist() == 0);
        CHECK_FALSE(scene.view.picked_song());
        REQUIRE(scene.wait_until_loaded());
        CHECK(scene.library.state().tracks->playlist_id == "p.1");

        // Signed out, nothing of the account stays open.
        scene.click({80.0f, *y});
        REQUIRE(scene.view.songs_open());
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        CHECK_FALSE(scene.view.songs_open());
    }
    SECTION("in a library without playlists") {
        Scene scene{nullptr, false};
        scene.server.answer(am::net::library_playlists_request("dev", "usr", 100, "").url,
                            am::test::Answer{.body = R"({"data":[]})"});
        scene.server.answer(std::string{kSongsPath}, {.body = std::string{kTracksP1Json}});
        REQUIRE(scene.wait_until_loaded());
        const auto y = open_songs(scene);
        REQUIRE(y);
        REQUIRE(scene.library.state().tracks);
        CHECK(scene.library.state().tracks->tracks.size() == 2);
        scene.frame();
        CHECK(scene.view.songs_open());
        for (int at = static_cast<int>(*y); scene.view.songs_open() && at < 400; at += 6) {
            scene.click({80.0f, static_cast<float>(at)}); // down to Your Library
        }
        CHECK_FALSE(scene.view.songs_open());
        scene.frame();
    }
}

namespace {

// The last `added` of the queue's rows are autoplay's.
void add_by_autoplay(am::client::DaemonState& state, std::size_t added) {
    auto list = *state.queue_list;
    for (std::size_t i = list.items.size() - added; i < list.items.size(); ++i) {
        list.items[i].added_by = am::common::AddedBy::Autoplay;
    }
    state.queue_list = std::make_shared<const am::common::QueueList>(std::move(list));
}

ImVec2 autoplay_button_at(Scene& scene) {
    scene.frame();
    const ImGuiWindow* panel = queue_panel().ParentWindow; // its rows scroll inside it
    REQUIRE(panel != nullptr);
    const float em = ImGui::GetFontSize();
    return {panel->Pos.x + panel->Size.x - em * (1.2f + 1.05f), panel->Pos.y + em * (0.8f + 1.05f)};
}

} // namespace

TEST_CASE("the queue panel's autoplay button turns autoplay on and off (#469)",
          "[library][view][autoplay]") {
    using am::client::Command;
    using am::common::AutoplayState;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 3, 1, 2);
    scene.state.autoplay = AutoplayState::Off;
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());
    const ImVec2 button = autoplay_button_at(scene);
    const am::client::RequestId before = scene.link->stop();

    SECTION("it stays in place when a long queue scrolls") {
        set_queue_state(scene.state, 200, 150, 2);
        scene.frame();
        scene.frame();
        CHECK(queue_panel().Scroll.y > 0.0f);
        scene.click(button);
        CHECK(scene.view.autoplay_shown());
    }
    SECTION("a click asks, and it's lit until the daemon refuses") {
        scene.click(button);
        CHECK(scene.view.autoplay_shown());
        auto answer = scene.wait_for_command(Command::SetAutoplay);
        REQUIRE(answer);
        CHECK(answer->id == before + 1);
        scene.state.last_result = answer; // no daemon: NotConnected
        scene.frame();
        CHECK_FALSE(scene.view.autoplay_shown());
    }
    SECTION("turned on elsewhere, a click asks for off") {
        scene.state.autoplay = AutoplayState::On;
        scene.frame();
        CHECK(scene.view.autoplay_shown());
        scene.click(button);
        CHECK_FALSE(scene.view.autoplay_shown());
        CHECK(scene.link->stop() == before + 2);
    }
    SECTION("signed out it isn't lit, and a click does nothing") {
        scene.state.autoplay = AutoplayState::On;
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.click(button);
        CHECK_FALSE(scene.view.autoplay_shown());
        CHECK(scene.link->stop() == before + 1);
    }
    SECTION("an older daemon is never asked") {
        scene.state.autoplay = AutoplayState::Unsupported;
        scene.click(button);
        CHECK(scene.link->stop() == before + 1);
    }
}

TEST_CASE("the queue panel's Save makes a playlist of its songs (#725)", "[library][view][queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 3, 1, 2);
    scene.state.autoplay = am::common::AutoplayState::Off;
    auto list = std::make_shared<am::common::QueueList>(*scene.state.queue_list);
    list->items[1] = {.catalog_id = 0, .source = am::common::TrackSource::Tone, .reserved = {}};
    scene.state.queue_list = list;
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());
    scene.frame();
    const std::string create_at = "/v1/me/library/playlists";
    const int before = scene.server.requests();
    // Left of Clear, which is left of autoplay.
    const ImVec2 autoplay = autoplay_button_at(scene);
    const ImVec2 save{autoplay.x - ImGui::GetFontSize() * 7.8f, autoplay.y};

    SECTION("in the queue's order, without what isn't a song") {
        scene.server.answer(create_at, {.status = 403});
        scene.click(save);
        scene.frame();
        scene.frame();
        REQUIRE(Scene::dialog() != nullptr);
        CHECK(scene.server.requests() == before);
        scene.type("Tonight");
        scene.press(ImGuiKey_Enter);
        CHECK(Scene::dialog() == nullptr);
        for (int i = 0; i < 500 && scene.view.song_menu().note().empty(); ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(scene.view.song_menu().note() ==
              "Didn't make \xE2\x80\x9CTonight\xE2\x80\x9D: Apple didn't allow it (403)");
        CHECK(scene.server.requests() == before + 1);
        CHECK(scene.server.last_request().ends_with(
            R"({"attributes":{"name":"Tonight"},"relationships":{"tracks":{"data":[)"
            R"({"id":"1001","type":"songs"},{"id":"1003","type":"songs"}]}}})"));
        CHECK_FALSE(scene.view.last_queue_edit()); // the queue stays as it is
    }
    SECTION("a song Apple no longer has is left out, and it says so") {
        scene.server.answer("/v1/me/storefront",
                            {.body = R"({"data":[{"id":"us","type":"storefronts"}]})"});
        constexpr std::array<std::uint64_t, 2> kSongs{1001, 1003};
        scene.server.answer(
            am::net::catalog_songs_request("dev", "us", kSongs, "").url,
            {.body = R"({"data":[{"id":"1003","type":"songs","attributes":{"name":"A",)"
                     R"("artistName":"B","albumName":"C","durationInMillis":120000}}]})"});
        scene.server.answer(create_at, {.status = 201});
        scene.library.load_storefront();
        for (int i = 0; i < 500 && scene.library.state().storefront.empty(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        scene.click(save);
        scene.frame();
        scene.frame();
        REQUIRE(Scene::dialog() != nullptr);
        scene.type("Tonight");
        scene.press(ImGuiKey_Enter);
        for (int i = 0; i < 500 && scene.view.song_menu().note().empty(); ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(scene.view.song_menu().note() ==
              "Made \xE2\x80\x9CTonight\xE2\x80\x9D, without 1 song that Apple Music no longer "
              "has. It can take a moment to show");
    }
    SECTION("with no answer about the last songs, it says at least how many are left out") {
        constexpr std::size_t kAsked = am::net::kMaxSongIdsPerRequest;
        set_queue_state(scene.state, kAsked + 2, 1, 3);
        scene.frame();
        std::vector<std::uint64_t> songs;
        for (const am::common::QueueItem& item : scene.state.queue_list->items) {
            songs.push_back(item.catalog_id);
        }
        REQUIRE(songs.size() == kAsked + 2);
        const std::span<const std::uint64_t> all{songs};
        scene.server.answer("/v1/me/storefront",
                            {.body = R"({"data":[{"id":"us","type":"storefronts"}]})"});
        scene.server.answer(
            am::net::catalog_songs_request("dev", "us", all.first(kAsked), "").url,
            {.body = R"({"data":[{"id":")" + std::to_string(songs.front()) + R"("}]})"});
        scene.server.answer(am::net::catalog_songs_request("dev", "us", all.last(2), "").url,
                            {.status = 500});
        scene.server.answer(create_at, {.status = 201});
        scene.library.load_storefront();
        for (int i = 0; i < 500 && scene.library.state().storefront.empty(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        scene.click(save);
        scene.frame();
        scene.frame();
        REQUIRE(Scene::dialog() != nullptr);
        scene.type("Tonight");
        scene.press(ImGuiKey_Enter);
        for (int i = 0; i < 500 && scene.view.song_menu().note().empty(); ++i) {
            scene.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(scene.view.song_menu().note() ==
              "Made \xE2\x80\x9CTonight\xE2\x80\x9D, without at least " +
                  std::to_string(kAsked - 1) +
                  " songs that Apple Music no longer has. It can take a moment to show");
    }
    SECTION("Escape makes nothing") {
        scene.click(save);
        scene.frame();
        scene.frame();
        REQUIRE(Scene::dialog() != nullptr);
        scene.press(ImGuiKey_Escape);
        CHECK(Scene::dialog() == nullptr);
        CHECK(scene.server.requests() == before);
    }
    SECTION("another one began while the name was typed: it says so") {
        scene.server.answer(create_at, {.status = 403, .delay = std::chrono::milliseconds(700)});
        scene.click(save);
        scene.frame();
        scene.frame();
        REQUIRE(Scene::dialog() != nullptr);
        scene.type("Tonight");
        constexpr std::array<std::uint64_t, 1> kOne{1001};
        REQUIRE(scene.library.create_playlist("Other", kOne) != 0);
        scene.press(ImGuiKey_Enter);
        CHECK(Scene::dialog() == nullptr);
        CHECK(scene.view.song_menu().note() ==
              "Didn't make \xE2\x80\x9CTonight\xE2\x80\x9D: something else is still being added. "
              "Try again in a moment");
    }
    SECTION("grey while another is being made") {
        scene.server.answer(create_at, {.status = 403, .delay = std::chrono::milliseconds(700)});
        constexpr std::array<std::uint64_t, 1> kOne{1001};
        REQUIRE(scene.library.create_playlist("Other", kOne) != 0);
        scene.click(save);
        scene.frame();
        scene.frame();
        REQUIRE(scene.library.state().add.status == am::client::SongAddStatus::Adding);
        CHECK(Scene::dialog() == nullptr);
        REQUIRE(scene.library.wait_for_add(std::chrono::seconds(5)));
        scene.click(save);
        scene.frame();
        scene.frame();
        CHECK(Scene::dialog() != nullptr);
    }
    SECTION("signing out takes the dialog away") {
        scene.click(save);
        scene.frame();
        scene.frame();
        REQUIRE(Scene::dialog() != nullptr);
        scene.type("Tonight");
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.frame();
        scene.frame();
        CHECK(Scene::dialog() == nullptr);
        scene.state.auth = am::common::AuthState::SignedIn;
        scene.frame();
        scene.press(ImGuiKey_Enter);
        CHECK(Scene::dialog() == nullptr);
        // Signing in loads the library again, so counting requests won't do.
        CHECK(scene.library.state().add.status == am::client::SongAddStatus::None);
    }
    SECTION("in a narrow panel it goes before Clear does") {
        int with_save = 0;
        int without_save = 0;
        int with_neither = 0;
        for (int percent = 100; percent <= 450; percent += 10) {
            INFO(percent);
            ImGui::GetStyle().FontScaleDpi = static_cast<float>(percent) * 0.01f;
            scene.frame();
            scene.frame();
            const float em = ImGui::GetStyle().FontSizeBase * ImGui::GetStyle().FontScaleDpi;
            const ImGuiWindow* panel = queue_panel().ParentWindow;
            const float left = panel->Pos.x;
            const float right = left + panel->Size.x - em * 3.3f; // where autoplay begins
            const auto cleared = [&] {
                const auto& edit = scene.view.last_queue_edit();
                return edit ? edit->request : am::client::RequestId{0};
            };
            const am::client::RequestId first = cleared();
            bool saved = false;
            for (int step = 0; step < 40 && !saved; ++step) {
                const float x = right - em * (0.3f + 0.5f * static_cast<float>(step));
                if (x <= left) {
                    break;
                }
                scene.click({x, panel->Pos.y + em * 1.85f});
                scene.frame();
                saved = Scene::dialog() != nullptr;
            }
            if (saved) {
                CHECK(cleared() != first);
                scene.press(ImGuiKey_Escape);
                REQUIRE(Scene::dialog() == nullptr);
                ++with_save;
            } else {
                ++(cleared() != first ? without_save : with_neither);
            }
        }
        CHECK(with_save > 0);
        CHECK(without_save > 0);
        CHECK(with_neither > 0);
    }
    SECTION("no button without songs") {
        auto tone = std::make_shared<am::common::QueueList>(*list);
        tone->items = {list->items[1]};
        tone->current_index = 0;
        scene.state.queue_list = tone;
        scene.click(save);
        scene.frame();
        CHECK(Scene::dialog() == nullptr);
    }
    SECTION("no button signed out") {
        scene.state.auth = am::common::AuthState::SignedOut;
        scene.click(save);
        scene.frame();
        CHECK(Scene::dialog() == nullptr);
    }
}

TEST_CASE("the queue panel's Clear asks for all but the song that plays to go (#677)",
          "[library][view][queue]") {
    using am::client::Command;
    using am::common::AutoplayState;
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 3, 1, 2);
    scene.state.autoplay = AutoplayState::Off;
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());
    const ImVec2 autoplay = autoplay_button_at(scene);
    const ImVec2 button{autoplay.x - ImGui::GetFontSize() * 3.5f, autoplay.y};
    const am::client::RequestId before = scene.link->stop();

    SECTION("a click sends one request") {
        scene.click(button);
        const auto answer = scene.wait_for_command(Command::ClearQueue);
        REQUIRE(answer);
        CHECK(answer->id == before + 1);
        CHECK(last_edit(scene).kind == QueueEdit::Kind::Clear);
        CHECK(scene.link->stop() == before + 2);
    }
    SECTION("not with only the song that plays") {
        set_queue_state(scene.state, 1, 0, 3);
        scene.click(button);
        CHECK(scene.link->stop() == before + 1);
    }
    SECTION("an older daemon is never asked") {
        scene.state.autoplay = AutoplayState::Unsupported;
        scene.click(button);
        CHECK(scene.link->stop() == before + 1);
    }
}

TEST_CASE("the queue's rows work around the autoplay heading (#469)",
          "[library][view][queue][autoplay]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene;
    am::client::QueueView queue{&scene.library};
    scene.view.set_queue(&queue);
    REQUIRE(scene.wait_until_loaded());
    set_queue_state(scene.state, 5, 1, 2);
    add_by_autoplay(scene.state, 2);
    scene.click(toggle_at(size, true));
    REQUIRE(scene.view.queue_open());

    SECTION("a click plays the row under it, and the heading does nothing") {
        CHECK(click_down_the_queue(scene) == std::vector<std::size_t>{0, 2, 3, 4});
        const float row = std::round(ImGui::GetFontSize() * 2.7f);
        const auto before = last_edit(scene).index;
        const ImVec2 first_added = queue_row_at(scene, 3);
        scene.click({first_added.x, first_added.y - row});
        CHECK(last_edit(scene).index == before);
        scene.click(first_added);
        CHECK(last_edit(scene).index == 3);
    }
    SECTION("a row dragged onto the heading stays on its side of it") {
        drag_queue_row(scene, 0, 3.0f); // the heading is the fourth line
        CHECK(last_edit(scene).index == 0);
        CHECK(last_edit(scene).to == 2);
        drag_queue_row(scene, 4, -2.0f);
        CHECK(last_edit(scene).index == 4);
        CHECK(last_edit(scene).to == 3);
    }
    SECTION("a row dragged past it lands under the mouse") {
        drag_queue_row(scene, 0, 4.0f);
        CHECK(last_edit(scene).to == 3);
        drag_queue_row(scene, 4, -3.0f);
        CHECK(last_edit(scene).to == 2);
    }
}
