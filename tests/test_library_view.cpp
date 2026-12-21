// The library view (src/client/views/library_view.cpp) drawn without a
// window: Dear ImGui runs headless with its built-in font, the mouse is
// moved and clicked by hand, and nothing is rendered. A layout mistake that
// trips one of ImGui's own checks (an unbalanced push and pop, say) aborts the
// test, and the clicks check the view moves where it should. The link points
// at a daemon that isn't there, so the player bar's commands go nowhere.
// Both the user library and the search pane talk to a local HTTP server
// (http_test_server.hpp).

#include "client/catalog_search.hpp"
#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/now_playing_text.hpp"
#include "client/views/library_view.hpp"
#include "client/views/search_view.hpp"
#include "net/music_api.hpp"

#include "catalog_samples.hpp"
#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>

using am::client::LibraryView;
using am::client::Screen;

namespace {

constexpr std::string_view kPlaylistsJson =
    R"({"data":[)"
    R"({"id":"p.1","type":"library-playlists","attributes":{"name":"Late Night Drive","description":{"standard":"Quiet synth tracks for empty highways."}}},)"
    R"({"id":"p.2","type":"library-playlists","attributes":{"name":"Focus, Mostly","curatorName":"Ada Brook"}},)"
    R"({"id":"p.empty","type":"library-playlists","attributes":{"name":""}})"
    R"(]})";

constexpr std::string_view kTracksP1Json =
    R"({"data":[)"
    R"({"id":"i.1","type":"library-songs","attributes":{"name":"Sodium Lights","artistName":"The Quiet Hours","albumName":"Overpass","durationInMillis":252000,"playParams":{"catalogId":"1001"}}},)"
    R"({"id":"i.2","type":"library-songs","attributes":{"name":"A Song With a Title Long Enough That No Column Could Ever Hold All of It, Not Even on a Wide Screen","artistName":"The Band With an Equally Unreasonable Name","albumName":"Live at Somewhere Far Away","durationInMillis":754000,"playParams":{"catalogId":"1002"}}})"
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
                  [] {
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

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        view.draw(fonts, state, telemetry, *link, {}, screen);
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
        {.storefront = "us", .limit = 25, .origin = server.url("")},
        [] { return std::expected<std::string, std::string>{"token"}; },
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
        CHECK(scene.screen != Screen::Library); // "Now playing" was clicked on the way
    }
}

TEST_CASE("the side bar opens each playlist, and Now playing goes back") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    std::set<std::size_t> opened;
    bool went_back = false;
    for (int y = 0; y < 500; y += 6) {
        scene.click({80.0f, static_cast<float>(y)});
        opened.insert(scene.view.open_playlist());
        if (scene.screen == Screen::NowPlaying) {
            went_back = true;
            scene.screen = Screen::Library;
        }
    }
    CHECK(went_back);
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

TEST_CASE("Play, Shuffle, and double-clicking a track queue through the daemon (#258)",
          "[library][view]") {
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

    SECTION("Shuffle chip sends ReplaceQueue") {
        Scene scene;
        REQUIRE(scene.wait_until_loaded());
        // Shuffle sits to the right of Play (disjoint x range from Play).
        for (int y = 90; y < 220 && !scene.view.asked_queue_request(); y += 8) {
            for (int x = 445; x < 530 && !scene.view.asked_queue_request(); x += 12) {
                scene.click({static_cast<float>(x), static_cast<float>(y)});
            }
        }
        REQUIRE(scene.view.asked_queue_request());
        CHECK(scene.wait_for_command(Command::ReplaceQueue).has_value());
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

    SECTION("unplayable playlists keep Play and Shuffle disabled and ignore double-click") {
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

TEST_CASE("Queue in the side bar opens the queue pane, and Search or a playlist closes it",
          "[library][view][queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    SearchScene s;
    am::client::QueueView queue{&s.scene.library, &s.search};
    s.scene.view.set_queue(&queue);
    REQUIRE(s.scene.wait_until_loaded());
    // The daemon plays p.1's two songs, by their catalog ids.
    auto list = std::make_shared<am::common::QueueList>();
    list->current_index = 1;
    list->revision = 2;
    for (const std::uint64_t id : {1001U, 1002U}) {
        list->items.push_back(am::common::QueueItem{
            .catalog_id = id, .source = am::common::TrackSource::Catalog, .reserved = {}});
    }
    s.scene.state.has_queue = true;
    s.scene.state.queue_revision = 2;
    s.scene.state.queue_list = list;

    // Down the side bar: Now playing, Search, then Queue.
    auto click_until = [&](int from, auto done) {
        int y = from;
        for (; y < 400 && !done(); y += 6) {
            s.scene.click({80.0f, static_cast<float>(y)});
            s.scene.screen = Screen::Library;
        }
        return y;
    };
    const int queue_y = click_until(0, [&] { return s.scene.view.queue_open(); });
    REQUIRE(s.scene.view.queue_open());
    CHECK_FALSE(s.scene.view.search_open());
    s.scene.frame();
    // The open playlist named the queue's songs.
    REQUIRE(queue.known().find(1001) != nullptr);
    CHECK(queue.known().find(1001)->title == "Sodium Lights");
    CHECK(queue.current_row() == std::optional<std::size_t>{1});

    // Search, above it, takes the middle pane instead.
    click_until(0, [&] { return s.scene.view.search_open(); });
    CHECK(s.scene.view.search_open());
    CHECK_FALSE(s.scene.view.queue_open());

    // Back to the queue, then a playlist below it closes it.
    s.scene.click({80.0f, static_cast<float>(queue_y - 6)});
    REQUIRE(s.scene.view.queue_open());
    click_until(queue_y, [&] { return !s.scene.view.queue_open(); });
    CHECK_FALSE(s.scene.view.queue_open());
    CHECK_FALSE(s.scene.view.search_open());
}
