// am-ui: the app window. It connects to the daemon in the background
// (daemon_link.hpp) and shows what's playing, with play/pause and volume
// (views/now_playing.cpp), the signed-in user's playlists (views/library_view.cpp),
// a search of the Apple Music catalog (views/search_view.cpp) and the play queue
// (views/queue_view.cpp), or a waiting screen while the daemon isn't there.
// Ctrl+M turns it into a small mini player kept on top (views/mini_view.cpp).
// Closing it tells the daemon, which quits too if it has no tray icon. SDL3
// makes the window and reads input, Dear ImGui decides what goes in it, and
// SDL_Renderer draws it with whatever the machine has (OpenGL or Vulkan on
// Linux, Direct3D on Windows), so there is no platform code here.
//
//   am-ui              open the window, and start the daemon next to it if none
//                      is running (daemon_starter.hpp)
//   am-ui --frames N   draw N frames as fast as possible, then quit. The tests
//                      use it to check that start-up and shutdown are clean,
//                      so it never starts a daemon.
//   am-ui --name NAME  connect to the daemon started with --name NAME instead
//                      of the usual one, like amctl --name.
//   am-ui --vault SERVICE
//                      read the Apple ID sign-in from this keyring entry
//                      instead of the usual one, like scratterd --vault. A
//                      daemon and its window need the same one.
//   am-ui --print-startup-time
//                      print how long the first frame took, and the first
//                      frame showing the daemon's state, and how long creating
//                      the renderer took (see StartupClock).
//                      tools/relaunch/relaunch.py reads it.
//   am-ui --crash-dumps
//                      keep crash dumps in a release build, like
//                      scratterd --crash-dumps.
//   am-ui --help       print the options, and open no window. A release build on
//                      Windows has no console to print to, only a pipe or a file.

#include "client/catalog_search.hpp"
#include "client/daemon_link.hpp"
#include "client/daemon_starter.hpp"
#include "client/frame_pacer.hpp"
#include "client/live_redraw.hpp"
#include "client/mini_window.hpp"
#include "client/now_playing_text.hpp"
#include "client/quit_key.hpp"
#include "client/quit_request.hpp"
#include "client/start_daemon.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/home_view.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/library_view.hpp"
#include "client/views/mini_view.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/queue_view.hpp"
#include "client/views/screen.hpp"
#include "client/views/search_view.hpp"
#include "client/views/settings_view.hpp"
#include "client/views/spectrum.hpp"
#include "client/views/waiting_view.hpp"
#include "client/recent_searches.hpp"
#include "client/window_place.hpp"
#include "client/window_settings.hpp"
#include "browser_files.hpp"
#include "common/app_name.hpp"
#include "crash_dumps.hpp"
#include "credential_vault.hpp"
#include "settings_files.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

constexpr const char* kUsage =
    "usage: am-ui [OPTIONS]\n"
    "\n"
    "  --name NAME           connect to the daemon started with this --name\n"
    "  --vault SERVICE       read the Apple ID sign-in from this keyring entry\n"
    "  --crash-dumps         keep crash dumps in a release build\n"
    "  --frames N            draw N frames, then quit\n"
    "  --print-startup-time  print how long the first frame took\n"
    "  --help, -h            print this\n";

struct Options {
    bool help = false; // --help
    // Set by --frames: draw this many frames, then quit.
    std::optional<int> frame_limit;
    // Set by --name: the daemon's endpoint name.
    std::string daemon_name{am::pal::kDaemonEndpoint};
    // Set by --vault: the keyring entry the Apple ID sign-in is in.
    std::string vault_service{am::pal::kVaultService};
    bool print_startup_time = false;
    bool crash_dumps = false; // --crash-dumps
};

std::optional<Options> parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--frames" && i + 1 < argc) {
            const std::string_view value = argv[++i];
            int frames = 0;
            const auto [end, error] =
                std::from_chars(value.data(), value.data() + value.size(), frames);
            if (error != std::errc{} || end != value.data() + value.size() || frames < 1) {
                std::fprintf(stderr, "am-ui: --frames needs a whole number above 0\n");
                return std::nullopt;
            }
            options.frame_limit = frames;
        } else if (arg == "--name" && i + 1 < argc) {
            options.daemon_name = argv[++i];
        } else if (arg == "--vault" && i + 1 < argc) {
            options.vault_service = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            options.help = true;
            return options;
        } else if (arg == "--print-startup-time") {
            options.print_startup_time = true;
        } else if (arg == "--crash-dumps") {
            options.crash_dumps = true;
        } else if (arg == "--frames" || arg == "--name" || arg == "--vault") {
            std::fprintf(stderr, "am-ui: %s needs a value\n", argv[i]);
            return std::nullopt;
        } else {
            std::fprintf(stderr, "am-ui: unknown option '%s'\n\n%s", argv[i], kUsage);
            return std::nullopt;
        }
    }
    return options;
}

// For --print-startup-time: how long after main() began a frame reached the
// screen, printed once for the first frame and once for the first one that
// shows the daemon's state (the now-playing view instead of the waiting one).
// Before those, how long SDL_CreateRenderer took: that's mostly the GPU
// driver making its device (about 160 ms of a 210 ms start on kero's Windows
// laptop, #89), so relaunch.py takes it out of "our own" start-up.
// Each line also gives the steady clock's reading, in seconds. On Linux that's
// CLOCK_MONOTONIC, the clock Python's time.monotonic() reads, so a script that
// noted the time just before it started am-ui can work out the whole start-up,
// including the part before main() (loading the program and its libraries).
class StartupClock {
  public:
    StartupClock(bool enabled, std::chrono::steady_clock::time_point start)
        : start_{start}, enabled_{enabled} {}

    // Call once SDL_CreateRenderer has returned. `name` is the renderer SDL
    // picked.
    void renderer_created(std::chrono::steady_clock::duration took, const char* name) const {
        if (!enabled_) {
            return;
        }
        using Ms = std::chrono::duration<double, std::milli>;
        std::printf("am-ui: renderer created in %.2f ms (%s)\n", Ms{took}.count(), name);
        std::fflush(stdout);
    }

    // Call each frame once connected, with when the connection was started.
    // Prints, once, how long the connect itself took: from starting it to the
    // daemon's first state (timed on the connection thread), plus mapping the
    // telemetry page. That's what the gate's 20 ms is for; the frames around
    // it depend on the renderer (#89).
    void connected(std::chrono::steady_clock::time_point link_started,
                   const am::client::DaemonState& state,
                   const am::client::TelemetryReader& telemetry) {
        if (!enabled_ || connect_printed_ || !telemetry.open_took()) {
            return;
        }
        using Ms = std::chrono::duration<double, std::milli>;
        std::printf("am-ui: connected: the daemon's state %.2f ms after starting the connection, "
                    "the telemetry page mapped in %.2f ms\n",
                    Ms{state.state_arrived_at - link_started}.count(),
                    Ms{*telemetry.open_took()}.count());
        std::fflush(stdout);
        connect_printed_ = true;
    }

    // Call after each present.
    void frame_presented(bool connected) {
        if (!enabled_) {
            return;
        }
        if (!first_printed_) {
            print("first frame");
            first_printed_ = true;
        }
        if (connected && !connected_printed_) {
            print("first frame with the daemon's state");
            connected_printed_ = true;
        }
    }

  private:
    void print(const char* what) const {
        using Ms = std::chrono::duration<double, std::milli>;
        using Seconds = std::chrono::duration<double>;
        const auto now = std::chrono::steady_clock::now();
        std::printf("am-ui: %s %.2f ms after main() (steady clock %.6f s)\n", what,
                    Ms{now - start_}.count(), Seconds{now.time_since_epoch()}.count());
        // stdout is a pipe when a script reads it, and a pipe is only
        // flushed when its buffer fills unless we say so.
        std::fflush(stdout);
    }

    std::chrono::steady_clock::time_point start_;
    bool enabled_;
    bool first_printed_ = false;
    bool connected_printed_ = false;
    bool connect_printed_ = false;
};

// "scratter" -> "Scratter", for the title bar.
std::string window_title() {
    std::string title{am::common::kAppName};
    if (!title.empty() && title[0] >= 'a' && title[0] <= 'z') {
        title[0] = static_cast<char>(title[0] - 'a' + 'A');
    }
    return title;
}

// Owning pointers that call SDL's destroy functions when they go out of scope,
// so every early return below cleans up what was made before it.
using WindowPtr = std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)>;
using RendererPtr = std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)>;

// SDL_Init and SDL_Quit as a pair: SDL_Quit runs when this goes out of scope,
// after the window and renderer declared below it are gone.
struct SdlSession {
    SdlSession() = default;
    SdlSession(const SdlSession&) = delete;
    SdlSession& operator=(const SdlSession&) = delete;
    ~SdlSession() { SDL_Quit(); }
};

// The same for ImGui: makes its context, and on the way out shuts down
// whichever of its two backends started (they must go before the renderer they
// draw with) and then the context.
struct ImGuiSession {
    ImGuiSession() { ImGui::CreateContext(); }
    ImGuiSession(const ImGuiSession&) = delete;
    ImGuiSession& operator=(const ImGuiSession&) = delete;
    ~ImGuiSession() {
        if (renderer_backend_started) {
            ImGui_ImplSDLRenderer3_Shutdown();
        }
        if (platform_backend_started) {
            ImGui_ImplSDL3_Shutdown();
        }
        ImGui::DestroyContext();
    }

    bool platform_backend_started = false;
    bool renderer_backend_started = false;
};

// Space, up/down, left/right, M, S, R and Q belong to the player (space plays or
// pauses, up and down change the volume, left and right go back and skip ahead, with
// Shift 10 seconds in the song, M mutes, S shuffles, R repeats, Q shows or hides the
// queue panel),
// except when player_takes_keys() says ImGui needs them:
// while the keyboard is moving between buttons (after Tab, ImGui shows a
// highlight on the focused item and these keys work it, like in any other
// app; a mouse click or Escape hides the highlight again), or while a popup
// such as the sign-out question is up. Returns true when the key was the
// player's, so ImGui doesn't see it too.
bool take_player_key(const SDL_KeyboardEvent& key, am::client::PlayerKeys& keys) {
    // Win+Shift+Left moves the window to the next screen, for one.
    constexpr SDL_Keymod kNotThePlayers = SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI;
    if (!am::client::player_takes_keys() || (key.mod & kNotThePlayers) != 0) {
        return false;
    }
    switch (key.key) {
    case SDLK_SPACE:
        // Holding space down shouldn't flicker between play and pause.
        keys.toggle = keys.toggle || !key.repeat;
        return true;
    case SDLK_UP:
        ++keys.volume_steps;
        return true;
    case SDLK_DOWN:
        --keys.volume_steps;
        return true;
    case SDLK_LEFT:
    case SDLK_RIGHT:
        keys.press_sideways(key.key == SDLK_RIGHT, (key.mod & SDL_KMOD_SHIFT) != 0, key.repeat);
        return true;
    case SDLK_M:
        // Shift+M too, but holding it down is one press.
        keys.mute = keys.mute || !key.repeat;
        return true;
    case SDLK_S:
        keys.shuffle = keys.shuffle || !key.repeat;
        return true;
    case SDLK_R:
        keys.repeat = keys.repeat || !key.repeat;
        return true;
    case SDLK_Q:
        keys.queue = keys.queue || !key.repeat;
        return true;
    default:
        return false;
    }
}

// The whole window, from its options to its last frame. main() below only
// decides how to leave.
int run_window(int argc, char** argv) {
    // Starts the clock first thing, before anything that takes time.
    const auto started = std::chrono::steady_clock::now();
    const std::optional<Options> options = parse_options(argc, argv);
    if (!options) {
        return 2;
    }
    if (options->help) {
        std::fputs(kUsage, stdout);
        return 0;
    }
#ifdef NDEBUG
    if (!options->crash_dumps) {
        if (const auto off = am::pal::turn_off_crash_dumps();
            !off && off.error() != std::errc::function_not_supported) {
            std::fprintf(stderr, "am-ui: couldn't turn crash dumps off: %s\n",
                         off.error().message().c_str());
        }
    }
#endif
    StartupClock startup{options->print_startup_time, started};

    const std::string title = window_title();
    const std::string app_id{am::common::kAppName};
    // The app id is how Wayland compositors and taskbars group the window and
    // find its .desktop file (#41 adds scratter.desktop). Set before SDL_Init.
    SDL_SetAppMetadata(title.c_str(), nullptr, app_id.c_str());
    SDL_SetHint(SDL_HINT_APP_ID, app_id.c_str());

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "am-ui: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    const SdlSession sdl;

    // On a high-DPI screen the content scale is above 1 (1.5 or 2), and both
    // the window and ImGui's sizes are multiplied by it so text isn't tiny.
    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (scale <= 0.0f) {
        scale = 1.0f;
    }
    // The theme (#470) and text size (#683) picked last time, where the window was
    // (#610) and on which screen (#684). Without a settings folder it's the usual
    // ones, and a change is only for this run. The same goes for a window with a
    // --name of its own (#542).
    const auto settings_folder =
        am::client::window_settings_folder(options->daemon_name, am::pal::settings_dir);
    am::client::WindowSettings settings = settings_folder
                                              ? am::client::load_window_settings(*settings_folder)
                                              : am::client::WindowSettings{};
    constexpr SDL_WindowFlags kWindowFlags =
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
    // Wide enough to show the full-length volume slider in the player bar.
    const am::client::WindowSize default_size =
        am::client::scaled(am::client::kDefaultWindowSize, scale);
    const WindowPtr window{
        SDL_CreateWindow(title.c_str(), default_size.width, default_size.height, kWindowFlags),
        &SDL_DestroyWindow};
    if (!window) {
        std::fprintf(stderr, "am-ui: SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }

    // nullptr lets SDL pick the best renderer this machine has.
    const auto renderer_started = std::chrono::steady_clock::now();
    const RendererPtr renderer{SDL_CreateRenderer(window.get(), nullptr), &SDL_DestroyRenderer};
    if (!renderer) {
        std::fprintf(stderr, "am-ui: SDL_CreateRenderer failed: %s\n", SDL_GetError());
        return 1;
    }
    // Which renderer SDL picked (direct3d11 on Windows, opengl or vulkan on
    // Linux), for the start-up times and the now-playing view's Details line.
    const char* renderer_name = SDL_GetRendererName(renderer.get());
    if (renderer_name == nullptr) {
        renderer_name = "";
    }
    startup.renderer_created(std::chrono::steady_clock::now() - renderer_started, renderer_name);
    // Present at the screen's refresh rate at most. Not every renderer can
    // (the software one in the tests can't), and that's fine.
    SDL_SetRenderVSync(renderer.get(), 1);
    const am::client::WindowSize smallest_size =
        am::client::scaled(am::client::kSmallestWindowSize, scale);
    SDL_SetWindowMinimumSize(window.get(), smallest_size.width, smallest_size.height);
    std::optional<am::client::WindowPlace> place;
    if (settings.place) {
        place = am::client::restore_window_place(window.get(), *settings.place);
    }
    am::client::show_window_at(window.get(), place);
    if (!place) {
        am::client::follow_window_place(place, window.get());
    }

    IMGUI_CHECKVERSION();
    ImGuiSession imgui;
    ImGuiIO& io = ImGui::GetIO();
    // ImGui would otherwise write imgui.ini into whatever folder am-ui was
    // started from. Where settings live is decided later.
    io.IniFilename = nullptr;
    io.ConfigFlags = am::client::flags(io.ConfigFlags, ImGuiConfigFlags_NavEnableKeyboard);
    // A blinking caret in the search box would need a frame every half
    // second; a steady one needs none while nothing happens.
    io.ConfigInputTextCursorBlink = false;
    am::client::use_theme(settings.theme);
    am::client::apply_style(scale * am::client::text_factor(settings.text_size));
    const am::client::Fonts fonts = am::client::load_fonts();
    imgui.platform_backend_started =
        ImGui_ImplSDL3_InitForSDLRenderer(window.get(), renderer.get());
    imgui.renderer_backend_started =
        imgui.platform_backend_started && ImGui_ImplSDLRenderer3_Init(renderer.get());
    if (!imgui.renderer_backend_started) {
        std::fprintf(stderr, "am-ui: starting Dear ImGui's SDL backends failed\n");
        return 1;
    }

    // The connection to the daemon runs on its own thread. When what it knows
    // changes (a pause from the media keys, the daemon going away) it posts
    // this event, which wakes the loop below from SDL_WaitEventTimeout, so
    // the window can sleep while nothing happens and still follow at once.
    // SDL_PushEvent is safe from any thread. The link is declared after `sdl`,
    // so it stops before SDL_Quit runs.
    const Uint32 wake_event = SDL_RegisterEvents(1);
    const auto wake = [wake_event] {
        if (wake_event != 0) {
            SDL_Event event{};
            event.type = wake_event;
            SDL_PushEvent(&event);
        }
    };
    // Register the live-resize watcher before any worker thread starts calling
    // SDL_PushEvent() (#421): declared before `link`, `catalog_search`,
    // `user_library` and `covers` so it outlives all of them.
    am::client::LiveRedraw live_redraw;

    am::client::DaemonLinkOptions link_options;
    link_options.name = options->daemon_name;
    const auto link_started = std::chrono::steady_clock::now(); // for --print-startup-time
    auto link = am::client::DaemonLink::start(std::move(link_options), wake);
    if (!link) {
        std::fprintf(stderr, "am-ui: can't start the daemon connection: %s\n",
                     link.error().message().c_str());
        return 1;
    }
    am::client::TelemetryReader telemetry{options->daemon_name};
    // The catalog search and user library wake the window the same way when
    // their results come in. Neither starts anything (no keyring, no curl, no
    // thread) until used, so they cost the window's start-up nothing.
    am::client::CatalogSearch catalog_search{{}, &am::client::developer_token_from_keyring, wake};
    am::client::UserLibrary user_library{
        {}, am::client::keyring_token_source(options->vault_service), wake};
    // The covers wake it too, when one has been fetched or decoded. No curl
    // and no thread until the first cover is on screen.
    am::client::CoverArt covers{{}, wake};
    am::client::NowPlayingView now_playing{renderer_name, &covers};
    am::client::SearchView search_view{catalog_search, &covers};
    // Like the theme, only for this run when there's no settings folder.
    am::client::RecentSearchesKeeper searches_keeper{settings_folder};
    search_view.set_recent(searches_keeper.load());
    std::uint64_t sign_outs_seen = 0;
    am::client::LibraryView library{user_library, &search_view, &covers};
    am::client::HomeView home_view{user_library, &covers};
    library.set_home(&home_view);
    am::client::AlbumsView albums_view{user_library, &covers};
    library.set_albums(&albums_view);
    albums_view.set_sort(settings.albums_sort);
    library.set_playlist_sort(settings.playlists_sort);
    // The queue names its songs from what the library and the search loaded.
    am::client::QueueView queue_view{&user_library, &catalog_search};
    library.set_queue(&queue_view);
    am::client::SettingsView settings_view{settings.theme, AM_CLIENT_VERSION, AM_REPO_URL,
                                           settings.text_size};
    library.set_settings(&settings_view);
    library.open_screen(settings.screen);
    library.set_time_left(settings.time_left);
    now_playing.set_time_left(settings.time_left);
    library.set_queue_open(settings.queue_open);
    am::client::Screen screen = am::client::kStartScreen;
    // The mini player is over whichever screen is open, and leaves it as it was.
    am::client::MiniWindow mini_window{settings.mini_place, scale};
    am::client::MiniView mini_view{&covers};
    bool switch_window = false; // to the mini player or back, after the frame

    // The daemon's raise_count when the window last came to the front, and
    // its sign_in_page_count when the window last opened the sign-in page.
    std::uint64_t raises_seen = 0;
    std::uint64_t sign_in_pages_seen = 0;

    am::client::DaemonStarter starter{
        options->frame_limit ? am::client::DaemonStarter::Launch{} : [&options] {
            return am::client::start_daemon_beside_us(AM_DAEMON_FILE, options->daemon_name,
                                                      options->vault_service);
        }};

    std::string shown_title = title;
    am::client::FramePacer pacer;
    int frames_drawn = 0;
    bool quit = false;
    am::client::QuitRequest quit_request;

    // Brings the window up to date and draws a frame if the pacer wants one.
    // `settings` with what was picked in the window since.
    const auto chosen_settings = [&] {
        am::client::WindowSettings chosen = settings;
        chosen.theme = settings_view.theme();
        chosen.text_size = settings_view.text_size();
        chosen.albums_sort = albums_view.sort();
        chosen.playlists_sort = library.playlist_sort();
        // Clicked in either view, it's for both.
        chosen.time_left = library.time_left() != settings.time_left ? library.time_left()
                                                                     : now_playing.time_left();
        return chosen;
    };
    const auto update_window = [&](const am::client::PlayerKeys& keys) {
        // A copy, so the connection thread can carry on while this frame is
        // drawn from a state that doesn't change under it.
        am::client::DaemonState state = (*link)->state();
        // Connected and the daemon has said both its play state and what's
        // loaded. Between the two the waiting view stays up, so the window
        // never flashes "stopped, volume 0" or "No song loaded" for a frame.
        const bool connected = state.status == am::client::LinkStatus::Connected &&
                               state.has_playback && state.has_track;
        // Clear the user's cached library and wipe its in-memory tokens as
        // soon as sign-in ends (even while on Now Playing, where Sign out
        // lives), so switching accounts always reloads cleanly.
        if (!connected || !state.has_auth || state.auth != am::common::AuthState::SignedIn) {
            user_library.clear();
        }
        // Search in the user's own store (#199): a song from another one can't
        // be played in full. Asked for after the playlists, which are shown first.
        const am::client::LibraryState in_library = user_library.state();
        if (in_library.status == am::client::LibraryStatus::Ready) {
            user_library.load_storefront();
        }
        catalog_search.set_storefront(in_library.storefront);
        // Signing out clears them, also in a hidden window that draws nothing.
        search_view.follow_sign_in(state);
        searches_keeper.update(search_view.recent());
        if (connected) {
            library.play_when_ready(state, **link);
        }
        const am::client::StartStatus before = starter.status();
        starter.follow(state);
        if (starter.status() != before) {
            pacer.on_event(); // a daemon that ended wakes nothing by itself
        }
        switch (quit_request.follow(state, starter.status().phase)) {
        case am::client::QuitRequest::Step::Nothing:
            break;
        case am::client::QuitRequest::Step::AskDaemon:
            quit_request.asked_with((*link)->quit());
            break;
        case am::client::QuitRequest::Step::CloseWindow:
            quit = true;
            return;
        }
        telemetry.update(state);
        // Every frame, whichever view is shown: a playlist opened and left
        // before the queue is looked at still names the queue's songs.
        queue_view.follow(state);
        am::client::name_unloaded_song(state, queue_view.known());
        // Before a hidden window returns below: the taskbar shows it then too (#622).
        if (std::string now = am::client::title_with_song(state, title); now != shown_title) {
            shown_title = std::move(now);
            SDL_SetWindowTitle(window.get(), shown_title.c_str());
        }
        if (connected) {
            startup.connected(link_started, state, telemetry);
        }
        // The player was clicked in the desktop's media widget (MPRIS Raise,
        // #41): come to the front. On Wayland the compositor decides, and it
        // may only flash the window in the taskbar instead; X11 and Windows
        // usually do as asked.
        if (state.raise_count != raises_seen) {
            raises_seen = state.raise_count;
            if ((SDL_GetWindowFlags(window.get()) & SDL_WINDOW_MINIMIZED) != 0) {
                SDL_RestoreWindow(window.get());
            }
            SDL_RaiseWindow(window.get());
            pacer.on_event();
        }
        // The daemon serves the Apple ID sign-in page this window asked for
        // (#165): open it in the browser, where the password goes to Apple.
        if (state.sign_in_page_count != sign_in_pages_seen) {
            sign_in_pages_seen = state.sign_in_page_count;
            if (!SDL_OpenURL(state.sign_in_page_url.c_str())) {
                std::fprintf(stderr,
                             "am-ui: couldn't open the sign-in page in the browser (%s); "
                             "`amctl auth sign-in` prints its address\n",
                             SDL_GetError());
            }
        }
        // The clock on screen moves once a second while music plays.
        // While a daemon starts, the same tick checks that it hasn't ended.
        // And while the library shows a note, it takes the note away in time.
        // So does the mini player's volume.
        pacer.set_ticking((connected && state.playback == am::common::PlaybackState::Playing) ||
                          (mini_window.on() && mini_view.volume_shown()) ||
                          (connected && !mini_window.on() &&
                           screen == am::client::Screen::Library && library.note_shown()) ||
                          starter.status().phase == am::client::StartStatus::Phase::Starting);
        // The spectrum's bars move on their own, so while they're shown the
        // window draws about 33 frames a second (FramePacer::kSpectrumFrameMs),
        // until nothing plays and they've fallen to rest. Play wakes the
        // window with a state event, which starts it again.
        // --frames draws every frame, as fast as vsync lets it.
        if (options->frame_limit) {
            pacer.set_animating(true);
        } else {
            const bool bars_can_move =
                state.playback == am::common::PlaybackState::Playing ||
                !am::client::spectrum_at_rest(telemetry.snapshot().fft_magnitude_db);
            const bool spectrum_on_screen = !mini_window.on() &&
                                            screen == am::client::Screen::NowPlaying &&
                                            now_playing.spectrum_shown();
            const bool queue_scrolls = !mini_window.on() && screen == am::client::Screen::Library &&
                                       library.queue_open() && queue_view.scrolling();
            pacer.set_animating(connected &&
                                    ((spectrum_on_screen && bars_can_move) || queue_scrolls),
                                am::client::FramePacer::kSpectrumFrameMs);
        }

        constexpr SDL_WindowFlags kNotVisible =
            SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED;
        pacer.set_hidden((SDL_GetWindowFlags(window.get()) & kNotVisible) != 0);
        if (!pacer.should_draw(SDL_GetTicks())) {
            return;
        }

        const am::client::WindowSettings chosen = chosen_settings();
        if (chosen != settings) {
            library.set_time_left(chosen.time_left);
            now_playing.set_time_left(chosen.time_left);
            if (chosen.theme != settings.theme || chosen.text_size != settings.text_size) {
                // Here, between frames, where the style may change.
                am::client::use_theme(chosen.theme);
                am::client::apply_style(scale * am::client::text_factor(chosen.text_size));
            }
            if (settings_folder) {
                if (auto saved =
                        am::client::save_window_changes(*settings_folder, settings, chosen);
                    !saved) {
                    std::fprintf(stderr, "am-ui: couldn't save the settings: %s\n",
                                 saved.error().message().c_str());
                }
            }
            settings = chosen;
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        am::client::restart_tab_after_escape();
        if (am::client::mini_chord_pressed()) {
            switch_window = true;
        }
        if (connected && !mini_window.on() && library.section_pressed(state)) {
            screen = am::client::Screen::Library; // which opens it, in this frame
        }
        if (mini_window.on()) {
            if (connected) {
                library.follow(state);
            }
            if (mini_view.draw(fonts, state, telemetry, **link, keys, connected)) {
                switch_window = true;
            }
        } else if (connected && screen == am::client::Screen::Library) {
            library.draw(fonts, state, telemetry, **link, keys, screen);
            if (library.take_mini_request()) {
                switch_window = true;
            }
        } else if (connected) {
            // The library isn't drawn, so it follows the queue from here: the
            // playlist the now-playing view names goes when the queue changes.
            library.follow(state);
            now_playing.draw(fonts, state, telemetry, **link, keys, screen,
                             library.active_playlist_name());
            if (const auto asked = now_playing.take_shuffle_request()) {
                library.keep_active_playlist(*asked, state);
            }
        } else {
            am::client::draw_waiting_view(fonts, state, starter);
        }
        if ((*link)->sign_outs() != sign_outs_seen) {
            sign_outs_seen = (*link)->sign_outs();
            search_view.clear_recent();
        }
        searches_keeper.update(search_view.recent());
        // After the views asked for their covers, and before the frame is
        // rendered, so no texture it draws is let go of.
        covers.update(*renderer);
        ImGui::Render();

        SDL_SetRenderScale(renderer.get(), io.DisplayFramebufferScale.x,
                           io.DisplayFramebufferScale.y);
        const ImVec4 clear = am::client::palette::kBackground;
        SDL_SetRenderDrawColorFloat(renderer.get(), clear.x, clear.y, clear.z, clear.w);
        SDL_RenderClear(renderer.get());
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer.get());
        SDL_RenderPresent(renderer.get());
        const std::uint64_t drawn_at = SDL_GetTicks();
        pacer.on_frame_drawn(drawn_at);
        const bool page_scrolled = library.take_scrolled();
        const bool queue_scrolled = queue_view.take_scrolled();
        if (albums_view.take_scrolled() || page_scrolled || queue_scrolled) {
            pacer.on_event(); // ImGui only scrolls in the frame after it's asked to
        }
        const bool search_scrolled = search_view.take_scrolled();
        if (search_view.take_focus_asked() || search_scrolled) {
            pacer.on_event(); // the same
        }
        // A cover that got no answer is asked for again by a frame drawn once its
        // wait is over, and with nothing playing no other frame may come (#544).
        std::optional<std::uint64_t> retry_at;
        if (const auto retry = covers.next_retry()) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                *retry - std::chrono::steady_clock::now());
            retry_at =
                drawn_at + static_cast<std::uint64_t>(std::max<std::int64_t>(left.count(), 0));
        }
        pacer.set_wake_at(retry_at);
        startup.frame_presented(connected);

        ++frames_drawn;
        if (options->frame_limit && frames_drawn >= *options->frame_limit) {
            quit = true;
        }
    };

    // While an edge of the window is dragged on Windows, the loop below is
    // stuck in SDL's event call, so this draws instead. Disarmed before
    // `update_window` and the locals it captures go out of scope (#421).
    am::client::WindowDrag drag{window.get(), renderer.get()};
    const auto armed_live_redraw = live_redraw.arm([&] {
        if (drag.should_draw()) {
            pacer.on_event();
            update_window({});
        }
    });

    while (!quit) {
        // Sleep in SDL_WaitEventTimeout until there is an event or the pacer
        // wants a frame. This wait is why an idle window costs almost no CPU.
        const std::int32_t wait = pacer.wait_ms(SDL_GetTicks());
        SDL_Event event;
        bool have_event = wait == 0 ? SDL_PollEvent(&event) : SDL_WaitEventTimeout(&event, wait);
        am::client::PlayerKeys keys;
        while (have_event) {
            const bool players_key =
                event.type == SDL_EVENT_KEY_DOWN && take_player_key(event.key, keys);
            if (event.type == SDL_EVENT_KEY_DOWN && am::client::is_quit_key(event.key)) {
                quit_request.ask();
            }
            if (!players_key) {
                ImGui_ImplSDL3_ProcessEvent(&event);
            }
            if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                quit = true;
            }
            pacer.on_event();
            have_event = SDL_PollEvent(&event);
        }
        if (quit) {
            break;
        }

        drag.ended();
        update_window(keys);
        // Here and not while drawing: it resizes the window, which sends events.
        if (std::exchange(switch_window, false)) {
            mini_window.toggle(window.get(), place);
            ImGui::SetNavCursorVisible(false); // or the player's keys stay ImGui's
            pacer.on_event();
        }
        mini_window.follow(window.get(), place);
    }
    mini_window.follow(window.get(), place);
    // Not after --frames, which is a measurement and not someone's window.
    if (settings_folder && !options->frame_limit) {
        am::client::WindowSettings last = chosen_settings();
        last.place = place;
        if (mini_window.place()) {
            last.mini_place = mini_window.place();
        }
        last.screen = library.screen_to_remember();
        last.queue_open = library.queue_open();
        if (auto saved = am::client::save_window_changes(*settings_folder, settings, last);
            !saved) {
            std::fprintf(stderr, "am-ui: couldn't save where the window was: %s\n",
                         saved.error().message().c_str());
        }
    }
    searches_keeper.flush(search_view.recent());
    // A song just added to a playlist is still on its way to Apple. The window
    // goes at once; its answer doesn't show anywhere any more.
    SDL_HideWindow(window.get());
    if (!options->frame_limit) {
        am::client::tell_daemon_window_closed(**link, starter, std::chrono::seconds{10});
    }
    if (!user_library.wait_for_add(std::chrono::seconds{3})) {
        std::fprintf(stderr, "am-ui: quit before a song was added to a playlist\n");
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const int code = run_window(argc, argv);
    // Everything of ours is closed by now. A search or library read still
    // waiting on the keyring's unlock prompt can't be stopped, so leave
    // without the global destructors that would run under it.
    if (am::client::CatalogSearch::token_reads_under_way() ||
        am::client::UserLibrary::token_reads_under_way()) {
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(code);
    }
    return code;
}
