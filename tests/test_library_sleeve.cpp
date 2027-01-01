// The library view in the Sleeve layout (src/client/views/library_sleeve.cpp, #839), drawn
// without a window as in test_library_view.cpp, which has the rest of what the view does.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"
#include "client/views/albums_view.hpp"
#include "client/views/home_view.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/library_view.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/queue_view.hpp"
#include "client/views/search_view.hpp"
#include "client/views/settings_view.hpp"
#include "net/music_api.hpp"

#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using am::client::Command;
using am::client::LibraryView;
using am::client::Screen;

namespace {

constexpr ImVec2 kUsual{1024.0f, 600.0f};

// An ImGui context with the Sleeve theme on. The theme is the whole program's, so the one
// the other tests draw with goes back on after it.
class Sleeve {
  public:
    explicit Sleeve(ImVec2 size, float scale = 1.0f) {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = size;
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
        io.Fonts->AddFontDefault();
        am::client::use_theme(am::client::ThemeId::Sleeve);
        am::client::apply_style(scale);
    }
    Sleeve(const Sleeve&) = delete;
    Sleeve& operator=(const Sleeve&) = delete;
    ~Sleeve() {
        ImGui::DestroyContext();
        am::client::use_theme(am::client::ThemeId::Green);
    }
};

std::string playlists_json(int count) {
    std::string json = R"({"data":[)";
    for (int i = 1; i <= count; ++i) {
        const std::string n = std::to_string(i);
        json.append(i == 1 ? "" : ",").append(R"({"id":"p.)").append(n);
        json.append(R"(","type":"library-playlists","href":"/v1/me/library/playlists/p.)")
            .append(n);
        json.append(R"(","attributes":{"name":"List )").append(i < 10 ? "0" : "").append(n);
        json.append(R"("}})");
    }
    return json + "]}";
}

constexpr std::string_view kTracks =
    R"({"data":[{"id":"i.1","type":"library-songs","attributes":{"name":"Sodium Lights","artistName":"The Quiet Hours","albumName":"Overpass","durationInMillis":252000,"playParams":{"catalogId":"1001"}}}]})";

struct Scene {
    explicit Scene(int playlists = 3, std::string_view last_played = "Last Played") {
        REQUIRE(server.ok());
        server.answer(am::net::library_playlists_request("dev", "usr", 100, "").url,
                      am::test::Answer{.body = playlists_json(playlists)});
        server.answer(am::net::library_playlist_tracks_request("dev", "usr", "p.1", 100, "")->url,
                      am::test::Answer{.body = std::string{kTracks}});
        server.answer(
            am::net::recommendations_request("dev", "usr", "").url,
            am::test::Answer{
                .body =
                    R"({"data":[{"id":"6-a","attributes":{"title":{"stringForDisplay":"Made for You"}},"relationships":{"contents":{"data":[)" +
                    mixes(12) + R"(]}}}]})"});
        server.answer(
            am::net::recently_played_request("dev", "usr", "").url,
            am::test::Answer{
                .body =
                    R"({"data":[{"id":"l.r","type":"library-albums","href":"/v1/me/library/albums/l.r","attributes":{"name":")" +
                    std::string{last_played} + R"("}}]})"});
        view.set_home(&home);
        view.set_albums(&albums);
        view.set_queue(&queue);
        view.set_settings(&settings);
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
        options.name = "no_daemon_ls";
        auto started = am::client::DaemonLink::start(std::move(options), [] {});
        REQUIRE(started);
        link = std::move(*started);
    }

    static std::string mixes(int count) {
        std::string json;
        for (int i = 1; i <= count; ++i) {
            const std::string n = std::to_string(i);
            json.append(i == 1 ? "" : ",").append(R"({"id":"pl.)").append(n);
            json.append(R"(","type":"playlists","href":"/v1/catalog/ca/playlists/pl.)").append(n);
            json.append(R"(","attributes":{"name":"Mix )").append(n).append(R"("}})");
        }
        return json;
    }

    void frame(float seconds = 1.0f / 60.0f) {
        ImGui::GetIO().DeltaTime = seconds;
        view.play_when_ready(state, *link);
        ImGui::NewFrame();
        am::client::restart_tab_after_escape();
        view.draw(fonts, state, telemetry, *link, keys, screen);
        keys = {};
        ImGui::Render();
    }

    void click(ImVec2 at, ImGuiMouseButton button = ImGuiMouseButton_Left) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at.x, at.y);
        frame();
        io.AddMouseButtonEvent(button, true);
        frame();
        io.AddMouseButtonEvent(button, false);
        frame();
        frame(1.0f); // the next one isn't a double-click
    }

    void press(ImGuiKey key, std::initializer_list<ImGuiKey> mods = {}) {
        ImGuiIO& io = ImGui::GetIO();
        for (const ImGuiKey mod : mods) {
            io.AddKeyEvent(mod, true);
        }
        io.AddKeyEvent(key, true);
        frame();
        io.AddKeyEvent(key, false);
        for (const ImGuiKey mod : mods) {
            io.AddKeyEvent(mod, false);
        }
        frame();
        frame();
    }

    // Clicks along the line at `y` until `done`.
    bool click_along(float y, float from, float to, const std::function<bool()>& done) {
        const int steps = static_cast<int>((to - from) / 12.0f);
        for (int step = 0; step <= steps && !done(); ++step) {
            click({from + static_cast<float>(step) * 12.0f, y});
        }
        return done();
    }
    bool click_top_bar(const std::function<bool()>& done) {
        return click_along(ImGui::GetFontSize() * 1.7f, 4.0f, ImGui::GetIO().DisplaySize.x, done);
    }

    [[nodiscard]] bool wait_for(const std::function<bool()>& done) {
        for (int i = 0; i < 500 && !done(); ++i) {
            frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        frame();
        return done();
    }
    [[nodiscard]] bool wait_until_loaded() {
        return wait_for([&] { return library.state().status == am::client::LibraryStatus::Ready; });
    }

    [[nodiscard]] std::optional<am::client::CommandResult> answer_to(Command command) const {
        for (int i = 0; i < 200; ++i) {
            if (const auto r = link->state().last_result; r && r->command == command) {
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return std::nullopt;
    }

    [[nodiscard]] static const ImGuiWindow& window(std::string_view part) {
        INFO(part);
        const ImGuiWindow* found = nullptr;
        for (const ImGuiWindow* each : ImGui::GetCurrentContext()->Windows) {
            if (found == nullptr && each->Active && std::string_view{each->Name}.contains(part)) {
                found = each;
            }
        }
        REQUIRE(found != nullptr);
        return *found;
    }

    am::test::TestServer server;
    am::client::UserLibrary library{
        {.page_limit = 100, .max_pages = 50, .origin = server.url("")},
        [](const std::stop_token&) {
            return std::expected<am::client::LibraryTokens, std::string>{
                am::client::LibraryTokens{.developer_token = "dev", .user_token = "usr"}};
        },
        {}};
    am::client::CatalogSearch catalog{
        {.storefront = "us", .limit = 25, .origin = server.url(""), .now = {}},
        [](const std::stop_token&) { return std::expected<std::string, std::string>{"token"}; },
        {}};
    am::client::SearchView search{catalog};
    am::client::HomeView home{library};
    am::client::AlbumsView albums{library};
    am::client::QueueView queue{&library};
    am::client::SettingsView settings{am::client::ThemeId::Sleeve, "0", ""};
    am::client::Fonts fonts;
    am::client::DaemonState state;
    am::client::PlayerKeys keys;
    am::client::TelemetryReader telemetry{"no_daemon_ls"};
    std::unique_ptr<am::client::DaemonLink> link;
    LibraryView view{library, &search};
    Screen screen = Screen::Library;
};

} // namespace

TEST_CASE("every pill along the top opens its page, however small the window (#839)",
          "[library][sleeve]") {
    const float scale = GENERATE(1.0f, 1.3f);
    const Sleeve imgui{{640.0f, 400.0f}, scale};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    CHECK(scene.view.grid_open());
    CHECK(scene.click_top_bar([&] { return scene.view.home_open(); }));
    CHECK(scene.click_top_bar([&] { return scene.view.search_open(); }));
    CHECK(scene.click_top_bar([&] { return scene.view.settings_open(); }));
    CHECK(scene.click_top_bar([&] {
        return !scene.view.settings_open() && !scene.view.home_open() && !scene.view.search_open();
    }));
    CHECK(scene.view.grid_open());
    CHECK(scene.screen == Screen::Library);
}

TEST_CASE("Ctrl and a number open the pages in Sleeve too (#839)", "[library][sleeve]") {
    const Sleeve imgui{kUsual};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const auto ctrl = [&](ImGuiKey key) { scene.press(key, {ImGuiMod_Ctrl}); };
    ctrl(ImGuiKey_1);
    CHECK(scene.view.home_open());
    ctrl(ImGuiKey_3);
    CHECK(scene.view.albums_open());
    ctrl(ImGuiKey_4);
    CHECK(scene.view.songs_open());
    CHECK_FALSE(scene.view.grid_open());
    ctrl(ImGuiKey_5);
    CHECK(scene.view.settings_open());
    // The find box is on the playlists' page, wherever the keys are pressed.
    scene.press(ImGuiKey_F, {ImGuiMod_Ctrl, ImGuiMod_Shift});
    CHECK(scene.view.grid_open());
    CHECK_FALSE(scene.view.settings_open());
    CHECK(ImGui::GetIO().WantTextInput);
    ImGui::GetIO().AddInputCharactersUTF8("02");
    scene.frame();
    scene.frame();
    CHECK(scene.view.playlists_shown().size() == 1);
    // And Songs from there again, though its songs were the ones open last.
    scene.press(ImGuiKey_Escape);
    ctrl(ImGuiKey_4);
    CHECK_FALSE(scene.view.grid_open());
}

TEST_CASE("a playlist's cover opens its songs, and All playlists goes back (#839)",
          "[library][sleeve]") {
    const Sleeve imgui{kUsual};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    // The covers alone don't fetch anyone's songs.
    CHECK(scene.library.state().tracks_status == am::client::TracksStatus::Idle);
    const float em = ImGui::GetFontSize();
    const int rows = static_cast<int>(kUsual.y / em) - 6;
    for (int row = 10; row < rows && scene.view.grid_open(); ++row) {
        scene.click({em * 5.0f, em * static_cast<float>(row)});
    }
    REQUIRE_FALSE(scene.view.grid_open());
    CHECK(scene.view.open_playlist() == 0);
    CHECK(scene.wait_for(
        [&] { return scene.library.state().tracks_status == am::client::TracksStatus::Ready; }));
    CHECK(scene.library.state().open_playlist_id == "p.1");
    scene.click({em * 4.0f, em * 5.0f});
    CHECK(scene.view.grid_open());
    CHECK(scene.view.screen_to_remember() == am::client::LibraryScreen::Playlists);
}

TEST_CASE("Playlists, Albums and Songs switch between the library's pages (#839)",
          "[library][sleeve]") {
    const Sleeve imgui{kUsual};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    const float em = ImGui::GetFontSize();
    const float y = em * 5.0f;
    CHECK(
        scene.click_along(y, em * 3.0f, kUsual.x * 0.5f, [&] { return scene.view.albums_open(); }));
    CHECK(scene.click_along(y, em * 9.0f, kUsual.x * 0.5f,
                            [&] { return scene.view.songs_open() && !scene.view.albums_open(); }));
    CHECK_FALSE(scene.view.grid_open());
    scene.click({em * 4.0f, y});
    CHECK(scene.view.grid_open());
}

TEST_CASE("the player floats over the page's end, which can be scrolled out from under it (#839)",
          "[library][sleeve]") {
    const ImVec2 size = GENERATE(ImVec2{640.0f, 400.0f}, kUsual, ImVec2{1900.0f, 1000.0f});
    const float scale = GENERATE(1.0f, 1.3f);
    const Sleeve imgui{size, scale};
    Scene scene{60};
    REQUIRE(scene.wait_until_loaded());
    scene.frame();
    const ImGuiWindow& dock = Scene::window("##dock");
    const ImGuiWindow& page = Scene::window("##playlist");
    CHECK(dock.Pos.x >= 0.0f);
    CHECK(dock.Pos.x + dock.Size.x <= size.x);
    CHECK(dock.Pos.y + dock.Size.y < size.y);
    CHECK(page.Pos.y + page.Size.y > dock.Pos.y + dock.Size.y);
    // As far as it goes, the last covers end above the player.
    CHECK(page.ScrollMax.y > 0.0f);
    const float last = page.DC.CursorMaxPos.y + page.Scroll.y - page.ScrollMax.y;
    CHECK(last - (size.y - dock.Pos.y) <= dock.Pos.y);
}

TEST_CASE("Tab reaches nothing that's hidden under the player (#839)", "[library][sleeve]") {
    const Sleeve imgui{kUsual};
    Scene scene{40};
    REQUIRE(scene.wait_until_loaded());
    const ImGuiContext& context = *ImGui::GetCurrentContext();
    const float dock_top = Scene::window("##dock").Pos.y;
    scene.click({kUsual.x * 0.5f, ImGui::GetFontSize() * 7.0f}); // Tab stays in what was clicked
    int looked_at = 0;
    for (int i = 0; i < 40; ++i) {
        scene.press(ImGuiKey_Tab);
        scene.frame();
        ImGuiWindow* const at = context.NavWindow;
        if (at != nullptr && std::string_view{at->Name}.contains("##playlist")) {
            ++looked_at;
            const ImRect focus = ImGui::WindowRectRelToAbs(at, at->NavRectRel[ImGuiNavLayer_Main]);
            CHECK(focus.Max.y <= dock_top + 1.0f);
        }
    }
    CHECK(looked_at > 10);
    CHECK(Scene::window("##playlist").Scroll.y > 0.0f);
}

TEST_CASE("the player's own buttons work, and the page under it takes no click (#839)",
          "[library][sleeve]") {
    const Sleeve imgui{kUsual};
    Scene scene{40};
    REQUIRE(scene.wait_until_loaded());
    const ImGuiWindow& dock = Scene::window("##dock");
    const float em = ImGui::GetFontSize();
    const float y = dock.Pos.y + em * 1.75f;
    const float right = dock.Pos.x + dock.Size.x;

    // Its empty middle isn't a cover to open.
    scene.click({right - em * 5.3f, dock.Pos.y + em * 0.3f});
    CHECK(scene.view.grid_open());

    bool mini = false;
    CHECK(scene.click_along(y, right - em * 3.0f, right, [&] {
        mini = mini || scene.view.take_mini_request();
        return mini;
    }));
    CHECK_FALSE(scene.view.queue_open());
    CHECK(scene.click_along(y, right - em * 5.2f, right - em * 3.0f,
                            [&] { return scene.view.queue_open(); }));
    const ImGuiWindow& queue = Scene::window("##queue");
    CHECK(queue.Pos.y + queue.Size.y <= dock.Pos.y);
    scene.press(ImGuiKey_Escape);
    scene.click({right - em * 9.5f, y});
    CHECK(scene.answer_to(Command::Pause));
    scene.click({dock.Pos.x + em * 4.0f, y});
    CHECK(scene.screen == Screen::NowPlaying);
}

TEST_CASE("the wheel over the player is the volume, which it then says (#839)",
          "[library][sleeve]") {
    const Sleeve imgui{kUsual};
    Scene scene{40};
    REQUIRE(scene.wait_until_loaded());
    CHECK_FALSE(scene.view.volume_shown());
    const ImGuiWindow& dock = Scene::window("##dock");
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(dock.Pos.x + 60.0f, dock.Pos.y + 20.0f);
    scene.frame();
    io.AddMouseWheelEvent(0.0f, 1.0f);
    scene.frame();
    CHECK(scene.answer_to(Command::SetVolume));
    CHECK(scene.view.volume_shown());
    CHECK(Scene::window("##playlist").Scroll.y == 0.0f);
    scene.frame(2.0f);
    CHECK_FALSE(scene.view.volume_shown());
    // Changed with the keys or elsewhere, too.
    scene.state.volume_percent = 45;
    scene.frame();
    CHECK(scene.view.volume_shown());
}

TEST_CASE("Refresh is at the top with playlists, and only under the text without any (#839)",
          "[library][sleeve]") {
    const int playlists = GENERATE(3, 0);
    CAPTURE(playlists);
    const Sleeve imgui{kUsual};
    Scene scene{playlists};
    REQUIRE(scene.wait_until_loaded());
    const float em = ImGui::GetFontSize();
    const ImGuiContext& context = *ImGui::GetCurrentContext();
    const ImRect page = Scene::window("##playlist").WorkRect;
    int found = 0;
    for (int half = 0; half < 36; ++half) {
        for (const float x : {page.Min.x + em * 2.0f, page.Max.x - em * 2.0f}) {
            ImGui::GetIO().AddMousePosEvent(x, page.Min.y + em * 0.5f * static_cast<float>(half));
            scene.frame();
            scene.frame();
            // Two buttons with one ID would both light up, and ImGui says so in the window.
            CHECK(context.HoveredIdPreviousFrameItemCount <= 1);
            if (x > page.GetCenter().x && context.HoveredId != 0) {
                ++found;
            }
        }
    }
    CHECK((found > 0) == (playlists > 0));
}

TEST_CASE("a long name at the top of Home is in a tooltip on the name, not on the cover (#839)",
          "[library][sleeve][home]") {
    const Sleeve imgui{kUsual};
    Scene scene{3, std::string(120, 'W')};
    REQUIRE(scene.wait_until_loaded());
    scene.press(ImGuiKey_1, {ImGuiMod_Ctrl});
    REQUIRE(scene.wait_for([&] {
        const auto state = scene.library.state().home;
        return state.page && state.recent;
    }));
    const float em = ImGui::GetFontSize();
    const auto tooltip_at = [&](ImVec2 at) {
        ImGui::GetIO().AddMousePosEvent(at.x, at.y);
        for (int i = 0; i < 4; ++i) {
            scene.frame(0.5f);
        }
        return std::ranges::any_of(ImGui::GetCurrentContext()->Windows, [](const ImGuiWindow* w) {
            return w->Active && std::string_view{w->Name}.starts_with("##Tooltip");
        });
    };
    CHECK_FALSE(tooltip_at({em * 5.0f, em * 9.0f}));
    bool on_name = false;
    for (int row = 5; row < 18 && !on_name; ++row) {
        on_name = tooltip_at({em * 24.0f, em * static_cast<float>(row)});
    }
    CHECK(on_name);
}

TEST_CASE("Home starts with what was played last, and its rows page sideways (#839)",
          "[library][sleeve][home]") {
    const Sleeve imgui{kUsual};
    Scene scene;
    REQUIRE(scene.wait_until_loaded());
    scene.press(ImGuiKey_1, {ImGuiMod_Ctrl});
    REQUIRE(scene.view.home_open());
    REQUIRE(scene.wait_for([&] {
        const auto state = scene.library.state().home;
        return state.page && state.recent;
    }));
    const float em = ImGui::GetFontSize();

    SECTION("its cover plays it") {
        scene.click({em * 5.0f, em * 7.0f});
        CHECK(scene.home.asked_id() == "l.r");
    }
    SECTION("the first cover in the row changes with the arrows") {
        // Under the large one: a row's title with its arrows, then the covers.
        const float right = kUsual.x - em * 2.2f - ImGui::GetStyle().ScrollbarSize - em * 0.8f;
        const float cover_y = em * 24.0f;
        scene.click({em * 5.0f, cover_y});
        CHECK(scene.home.asked_id() == "pl.1");
        scene.home.forget_play();
        for (int row = 14; row < 20; ++row) {
            scene.click({right, em * static_cast<float>(row)});
        }
        scene.home.forget_play();
        scene.click({em * 5.0f, cover_y});
        CHECK(scene.home.asked_id() != "pl.1");
        CHECK_FALSE(scene.home.asked_id().empty());
    }
}

TEST_CASE("Home in Sleeve plays stations too, the large one and the ones in rows (#484)",
          "[library][sleeve][home]") {
    const Sleeve imgui{kUsual};
    Scene scene;
    // The live one can't be played, so it's not there.
    scene.server.answer(
        am::net::recently_played_request("dev", "usr", "").url,
        am::test::Answer{
            .body =
                R"({"data":[{"id":"ra.9","type":"stations","attributes":{"name":"Live","isLive":true}},)"
                R"({"id":"ra.1","type":"stations","attributes":{"name":"Mood"}},)"
                R"({"id":"ra.2","type":"stations","attributes":{"name":"Focus"}}]})"});
    const bool offered = GENERATE(true, false);
    CAPTURE(offered);
    scene.state.autoplay = offered ? am::common::AutoplayState::Off
                                   : am::common::AutoplayState::Unsupported; // an older daemon
    REQUIRE(scene.wait_until_loaded());
    scene.press(ImGuiKey_1, {ImGuiMod_Ctrl});
    REQUIRE(scene.wait_for([&] {
        const auto state = scene.library.state().home;
        return state.page && state.recent;
    }));
    const float em = ImGui::GetFontSize();
    const ImVec2 hero{em * 5.0f, em * 7.0f};

    if (!offered) {
        scene.click(hero);
        CHECK(scene.home.asked_id() == "pl.1");
        CHECK(scene.home.asked_station() == 0);
        return;
    }
    scene.click(hero, ImGuiMouseButton_Right);
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.empty()); // no songs to add or show
    scene.click(hero);
    CHECK(scene.home.asked_id() == "ra.1");
    const auto asked = scene.home.asked_station();
    CHECK(asked != 0);
    scene.click({em * 5.0f, em * 24.0f});
    CHECK(scene.home.asked_id() == "ra.2");
    CHECK(scene.home.asked_station() > asked);
    CHECK(scene.library.state().item_songs.id == 0);
}

TEST_CASE("signed out, every page of the library asks to sign in (#839)", "[library][sleeve]") {
    const Sleeve imgui{kUsual};
    Scene scene;
    scene.state.auth = am::common::AuthState::SignedOut;
    scene.frame();
    scene.frame();
    const float em = ImGui::GetFontSize();
    const int half_rows = static_cast<int>(kUsual.y * 0.6f / em * 2.0f);
    for (int half = 10; half < half_rows && !scene.link->state().last_result; ++half) {
        scene.click({em * 4.5f, em * 0.5f * static_cast<float>(half)});
    }
    CHECK(scene.answer_to(Command::SignIn));
}
