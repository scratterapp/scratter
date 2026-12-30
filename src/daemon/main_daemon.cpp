// The daemon: plays audio and answers commands until it's told to quit.
//
//   scratterd [--name NAME] [--no-audio | --exclusive] [--tone-length SECONDS]
//             [--tone | --test-film | --clear-film] [--widevine-dir DIR]
//             [--no-sandbox] [--ui PROGRAM] [--vault SERVICE] [--crash-dumps] [--help]
//
//   --name NAME   listen on endpoint NAME and publish telemetry as
//                 NAME_telemetry_v2 (default: the daemon's own name, which is
//                 what am-ui and amctl look for). The tests use it to run a
//                 daemon of their own next to a real one. It also replaces
//                 the product name in the media-keys bus name
//                 (org.mpris.MediaPlayer2.NAME).
//                 Such a daemon doesn't read or keep any settings (below).
//   --no-audio    don't open the sound card. Everything else works; the play
//                 position just doesn't move. For CI machines with no audio.
//   --exclusive   take the sound card for ourselves (WASAPI exclusive mode on
//                 Windows, issue #13; a direct ALSA hw: device on Linux, #7):
//                 no system mixer in between, and no other app can play until
//                 the daemon quits. On Linux it takes the device named by
//                 SCRATTER_ALSA_DEVICE, or else the first one (HDMI last),
//                 and prints which. PipeWire is asked to hand the card over
//                 and takes it back when the daemon quits. If it can't be had
//                 (another program is using it), the daemon says why and
//                 shares the output instead.
//   --tone-length SECONDS
//                 give the tone a length, so it can be seeked in and goes
//                 round to 0 at the end like the films. The tests use it to
//                 check seeking without CEF. Without it the tone has no end,
//                 and a seek on it is refused.
//   --tone        play the 440 Hz test tone from the start. Without this (or
//                 one of the films) the daemon starts stopped with nothing
//                 loaded (#181).
//   --test-film   play Google's Widevine test film through CEF from the start
//                 (cef_host/test_film_page.hpp). Needs a daemon built with
//                 CEF (the linux-cef preset) and an installed Widevine CDM.
//   --clear-film  the same film without encryption: CEF and the audio path as
//                 with --test-film, but no Widevine license needed.
//                 Of --tone, --test-film and --clear-film, the last one given
//                 is what plays.
//   --widevine-dir DIR
//                 the installed Widevine CDM folder, if it isn't in one of the
//                 usual places (src/pal/linux/browser_files.cpp lists them).
//   --no-sandbox  run CEF's subprocesses without Chromium's sandbox, for
//                 machines where it won't start. Only use it to find out
//                 whether the sandbox is the problem.
//   --ui PROGRAM  what to start when the desktop asks to see the player (MPRIS
//                 Raise) and no window is open. Default: the am-ui next to
//                 this daemon. The tests point it at a stand-in.
//   --vault SERVICE
//                 the keyring service the Apple ID sign-in is kept under
//                 (default: the app's own, which amapi uses too). The tests
//                 use one of their own so they never touch a real sign-in.
//   --crash-dumps keep the system's crash dumps, for finding out why a release
//                 build crashed. A dump can hold the sign-in, so a release
//                 build turns them off (#299); a debug build never does.
//   --help, -h    print the options and quit.
//
// Exit codes: 0 after a clean shutdown (Ctrl-C or SIGTERM), 1 if setting
// something up failed, 2 for bad arguments, 3 if a daemon is already running.
//
// The daemon starts stopped with nothing loaded, unless it's asked to play
// from the start: --tone for the tone, or --test-film for a test film played
// by CEF (#166, #181). amctl, the media keys and the desktop's media widget (MPRIS on
// Linux) can pause it and change its volume, and a client can switch between
// the tone and the two films while it runs (LoadTrackReq, `amctl load`). A
// daemon built with CEF starts CEF the first time a film is asked for. The
// films can be seeked in (SeekReq, `amctl seek`, the window's bar, MPRIS);
// the tone only with --tone-length. The daemon keeps a play queue (#129,
// play_queue.hpp): when a song ends the next one plays, and Next and Previous
// (`amctl next`, the media keys) move through it; clients change it song by song
// and shuffle it (QueueReplaceReq and the others, `amctl queue`, `amctl shuffle`). Clicking the
// player in the media widget brings the window to the front, or starts it if none is open (issue
// #41). What plays, the queue and the switches and seeks between items are kept by Playback
// (playback.hpp, #143); run_daemon() wires it to everything else.
//
// The volume, the repeat mode, shuffle and the equalizer are kept across restarts (#385,
// settings.hpp).
//
// Startup, in order:
//
//   1. the reactor, the event loop everything else hangs off
//   2. Ctrl-C/SIGTERM handling, before any other thread exists (see
//      shutdown_signal.hpp for why)
//   3. the IPC listener, which doubles as the "already running?" check
//   4. the audio sink and the audio path between it and the tone, or with
//      --test-film, CEF and the page that feeds the audio path instead
//      (and, on a thread of its own, the Apple ID sign-in from the keyring)
//   5. the telemetry page in shared memory, and the control server
//   6. media keys and the tray icon, which carry on without if the desktop
//      has none
//   7. a timer that keeps the ring buffer topped up and publishes telemetry,
//      every 10 ms while playing and every 250 ms while paused or stopped (a
//      command that changes something publishes it at once), works out the
//      spectrum while a window is connected, and stops the audio output once
//      a pause has faded out, then the reactor runs until a quit signal stops it
//
// Shutdown is the same list backwards, mostly done by destructors.

#include "audio_sink.hpp"
#include "common/app_name.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/sine_generator.hpp"
#include "daemon/audio_engine/spectrum.hpp"
#include "daemon/audio_engine/tone_pacer.hpp"
#include "daemon/browser_host.hpp"
#include "daemon/browser_warm_up.hpp"
#include "daemon/control_server.hpp"
#include "daemon/keyring_errors.hpp"
#include "daemon/page_token.hpp"
#include "daemon/playback.hpp"
#include "daemon/settings.hpp"
#include "daemon/sign_in_sync.hpp"
#include "daemon/tick_deadline.hpp"
#include "daemon/tray_actions.hpp"
#include "daemon/token_reader.hpp"
#include "daemon/token_updater.hpp"
#include "daemon/user_token.hpp"
#include "ipc_channel.hpp"
#include "browser_files.hpp"
#include "crash_dumps.hpp"
#include "media_controls.hpp"
#include "net/token_update.hpp"
#include "process_launch.hpp"
#include "reactor.hpp"
#include "realtime.hpp"
#include "settings_files.hpp"
#include "shm_mapping.hpp"
#include "shutdown_signal.hpp"
#include "tray_icon.hpp"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::audio::AudioPath;
using am::audio::SpectrumAnalyzer;
using am::common::CommandStatus;
using am::common::PlaybackState;
using am::common::TelemetryPage;
using am::common::TelemetrySnapshot;
using am::common::TrackSource;
using am::daemon::is_film;
using am::daemon::uses_page;
using std::chrono::microseconds;

constexpr std::uint32_t kSampleRate = 48000;
// 100 ticks a second: the ring drains 480 frames per tick at 48 kHz, far
// below the 4096 it holds, and the UI gets telemetry about as often as it
// draws a frame.
constexpr auto kTickInterval = 10ms;
// Paused or stopped, nothing moves, so the daemon wakes 4 times a second
// instead of 100. Every wake-up costs a little power, and a daemon that sits
// paused in the background all day shouldn't keep the CPU busy
// (docs/BENCHMARKS.md). A command that starts playback runs the
// tick at once, so play doesn't wait for the slow timer.
constexpr auto kIdleTickInterval = 250ms;

enum ExitCode : int {
    kExitOk = 0,
    kExitSetupFailed = 1,
    kExitBadArguments = 2,
    kExitAlreadyRunning = 3,
};

struct Options {
    std::string name{am::common::kDaemonName};
    std::string media_name{am::common::kAppName};
    bool audio = true;
    bool exclusive = false;                 // --exclusive
    TrackSource source = TrackSource::None; // nothing loaded unless --tone / --*-film (#181)
    microseconds tone_length{0};            // 0: the tone has no end
    std::string ui_program;                 // --ui; empty: am-ui next to the daemon
    std::string vault_service{am::pal::kVaultService}; // --vault
    bool crash_dumps = false;                          // --crash-dumps
    bool help = false;                                 // --help
    am::daemon::BrowserHostOptions cef;
};

// %s is the program's name.
constexpr const char* kUsage =
    "usage: %s [OPTIONS]\n"
    "\n"
    "  --name NAME            the name amctl and am-ui find this daemon by\n"
    "  --no-audio             don't open the sound card\n"
    "  --exclusive            take the sound card for this daemon alone\n"
    "  --tone                 play a 440 Hz test tone from the start\n"
    "  --tone-length SECONDS  give the tone an end\n"
    "  --test-film            play the Widevine test film from the start\n"
    "  --clear-film           the same film without encryption\n"
    "  --widevine-dir DIR     where the Widevine module is installed\n"
    "  --no-sandbox           run the browser without its sandbox, to find a fault\n"
    "  --ui PROGRAM           the window to start when the desktop asks for it\n"
    "  --vault SERVICE        keep the Apple ID sign-in in this keyring entry\n"
    "  --crash-dumps          keep crash dumps in a release build\n"
    "  --help, -h             print this\n";

std::optional<Options> parse_arguments(std::span<char*> args) {
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--name" && i + 1 < args.size()) {
            options.name = args[++i];
            options.media_name = options.name;
        } else if (arg == "--no-audio") {
            options.audio = false;
        } else if (arg == "--exclusive") {
            options.exclusive = true;
        } else if (arg == "--tone-length" && i + 1 < args.size()) {
            const std::string_view text = args[++i];
            unsigned seconds = 0;
            const auto [end, error] =
                std::from_chars(text.data(), text.data() + text.size(), seconds);
            if (error != std::errc{} || end != text.data() + text.size() || seconds == 0) {
                return std::nullopt;
            }
            options.tone_length = std::chrono::seconds{seconds};
        } else if (arg == "--tone") {
            options.source = TrackSource::Tone;
        } else if (arg == "--test-film") {
            options.source = TrackSource::WidevineFilm;
        } else if (arg == "--clear-film") {
            options.source = TrackSource::ClearFilm;
        } else if (arg == "--widevine-dir" && i + 1 < args.size()) {
            options.cef.widevine_dir = args[++i];
        } else if (arg == "--no-sandbox") {
            options.cef.sandbox = false;
        } else if (arg == "--ui" && i + 1 < args.size()) {
            options.ui_program = args[++i];
        } else if (arg == "--vault" && i + 1 < args.size()) {
            options.vault_service = args[++i];
        } else if (arg == "--crash-dumps") {
            options.crash_dumps = true;
        } else if (arg == "--help" || arg == "-h") {
            options.help = true;
            return options;
        } else {
            return std::nullopt;
        }
    }
    return options;
}

// For log lines. What the media widget, amctl and the window show is in
// test_sources.hpp.
const char* title_of(TrackSource source) {
    switch (source) {
    case TrackSource::Tone:
        return "440 Hz test tone";
    case TrackSource::ClearFilm:
        return "Unencrypted test film (Tears of Steel)";
    case TrackSource::WidevineFilm:
        return "Widevine test film (Tears of Steel)";
    case TrackSource::Catalog:
        return "Apple Music song";
    case TrackSource::None:
        return "nothing";
    }
    return "";
}

// The play state is what clients are shown (Playback::state()), not the audio
// path's, which a switch or a seek holds at Stopped or Paused.
TelemetrySnapshot make_snapshot(const AudioPath& audio, const SpectrumAnalyzer& spectrum,
                                const std::optional<am::pal::AudioSink>& sink,
                                const am::daemon::Playback& playback) {
    TelemetrySnapshot s{};
    s.fft_magnitude_db = spectrum.bands();
    s.pts_micros = audio.position_micros();
    s.duration_micros = static_cast<std::uint64_t>(playback.length().count());
    s.ring_buffer_fill_pct = audio.ring_fill();
    s.clock_drift_ppm = audio.drift_ppm();
    s.sample_rate_hz = sink ? audio.sample_rate_hz() : 0;
    s.exclusive_mode_active = sink && sink->mode() == am::pal::OutputMode::Exclusive ? 1 : 0;
    s.playback_state = playback.state();
    s.volume_percent = audio.volume();
    s.repeat_mode = playback.repeat();
    s.shuffle = playback.shuffled() ? 1 : 0;
    return s;
}

// Opens the sound card. With --exclusive it asks for the device to itself
// first, and if that can't be had (another app is playing, the device can't
// do 48 kHz on its own, no sound card is free) it says why and shares it like
// everyone else.
//
// The render callback reads `audio` through the pointer, which run_daemon() fills
// in before the sink starts.
std::expected<am::pal::AudioSink, std::error_code> open_sink(bool exclusive,
                                                             std::unique_ptr<AudioPath>& audio) {
    const am::pal::AudioFormat format{.sample_rate_hz = kSampleRate,
                                      .channels = AudioPath::kChannels};
    auto render = [&audio](std::span<float> out) noexcept { audio->render(out); };
    if (!exclusive) {
        return am::pal::AudioSink::open(format, render);
    }
    auto opened = am::pal::AudioSink::open(format, render, am::pal::OutputMode::Exclusive);
    if (opened) {
        std::fprintf(stderr, "audio output: exclusive\n");
        return opened;
    }
    std::fprintf(stderr, "no exclusive audio output (%s), sharing it instead\n",
                 opened.error().message().c_str());
    return am::pal::AudioSink::open(format, render);
}

// The daemon, from start to "stopped cleanly". main() is below.
int run_daemon(int argc, char** argv) {
    const auto options = parse_arguments(std::span(argv, static_cast<std::size_t>(argc)));
    if (!options) {
        std::fprintf(stderr, kUsage, argv[0]);
        return kExitBadArguments;
    }
    if (options->help) {
        std::printf(kUsage, argv[0]);
        return 0;
    }
#ifdef NDEBUG
    if (!options->crash_dumps) {
        if (const auto off = am::pal::turn_off_crash_dumps();
            !off && off.error() != std::errc::function_not_supported) {
            std::fprintf(stderr, "couldn't turn crash dumps off: %s\n",
                         off.error().message().c_str());
        }
    }
#endif
    const char* name = options->name.c_str();
    // The web view host (#200, #426) doesn't play the test films: they're
    // tools for debugging CEF's audio path. A daemon with no browser at all
    // says so when it tries to start one, as before.
    if (is_film(options->source) && am::daemon::BrowserHost::built_in() &&
        !am::daemon::BrowserHost::plays_films()) {
        std::fprintf(stderr,
                     "this daemon plays through the system's web view, and the test films need "
                     "CEF. Build it with -DAM_WITH_CEF=ON for them (docs/CEF.md)\n");
        return kExitBadArguments;
    }

    // 1. The reactor.
    auto reactor = am::pal::Reactor::create();
    if (!reactor) {
        std::fprintf(stderr, "couldn't start the event loop: %s\n",
                     reactor.error().message().c_str());
        return kExitSetupFailed;
    }

    // 2. Ctrl-C and SIGTERM end the event loop (step 8), and everything
    // below unwinds.
    bool quitting = false;
    auto shutdown = am::pal::ShutdownSignal::watch(*reactor, [&] {
        std::fprintf(stderr, "quitting\n");
        quitting = true;
    });
    if (!shutdown) {
        std::fprintf(stderr, "couldn't catch Ctrl-C: %s\n", shutdown.error().message().c_str());
        return kExitSetupFailed;
    }

    // 3. The listener. Only one daemon can listen on a name.
    auto listener = am::pal::IpcListener::listen(*reactor, options->name);
    if (!listener) {
        if (listener.error() == std::errc::address_in_use) {
            std::fprintf(stderr, "%s is already running\n", name);
            return kExitAlreadyRunning;
        }
        std::fprintf(stderr, "couldn't listen on %s: %s\n", name,
                     listener.error().message().c_str());
        if (listener.error() == std::errc::permission_denied ||
            listener.error() == std::errc::not_a_directory) {
            std::fprintf(stderr, "the folder for the socket ($XDG_RUNTIME_DIR on Linux) must "
                                 "be yours and closed to everyone else (mode 0700)\n");
        }
        return kExitSetupFailed;
    }

    // 4. Audio. The sink's render callback reads `audio` through this
    // pointer, which is filled in before the sink starts. `audio` is declared
    // first so it's destroyed last, after the sink has stopped calling it.
    std::unique_ptr<AudioPath> audio;
    std::optional<am::pal::AudioSink> sink;
    std::uint32_t sample_rate = kSampleRate;
    if (options->audio) {
        auto opened = open_sink(options->exclusive, audio);
        if (!opened) {
            std::fprintf(stderr,
                         "couldn't open the audio output: %s (--no-audio runs without it)\n",
                         opened.error().message().c_str());
            return kExitSetupFailed;
        }
        if (opened->format().channels != AudioPath::kChannels) {
            std::fprintf(stderr, "the audio output gave us %u channels, and only stereo works\n",
                         opened->format().channels);
            return kExitSetupFailed;
        }
        sample_rate = opened->format().sample_rate_hz;
        sink.emplace(std::move(*opened));
    }
    // As full as the browser host's audio needs it (#316, #340): deeper for WebView2.
    audio = std::make_unique<AudioPath>(sample_rate, am::daemon::BrowserHost::audio_target());
    // The volume, the repeat mode, shuffle and the equalizer from last time (#385). Only for the
    // real daemon: one under another name is a test's or a developer's, and starts the same every
    // time.
    std::optional<std::filesystem::path> settings_folder;
    if (options->name == am::common::kDaemonName) {
        if (auto dir = am::pal::settings_dir()) {
            settings_folder = std::move(*dir);
        } else {
            std::fprintf(stderr,
                         "no settings folder (%s); the volume, the repeat mode, shuffle and the "
                         "equalizer won't be remembered\n",
                         dir.error().message().c_str());
        }
    }
    am::daemon::SettingsKeeper settings_keeper(std::move(settings_folder));
    const am::daemon::Settings settings = settings_keeper.load();
    audio->set_volume(settings.volume_percent);
    // The spectrum the window draws (#40), worked out by the tick (step 7)
    // from what render() played. `played` is where the tick empties
    // AudioPath's tap into, made once here so the tick doesn't allocate.
    const auto spectrum = std::make_unique<SpectrumAnalyzer>(sample_rate);
    std::vector<float> played(AudioPath::kTapFrames);
    am::audio::SineGenerator sine(sample_rate);

    // While a film or a song plays, CEF's audio thread fills the ring buffer
    // instead of the tick. CEF starts with the daemon for --test-film or
    // --clear-film, otherwise when a window first connects (warm_up_if_due(),
    // #390) or the first time a client loads a film or a song, whichever
    // comes first, and then stays up until the daemon quits (CEF can't start
    // twice in one process). Declared after `audio` and the sink so it's
    // destroyed before them.
    using Page = am::daemon::BrowserHostOptions::Page;
    std::optional<am::daemon::BrowserHost> cef;
    Page page_open = Page::WidevineFilm; // which page the browser has, or is going to
    auto page_for = [](TrackSource of) {
        return of == TrackSource::Catalog     ? Page::Player
               : of == TrackSource::ClearFilm ? Page::ClearFilm
                                              : Page::WidevineFilm;
    };
    // The developer token, read from the keyring the first time a song plays,
    // on a thread of its own (token_reader.hpp). Its answer, and the player
    // page's events, arrive through the reactor's wake callback (below).
    am::daemon::TokenReader token_reader(*reactor);
    // The Apple ID sign-in (the Music-User-Token, #127), read from the
    // keyring once the sound card runs, also on a thread of its own
    // (user_token.hpp). Clients hear Checking until it's done, then where
    // sign-in stands.
    am::daemon::UserToken user_token(*reactor,
                                     am::daemon::UserToken::keyring(options->vault_service));
    // Whether a sign-in is waiting for the developer token, which the
    // sign-in page needs before MusicKit can sign in.
    bool sign_in_wants_token = false;
    bool updater_asks_keyring_again = false;
    // The clients that asked to sign in, oldest first, each waiting for an
    // address of the sign-in page. The host makes one for each
    // BrowserHost::sign_in() call, in order, so the next one is the front's.
    std::deque<am::daemon::ClientId> sign_in_askers;
    // The station the page can't be asked about before it has the developer token.
    struct StationQuestion {
        std::string id;
        std::uint64_t number;
    };
    std::optional<StationQuestion> station_wants_token;
    // Answers about stations that came just as something else took over the page.
    std::vector<am::daemon::PageEvent> station_answers;
    // Keeps the page's MusicKit signed in or out as the keyring says
    // (sign_in_sync.hpp).
    am::daemon::SignInSync page_sign_in(
        user_token, {.has_page = [&] { return cef.has_value(); },
                     .set_page_token =
                         [&](std::string&& token) { return cef->set_user_token(std::move(token)); },
                     .cancel_sign_in = [&] { cef->cancel_sign_in(); },
                     .sign_in_saved = [&](bool saved) { cef->sign_in_saved(saved); },
                     .forget_waiting =
                         [&] {
                             sign_in_wants_token = false;
                             sign_in_askers.clear();
                         }});
    auto start_cef = [&](TrackSource to) {
        auto options_cef = options->cef;
        options_cef.sample_rate_hz = sample_rate;
        options_cef.page = page_for(to);
        options_cef.daemon_name = options->name;
        options_cef.on_page_event = [&reactor] { reactor->wake(); };
        auto started = am::daemon::BrowserHost::start(options_cef, *audio);
        if (!started) {
            std::fprintf(stderr, "couldn't start the browser: %s\n", started.error().c_str());
            return false;
        }
        cef.emplace(std::move(*started));
        page_open = options_cef.page;
        page_sign_in.new_page();
        // On Windows, CEF has just put Chromium's own Ctrl-C handler in front
        // of ours, and it would end the process without the cleanup below.
        if (auto reclaimed = shutdown->reclaim(); !reclaimed) {
            std::fprintf(stderr, "couldn't take Ctrl-C back from CEF: %s\n",
                         reclaimed.error().message().c_str());
            return false;
        }
        return true;
    };

    // Downloads new developer tokens, in a build that has an address for them (#406).
    std::optional<am::daemon::TokenUpdater> token_updater;
    bool first_check_asked = false;
    // Once the keyring has answered for the sign-in, so the two don't both bring up its password
    // prompt, and never without a keyring, as there's nowhere to save a token.
    auto start_token_updater = [&] {
        using am::common::AuthState;
        const auto source = am::net::built_in_token_source();
        if (!source || token_updater || quitting || user_token.state() == AuthState::Checking ||
            user_token.state() == AuthState::Unavailable) {
            return;
        }
        token_updater.emplace(
            am::daemon::TokenUpdater::Setup{.url = std::string(source->url),
                                            .team_id = std::string(source->team_id),
                                            .vault = am::daemon::TokenUpdater::keyring(),
                                            .asked = std::exchange(first_check_asked, false)},
            [&reactor] { reactor->wake(); });
    };
    am::daemon::PageToken page_token(
        token_reader,
        {.page_has_one = [&] { return cef->has_developer_token(); },
         .set = [&](std::string&& token) { return cef->set_developer_token(std::move(token)); },
         .forget = [&] { cef->forget_developer_token(); },
         .reload_page = [&] { cef->reload_page(); },
         .check_for_update = [&] -> std::optional<std::uint64_t> {
             start_token_updater();
             if (token_updater) {
                 return token_updater->check_now();
             }
             if (am::net::built_in_token_source() &&
                 user_token.state() == am::common::AuthState::Checking) {
                 first_check_asked = true;
                 return 1;
             }
             return std::nullopt;
         }});

    // Filled in by the steps below, and used by what plays (`playback`)
    // once the daemon runs.
    TelemetryPage* telemetry = nullptr;              // step 5
    std::optional<am::daemon::ControlServer> server; // step 5
    std::optional<am::pal::MediaControls> media;     // step 6
    std::optional<am::pal::TrayIcon> tray;           // step 6
    std::function<void()> tick;                      // step 7
    // The sign-in's events from the host: an address of the sign-in page,
    // which goes to the client that asked for it and nobody else, how the
    // sign-in ended (SignInSync::answered()), or a Music-User-Token the player
    // page's MusicKit renewed (SignInSync::renewed()).
    auto is_sign_in_event = [](const am::daemon::PageEvent& event) {
        return event.kind == am::daemon::PageEventKind::SignIn ||
               event.kind == am::daemon::PageEventKind::SignInPage ||
               event.kind == am::daemon::PageEventKind::UserToken;
    };
    auto on_sign_in_event = [&](am::daemon::PageEvent& event) {
        if (event.kind == am::daemon::PageEventKind::UserToken) {
            page_sign_in.renewed(event);
            return;
        }
        if (event.kind != am::daemon::PageEventKind::SignInPage) {
            page_sign_in.answered(event);
            return;
        }
        if (sign_in_askers.empty()) {
            std::fprintf(stderr, "an address of the sign-in page nobody asked for; dropped\n");
        } else {
            const am::daemon::ClientId asker = sign_in_askers.front();
            sign_in_askers.pop_front();
            if (!server->send_sign_in_page(asker, event.text)) {
                std::fprintf(stderr, "the client that asked to sign in has gone; signing in "
                                     "again gives a new address\n");
            }
        }
        am::net::wipe_secret(event.text); // the address holds the page's secret
    };
    // The reactor's one timer runs the tick. Setting it keeps the earlier of
    // the deadline already set and the new one, so a later tick can't push
    // back the zero-ms tick tick_soon asked for (#208).
    am::daemon::TickDeadline tick_deadline;
    auto tick_in = [&](std::chrono::milliseconds delay) {
        const auto set = tick_deadline.want(am::daemon::TickDeadline::Clock::now(), delay);
        if (!set) {
            return;
        }
        auto on_timer = [&tick_deadline, &tick] {
            tick_deadline.clear();
            tick();
        };
        if (!reactor->set_timer(*set, std::move(on_timer))) {
            tick_deadline.clear();
        }
    };
    // What plays, and a switch or a seek on its way (playback.hpp, #143).
    std::optional<am::daemon::Playback> playback;

    // The page follows the audio path's state, which a switch or a seek holds
    // at Stopped or Paused. It only plays while a film or a song is the
    // source; with the tone it stays stopped. The media widget shows what
    // clients are shown, the state a switch or a seek ends in (#190).
    auto sync_outputs = [&] {
        if (cef) {
            cef->set_state(uses_page(playback->source()) && !playback->settling()
                               ? audio->state()
                               : PlaybackState::Stopped);
        }
        if (media) {
            media->set_playback_state(playback->state());
            media->set_volume(audio->volume());
        }
        am::daemon::show_state_on_tray(tray, audio->state());
    };
    auto show_track = [&] { am::daemon::show_track_on(media, tray, *playback); };
    // Every StateChangedEvent the daemon sends itself goes out through here:
    // the telemetry page first, so a client that reads it as soon as the
    // event arrives (`amctl seek` then `amctl status`) sees what changed.
    auto announce_state = [&] {
        telemetry->write(make_snapshot(*audio, *spectrum, sink, *playback));
        server->broadcast_state();
    };
    // Republish telemetry as soon as a command changes something, not just on
    // the next tick, so `amctl pause; amctl status` shows the new state. The
    // media widget hears about it at the same time. Play after a song stopped
    // by itself asks the page for it again (Playback::after_state_change()).
    // It doesn't tick: the timer does, once the request that called this has
    // been answered, so a switch or a seek under way finishes after the ack
    // and not before it (#191, #207).
    auto publish = [&] {
        playback->after_state_change();
        sync_outputs();
        telemetry->write(make_snapshot(*audio, *spectrum, sink, *playback));
        tick_in(std::chrono::milliseconds::zero()); // speeds up or slows down to match
    };
    auto send_song = [&](std::uint64_t catalog_id, std::uint64_t load) {
        cef->load_song(catalog_id, load, playback->next_song_id());
        playback->page_asked();
    };
    // Asks the player page for a song, once it has the developer token. The
    // first song reads the token from the keyring; the page keeps it.
    auto request_song = [&](std::uint64_t catalog_id, std::uint64_t load, bool again) {
        if (again) {
            std::fprintf(stderr, "playing Apple Music song %llu again\n",
                         static_cast<unsigned long long>(catalog_id));
        }
        if (cef->has_developer_token()) {
            page_token.before_song(load, playback->song_plays_on(),
                                   std::chrono::system_clock::now());
            send_song(catalog_id, load);
            return;
        }
        std::fprintf(stderr, "reading the developer token from the keyring\n");
        using Want = am::daemon::TokenReader::Want;
        // on_token() loads the song if this is still its load.
        token_reader.start(load, playback->song_retried() ? Want::NewToken : Want::AnyToken);
    };

    playback.emplace(
        *audio, sine,
        am::daemon::PlaybackSetup{.first = options->source,
                                  .tone_length = options->tone_length,
                                  .has_output = sink.has_value(),
                                  .state = options->source != TrackSource::None
                                               ? PlaybackState::Playing
                                               : PlaybackState::Stopped,
                                  .shuffle_seed = std::random_device{}()},
        am::daemon::PlaybackHooks{
            .prepare_page =
                [&](TrackSource to) {
                    if (!am::daemon::BrowserHost::built_in()) {
                        return CommandStatus::NotSupported;
                    }
                    if (is_film(to) && !am::daemon::BrowserHost::plays_films()) {
                        std::fprintf(stderr,
                                     "can't play the %s: it needs CEF, and this daemon plays "
                                     "through the system's web view\n",
                                     title_of(to));
                        return CommandStatus::NotSupported;
                    }
                    if (!cef) {
                        std::fprintf(stderr, "starting the browser for the %s\n", title_of(to));
                        if (!start_cef(to)) {
                            return CommandStatus::Failed;
                        }
                    }
                    return CommandStatus::Ok;
                },
            // A refused token still counts, so the new song doesn't use it
            // again. The sign-in isn't about the source, so it's still heard.
            .drop_page_events =
                [&] {
                    if (!cef) {
                        return;
                    }
                    for (auto& event : cef->take_page_events()) {
                        if (is_sign_in_event(event)) {
                            on_sign_in_event(event);
                        } else if (event.kind == am::daemon::PageEventKind::Station) {
                            station_answers.push_back(std::move(event));
                        } else {
                            page_token.heard(event);
                        }
                    }
                },
            .show_page =
                [&](TrackSource to) {
                    if (to == TrackSource::Catalog) {
                        page_open = Page::Player;
                        cef->show_player();
                        return;
                    }
                    if (page_open != page_for(to)) {
                        cef->load_film(to == TrackSource::ClearFilm);
                        page_open = page_for(to);
                    }
                },
            .request_song = request_song,
            .next_song_changed =
                [&](std::uint64_t next) {
                    // Without the token the song hasn't been sent yet, and
                    // takes the next one along when it is.
                    if (cef && cef->has_developer_token()) {
                        cef->set_next_song(playback->song_id(), playback->song_load(), next);
                    }
                },
            .find_similar =
                [&](std::uint64_t load) {
                    if (cef) {
                        std::fprintf(stderr, "autoplay: asking for songs like %llu\n",
                                     static_cast<unsigned long long>(playback->song_id()));
                        cef->find_similar(load);
                    }
                },
            .ask_station =
                [&](std::string_view id, std::uint64_t number) {
                    std::fprintf(stderr, "asking for songs of station %.*s\n",
                                 static_cast<int>(id.size()), id.data());
                    if (page_open != Page::Player) { // a film's, from before
                        page_open = Page::Player;
                        cef->show_player();
                    }
                    if (cef->has_developer_token()) {
                        cef->ask_station(id, number);
                        return;
                    }
                    station_wants_token = {.id = std::string(id), .number = number};
                    token_reader.start(playback->song_load()); // and for a song waiting on it
                },
            .drop_station =
                [&](std::uint64_t number) {
                    if (cef) {
                        cef->drop_station(number);
                    }
                },
            .station_done = [&](CommandStatus status) { server->station_result(status); },
            .seek_page =
                [&](microseconds to) {
                    if (cef) {
                        cef->seek(to);
                    }
                },
            .sync_outputs = sync_outputs,
            .tick_soon = [&] { tick_in(std::chrono::milliseconds::zero()); },
            .switched =
                [&] {
                    if (playback->source() == TrackSource::Catalog) {
                        std::fprintf(stderr, "switched to Apple Music song %llu\n",
                                     static_cast<unsigned long long>(playback->song_id()));
                    } else if (playback->source() == TrackSource::None) {
                        std::fprintf(stderr, "the queue is empty, nothing loaded\n");
                    } else {
                        std::fprintf(stderr, "switched to the %s\n", title_of(playback->source()));
                    }
                    show_track();
                    sync_outputs();
                    announce_state();
                    server->broadcast_track();
                },
            .seeked =
                [&] {
                    sync_outputs(); // plays the page again, if it was playing
                    if (media) {
                        media->seeked(
                            microseconds{static_cast<std::int64_t>(audio->position_micros())});
                    }
                    announce_state();
                },
            .stopped_itself =
                [&] {
                    publish();
                    announce_state();
                },
            .reload_page =
                [&] {
                    if (cef) {
                        std::fprintf(stderr, "reloading the player page\n");
                        cef->reload_page();
                    }
                },
            .page_silent =
                [&] {
                    std::fprintf(stderr,
                                 "the player page has said nothing about Apple Music song "
                                 "%llu\n",
                                 static_cast<unsigned long long>(playback->song_id()));
                },
            .problem_changed =
                [&] {
                    if (server) {
                        server->broadcast_problem();
                    }
                },
            .now = [] { return std::chrono::steady_clock::now(); },
            .wall_now = [] { return std::chrono::system_clock::now(); }});

    // A swapped-out page of the ring buffer would make the audio thread wait
    // for the disk. Not fatal if the OS says no, just less safe.
    const bool locked = am::pal::lock_memory(audio->ring_bytes()).has_value();
    if (!locked) {
        std::fprintf(stderr, "warning: couldn't lock the ring buffer in RAM\n");
    }

    if (sink) {
        if (auto started = sink->start(); !started) {
            std::fprintf(stderr, "couldn't start the audio output: %s\n",
                         started.error().message().c_str());
            return kExitSetupFailed;
        }
    }

    user_token.start_reading();
    if (uses_page(playback->source()) && !start_cef(playback->source())) {
        return kExitSetupFailed;
    }

    (void)playback->set_repeat(settings.repeat);
    (void)playback->set_shuffle(settings.shuffle);
    (void)playback->set_autoplay(settings.autoplay);

    // 5. Telemetry. The page is built in place at the start of the shared
    // region; readers map the same bytes read-only.
    const std::string shm_name = options->name + "_telemetry_v2";
    auto shm = am::pal::ShmMapping::create(shm_name, am::common::kTelemetryPageSize);
    if (!shm) {
        std::fprintf(stderr, "couldn't create the telemetry page %s: %s\n", shm_name.c_str(),
                     shm.error().message().c_str());
        return kExitSetupFailed;
    }
    telemetry = std::construct_at(reinterpret_cast<TelemetryPage*>(shm->writable_bytes().data()));
    telemetry->write(make_snapshot(*audio, *spectrum, sink, *playback));

    // Asked for by a client or MPRIS, or by closing the last window. The windows close too, unlike
    // on Ctrl-C.
    auto quit_everything = [&] {
        if (quitting) {
            return;
        }
        std::fprintf(stderr, "quitting (asked to)\n");
        server->broadcast_quit();
        quitting = true;
    };
    server.emplace(
        std::move(*listener), *audio, publish,
        am::daemon::TrackHooks{
            .set_state = [&](PlaybackState wanted) { return playback->set_state(wanted); },
            .state = [&] { return playback->state(); },
            .load = [&](const am::common::LoadTrackBody& item) { return playback->load(item); },
            .current = [&] { return playback->current_track(); },
            .seek = [&](microseconds to) { return playback->seek(to); },
            .replace = [&](const am::common::QueueList& list) { return playback->replace(list); },
            .append =
                [&](std::span<const am::common::QueueItem> items) {
                    return playback->append(items);
                },
            .play_next =
                [&](std::span<const am::common::QueueItem> items) {
                    return playback->play_next(items);
                },
            .remove =
                [&](const am::common::QueueRemoveBody& body) {
                    return playback->remove(body.index, body.revision);
                },
            .move =
                [&](const am::common::QueueMoveBody& body) {
                    return playback->move_item(body.from, body.to, body.revision);
                },
            .clear_queue = [&] { playback->clear_queue(); },
            .play_station = [&](std::string_view id) { return playback->play_station(id); },
            .play_item =
                [&](const am::common::QueuePlayItemBody& body) {
                    return playback->play_from_queue(body.index, body.revision);
                },
            .next =
                [&] {
                    const auto press = playback->press_next();
                    return am::daemon::TrackHooks::NextAnswer{
                        .status = press.status, .at_end = press.at_end, .stopped = press.stopped};
                },
            .previous = [&] { return playback->press_previous(); },
            .set_repeat = [&](am::common::RepeatMode mode) { return playback->set_repeat(mode); },
            .repeat = [&] { return playback->repeat(); },
            .set_autoplay = [&](bool on) { return playback->set_autoplay(on); },
            .autoplay = [&] { return playback->autoplay(); },
            .set_shuffle = [&](bool on) { return playback->set_shuffle(on); },
            .shuffled = [&] { return playback->shuffled(); },
            .queue =
                [&] {
                    return am::daemon::QueueView{.current_index = playback->queue().index(),
                                                 .items = playback->queue().items(),
                                                 .revision = playback->queue().revision()};
                },
            .problem = [&] { return playback->problem(); }},
        am::daemon::AuthHooks{
            .request =
                [&](am::common::AuthAction action, am::daemon::ClientId asker) {
                    using am::common::AuthAction;
                    using am::common::AuthState;
                    using am::common::CommandStatus;
                    using am::daemon::AuthAnswer;
                    switch (action) {
                    case AuthAction::Query:
                        // A keyring that wouldn't open last time may now.
                        (void)user_token.read_again_if_refused();
                        updater_asks_keyring_again = true;
                        return AuthAnswer{.status = CommandStatus::Ok, .answer_now = true};
                    case AuthAction::SignOut: {
                        const auto signed_out = page_sign_in.sign_out();
                        return AuthAnswer{.status = signed_out.status,
                                          .answer_now = signed_out.answer_now};
                    }
                    case AuthAction::SignIn:
                        break;
                    }
                    // The spec's table: signed in already is Ok with nothing
                    // to do, and a sign-in under way gives this asker an
                    // address of its own; still checking, or a keyring that
                    // won't open, can't start one.
                    switch (user_token.state()) {
                    case AuthState::SignedIn:
                        return AuthAnswer{.status = CommandStatus::Ok, .answer_now = true};
                    case AuthState::SigningIn:
                        sign_in_askers.push_back(asker);
                        if (!sign_in_wants_token && cef) { // else on_token() asks for it
                            cef->sign_in();
                        }
                        return AuthAnswer{.status = CommandStatus::Ok, .answer_now = true};
                    case AuthState::Checking:
                    case AuthState::Unavailable:
                        return AuthAnswer{.status = CommandStatus::Failed, .answer_now = false};
                    case AuthState::SignedOut:
                        break;
                    }
                    // The sign-in page is served by CEF (BrowserHost::sign_in())
                    // and opened in the asker's browser, whatever page plays.
                    // Clients hear SigningIn, then how it ended, through
                    // take_from_other_threads(); the asker alone hears the
                    // page's address (on_sign_in_event()).
                    if (!am::daemon::BrowserHost::built_in()) {
                        return AuthAnswer{.status = CommandStatus::NotSupported,
                                          .answer_now = false};
                    }
                    if (!cef) {
                        std::fprintf(stderr, "starting the browser for the Apple ID sign-in\n");
                        if (!start_cef(TrackSource::Catalog)) {
                            return AuthAnswer{.status = CommandStatus::Failed, .answer_now = false};
                        }
                    }
                    if (!user_token.begin_sign_in()) {
                        return AuthAnswer{.status = CommandStatus::Failed, .answer_now = false};
                    }
                    sign_in_askers.assign(1, asker);
                    // MusicKit needs the developer token first: once it's
                    // read, on_token() hands it over, then signs in.
                    if (cef->has_developer_token()) {
                        cef->sign_in();
                    } else {
                        std::fprintf(stderr, "reading the developer token from the keyring\n");
                        sign_in_wants_token = true;
                        token_reader.start(playback->song_load()); // and for a song waiting on it
                    }
                    return AuthAnswer{.status = CommandStatus::Ok, .answer_now = false};
                },
            .current =
                [&] {
                    return am::common::AuthStatusBody{.state = user_token.state(),
                                                      .problem = user_token.problem(),
                                                      .reserved = {}};
                }},
        am::daemon::QuitHooks{.quit = quit_everything, .last_window_closed = [&] {
                                  // The tray icon can open a window again; without one, music
                                  // left playing couldn't be stopped. An icon that Windows isn't
                                  // showing yet, as before Explorer starts, counts too.
                                  if (!tray) {
                                      quit_everything();
                                  }
                              }});

    // MPRIS Raise: bring the open window forward, or start one. A second
    // click while the new window is still starting (it takes a moment to
    // connect) shouldn't start a second window, hence the wait.
    std::optional<std::chrono::steady_clock::time_point> last_launch;
    auto raise_window = [&] {
        if (server->raise_windows() > 0) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (last_launch && now - *last_launch < 5s) {
            return;
        }
        std::filesystem::path program = options->ui_program;
        if (program.empty()) {
            auto dir = am::pal::executable_dir();
            if (!dir) {
                std::fprintf(stderr, "can't find the window program: %s\n",
                             dir.error().message().c_str());
                return;
            }
            program = *dir / AM_UI_NAME;
        }
        // A daemon under another name (--name) tells the window which one to
        // connect to; the default daemon is what am-ui looks for anyway.
        std::vector<std::string> args;
        if (options->name != am::common::kDaemonName) {
            args = {"--name", options->name};
        }
        // The window reads the sign-in from the keyring itself (#283).
        if (options->vault_service != am::pal::kVaultService) {
            args.insert(args.end(), {"--vault", options->vault_service});
        }
        if (auto started = am::pal::launch_ui(*reactor, program, args); !started) {
            std::fprintf(stderr, "couldn't start the window (%s): %s\n", program.string().c_str(),
                         started.error().message().c_str());
            return;
        }
        last_launch = now;
        std::fprintf(stderr, "started the window: %s\n", program.string().c_str());
    };

    // 6. Media keys. A key press works like the same amctl command: change
    // the audio, publish, and tell every connected client.
    auto on_media_key = [&](const am::pal::MediaRequest& request) {
        using Kind = am::pal::MediaRequest::Kind;
        // What a switch or a seek under way ends in, not the audio path's
        // state, which it holds (Playback::state()).
        PlaybackState state = playback->state();
        std::uint8_t volume = audio->volume();
        switch (request.kind) {
        case Kind::Play:
            state = PlaybackState::Playing;
            break;
        case Kind::Pause:
            state = PlaybackState::Paused;
            break;
        case Kind::PlayPause:
            state =
                state == PlaybackState::Playing ? PlaybackState::Paused : PlaybackState::Playing;
            break;
        case Kind::Stop:
            state = PlaybackState::Stopped;
            break;
        case Kind::SetVolume:
            volume = request.volume_percent;
            break;
        case Kind::Seek:
            (void)playback->seek(request.position); // `seeked` tells the widget and the clients
            return;
        case Kind::Next:
            // A switch: `switched` tells the widget and the clients. On the
            // last item, a Stop, published like the Stop key's.
            if (playback->press_next().stopped) {
                publish();
                announce_state();
            }
            return;
        case Kind::Previous:
            (void)playback->press_previous();
            return;
        case Kind::Raise:
            raise_window();
            return;
        case Kind::Quit:
            quit_everything();
            return;
        }
        // A volume change mustn't count as a choice of what plays.
        const bool state_changed = request.kind != Kind::SetVolume && playback->set_state(state);
        if (!state_changed && volume == audio->volume()) {
            return;
        }
        audio->set_volume(volume);
        publish();
        announce_state();
    };
    if (auto opened = am::pal::MediaControls::open(*reactor, on_media_key, options->media_name)) {
        media.emplace(std::move(*opened));
        media->set_volume(audio->volume());
        show_track();
        media->set_playback_state(playback->state());
    } else {
        std::fprintf(stderr, "no media keys: %s\n", opened.error().message().c_str());
    }

    // The tray icon (#319). Its menu goes through the media keys' code
    // above; Quit ends the event loop like Ctrl-C. Shown by default; without
    // one (no tray on this desktop, or Linux, which has none yet) the daemon
    // carries on (tray_actions.hpp).
    am::daemon::keep_tray(
        tray,
        am::pal::TrayIcon::open(*reactor, am::daemon::tray_menu_callback(on_media_key, quitting)),
        *playback, audio->state());

    // 7. The tick. The reactor has one timer, and it fires once, so the tick
    // sets it again each time it runs (tick_in). An earlier deadline already
    // set is kept, which is how publish() brings the next tick forward when
    // playback starts, and why a later tick can't push back a tick_soon.
    //
    // The tick also stops the sink while nothing plays, so PipeWire's audio
    // thread (and the sound card, after a few seconds) can sleep too. It
    // waits until the audio path has faded out (AudioPath::quiet()), so the
    // last thing the sound card got was silence. Play starts it again at
    // once, because publish() asks for a tick.
    bool sink_running = sink.has_value();
    am::audio::TonePacer tone_pacer(sample_rate);
    // Late buffers and dropped frames are glitches you can hear, so the tick
    // says when there are new ones, at most once a second so a bad minute
    // doesn't flood the log. tools/relaunch/relaunch.py reads these lines to
    // tell whether opening and closing the window made the sound skip.
    std::uint64_t late_reported = 0;
    std::uint64_t dropped_reported = 0;
    auto glitch_reported_at = std::chrono::steady_clock::now();
    // When the spectrum was last worked out, and whether the tap has had
    // anything since.
    auto spectrum_at = std::chrono::steady_clock::time_point{};
    bool spectrum_fresh = false;
    tick = [&] {
        // A switch or a seek is done once the old audio has faded out.
        playback->tick();
        // Running and now quiet: stop it. Stopped and no longer quiet: start it.
        if (sink && audio->quiet() == sink_running) {
            sink_running = !sink_running;
            auto changed = sink_running ? sink->start() : sink->stop();
            if (!changed) {
                std::fprintf(stderr, "couldn't %s the audio output: %s\n",
                             sink_running ? "restart" : "pause", changed.error().message().c_str());
            }
        }
        // The tone. While it plays through a sound card it's written at the
        // sample rate by the clock, like a real source (tone_pacer.hpp, #85).
        // Otherwise, and when it starts playing, the ring is filled to the
        // target so play starts at once. Without a sound card nothing reads
        // the ring, so it's just kept at the target.
        if (playback->source() == TrackSource::Tone && !playback->switching() &&
            !playback->seeking()) {
            if (sink && audio->state() == PlaybackState::Playing) {
                const auto now = am::audio::TonePacer::Clock::now();
                if (tone_pacer.running()) {
                    audio->write_tone(sine, tone_pacer.due(now));
                } else {
                    audio->top_up(sine);
                    tone_pacer.start(now);
                }
            } else {
                tone_pacer.stop();
                audio->top_up(sine);
            }
        } else {
            tone_pacer.stop();
        }
        // The spectrum (#40), only while a window is connected to draw it.
        // The tap is emptied every tick, so the history is always the newest
        // audio. Every kUpdateMillis the bands are worked out from it, or
        // fall away when nothing new played (paused, stopped, filling up).
        // With no window, the bars go back to the floor and stay there.
        const auto now = std::chrono::steady_clock::now();
        const std::size_t taken = audio->take_played(played);
        const bool window_open = server->window_count() > 0;
        if (window_open) {
            spectrum->push(std::span(played).first(taken));
            spectrum_fresh = spectrum_fresh || taken > 0;
            if (now - spectrum_at >= std::chrono::milliseconds{SpectrumAnalyzer::kUpdateMillis}) {
                if (spectrum_fresh) {
                    spectrum->analyze();
                } else {
                    spectrum->fall();
                }
                spectrum_fresh = false;
                spectrum_at = now;
            }
        } else if (!spectrum->at_floor()) {
            spectrum->reset();
        }
        telemetry->write(make_snapshot(*audio, *spectrum, sink, *playback));
        const std::uint64_t late = audio->late_buffers();
        const std::uint64_t dropped = audio->dropped_frames();
        if ((late != late_reported || dropped != dropped_reported) &&
            now - glitch_reported_at >= 1s) {
            std::fprintf(stderr, "audio: %llu late audio buffers, %llu frames dropped so far\n",
                         static_cast<unsigned long long>(late),
                         static_cast<unsigned long long>(dropped));
            late_reported = late;
            dropped_reported = dropped;
            glitch_reported_at = now;
        }
        if (media) {
            media->set_position(
                std::chrono::microseconds{static_cast<std::int64_t>(audio->position_micros())});
        }
        // A switch or seek waits for render(), so it ticks fast like playing
        // does. So do the bars after a pause, until they've fallen all the way.
        const bool waiting = playback->switching() || playback->seeking() || playback->settling();
        const bool bars_falling = window_open && !spectrum->at_floor();
        const auto next = audio->state() == PlaybackState::Playing || waiting || bars_falling
                              ? kTickInterval
                              : kIdleTickInterval;
        tick_in(next);
    };
    tick();

    // 8. What arrives from other threads: the developer token (token_reader),
    // the Apple ID sign-in (user_token) and the player page's events
    // (BrowserHost). All of them wake the reactor, and this runs on its thread.
    auto on_token = [&](am::daemon::TokenReader::Result read, bool checked_for_update) {
        // For the song playing now, or for one a switch is on its way to: a
        // token that lands while a song-to-song switch fades out is kept, and
        // the end of the switch then finds it rather than reading the keyring (and
        // maybe asking for its password) a second time.
        const bool for_this_song = cef && playback->source() == TrackSource::Catalog &&
                                   !playback->switching() && read.request != 0 &&
                                   read.request == playback->song_load();
        const bool for_next_song =
            cef && playback->switching() && playback->heading_to() == TrackSource::Catalog;
        // Or for a sign-in, whose page needs it as much as a song does.
        const bool for_sign_in = cef && std::exchange(sign_in_wants_token, false) &&
                                 user_token.state() == am::common::AuthState::SigningIn;
        auto station = std::exchange(station_wants_token, std::nullopt);
        if (station && !playback->asks_station(station->number)) {
            station.reset(); // a sign-out or something newer took its place meanwhile
        }
        const bool wanted = (for_this_song || for_next_song || for_sign_in || station) &&
                            !cef->has_developer_token();
        if (read.token || !read.token.error().keyring_shut()) {
            (void)user_token.read_again_if_refused(); // the keyring is open now
        }
        if (wanted && !checked_for_update) {
            auto found = page_token.found(std::move(read), std::chrono::system_clock::now());
            if (!found) {
                sign_in_wants_token = for_sign_in;
                station_wants_token = std::move(station);
                if (for_this_song) {
                    playback->song_waits_for_token();
                }
                return;
            }
            read = std::move(*found);
        }
        // A sign-in goes on once the host has the developer token (this one,
        // or one a song read meanwhile), with an address for each client that
        // asked meanwhile, and can't without it.
        auto go_on_with_the_rest = [&] {
            if (station && cef->has_developer_token()) {
                cef->ask_station(station->id, station->number);
            } else if (station) {
                (void)playback->take_station({}); // no answer to wait for
            }
            if (!for_sign_in) {
                return;
            }
            if (!cef->has_developer_token()) {
                sign_in_askers.clear();
                user_token.end_sign_in(am::common::AuthProblem::SignInFailed);
                return;
            }
            for (std::size_t i = 0; i < sign_in_askers.size(); ++i) {
                cef->sign_in();
            }
        };
        if (!read.token) {
            std::fprintf(stderr, "can't %s: %s\n",
                         for_sign_in ? "sign in"
                         : station   ? "play the station"
                                     : "play the song",
                         read.token.error().why.c_str());
            // A sign-in can have taken over the song's wait.
            const bool still_waits =
                playback->problem() == am::common::PlaybackProblem::GettingAccess;
            if ((wanted && for_this_song) || still_waits) {
                playback->stop_song(read.token.error().problem);
            }
            go_on_with_the_rest();
            return;
        }
        if (!wanted) {
            am::net::wipe_secret(*read.token); // nobody wants a song any more, or the page has one
            go_on_with_the_rest();
            return;
        }
        // The song on its way out can still fail with the last token.
        const std::uint64_t first_load = playback->song_load() + (for_next_song ? 1 : 0);
        if (!page_token.give(std::move(*read.token), first_load)) {
            if (for_this_song) {
                playback
                    ->stop_song(); // the host said why; amLoad() without amConfigure() can't play
            }
            go_on_with_the_rest();
            return;
        }
        if (for_this_song) {
            send_song(playback->song_id(), playback->song_load());
        }
        go_on_with_the_rest();
    };
    auto take_token_updates = [&] {
        std::vector<am::daemon::TokenUpdater::Checked> checks;
        if (token_updater) {
            checks = token_updater->take_checked();
        } else if (first_check_asked && user_token.state() == am::common::AuthState::Unavailable) {
            first_check_asked = false;
            am::daemon::TokenUpdater::Checked& none = checks.emplace_back(); // there won't be one
            none.number = 1;
            none.problem = am::daemon::keyring_problem(user_token.problem());
        }
        const auto now = std::chrono::system_clock::now();
        const bool works = !checks.empty() && checks.back().token_works;
        const bool keyring_opened = !checks.empty() && checks.back().keyring_opened;
        if (auto read = page_token.updated(std::move(checks), now)) {
            on_token(std::move(*read), true);
        }
        if (works) {
            playback->token_is_fine(keyring_opened);
        }
        playback->let_page_play_on(page_token.page_may_play_on(now));
    };
    auto on_page_event = [&](am::daemon::PageEvent& event) {
        using am::daemon::PageVerdict;
        if (is_sign_in_event(event)) {
            on_sign_in_event(event); // whatever plays, and during a switch too
            return;
        }
        playback->page_heard();
        // A refused token is refused for every song, so it counts even
        // during a switch, when the page still speaks for the source on its
        // way out.
        page_token.heard(event);
        switch (playback->judge(event)) {
        case PageVerdict::Ignore:
            return; // the host logged it
        case PageVerdict::TakeTrack:
            std::fprintf(stderr, "playing \"%s\" by %s%s\n", event.track.title.c_str(),
                         event.track.artist.c_str(),
                         event.track.preview ? " (a 30-second preview: nobody has signed in "
                                               "with an Apple ID yet)"
                                             : "");
            playback->take_song(std::move(event.track));
            show_track();
            server->broadcast_track();
            publish();
            return;
        case PageVerdict::PlayNext:
            playback->song_ended();
            return;
        case PageVerdict::Skip:
            std::fprintf(stderr, "skipping Apple Music song %llu: it can't play here\n",
                         static_cast<unsigned long long>(playback->song_id()));
            playback->next_or_stop();
            return;
        case PageVerdict::Retry:
            std::fprintf(stderr,
                         "Apple Music song %llu failed; loading the "
                         "page again and trying once more\n",
                         static_cast<unsigned long long>(playback->song_id()));
            playback->retry_song();
            return;
        case PageVerdict::Stop:
            playback->stop_song(am::daemon::problem_of(event.error));
            return;
        case PageVerdict::TakeStation:
            if (const std::size_t added = playback->take_station(event.songs); added > 0) {
                std::fprintf(stderr, "station: added %zu songs to the queue\n", added);
                server->broadcast_queue();
            }
            return;
        case PageVerdict::WaitForConnection:
            if (playback->state() == PlaybackState::Playing) {
                std::fprintf(stderr,
                             "no connection; trying Apple Music song %llu again every %lld s for "
                             "%lld minutes\n",
                             static_cast<unsigned long long>(playback->song_id()),
                             static_cast<long long>(am::daemon::kReconnectEvery.count()),
                             static_cast<long long>(am::daemon::kReconnectLimit.count()));
            }
            playback->wait_for_connection();
            return;
        case PageVerdict::AddSimilar:
            if (const std::size_t added = playback->add_similar(event.songs); added > 0) {
                std::fprintf(stderr, "autoplay: added %zu songs to the queue\n", added);
                server->broadcast_queue();
            }
            return;
        }
    };
    // They're picked up after every pass of the event loop rather than in
    // the reactor's wake callback: on Windows that belongs to ShutdownSignal
    // (shutdown_signal.hpp). Their wake() still ends the pass that's waiting.
    auto take_from_other_threads = [&] {
        if (auto read = token_reader.take()) {
            on_token(std::move(*read), false);
        }
        for (auto& event : std::exchange(station_answers, {})) {
            on_page_event(event);
        }
        take_token_updates();
        if (cef) {
            for (auto& event : cef->take_page_events()) {
                on_page_event(event);
            }
        }
        // After the page's events, so a sign-in they ended is heard in this
        // pass. The page is synced every pass (a no-op when it's up to date).
        if (user_token.take_finished()) {
            server->broadcast_auth();
        }
        // A song the page loaded before a sign-in plays as a preview until
        // it's loaded again in full (#163); signing out stops an active song
        // instead of letting a full track play on (#263).
        using PlaybackAction = am::daemon::PageAuthStep::PlaybackAction;
        if (const PlaybackAction action = page_sign_in.sync(); action == PlaybackAction::SignedIn) {
            const bool was_switching = playback->switching();
            if (playback->on_signed_in() != CommandStatus::Ok) {
                std::fprintf(stderr, "couldn't load Apple Music song %llu again after signing in\n",
                             static_cast<unsigned long long>(playback->song_id()));
            } else if (!was_switching && playback->switching()) {
                std::fprintf(stderr, "loading Apple Music song %llu again to play it in full\n",
                             static_cast<unsigned long long>(playback->song_id()));
            }
        } else if (action == PlaybackAction::SignedOut && playback->on_signed_out()) {
            std::fprintf(stderr, "stopping Apple Music playback after sign-out\n");
        }
    };

    // Once a window connects, the browser starts on the player page ahead of
    // the first song, and the page starts Widevine's CDM, so the first song
    // waits for neither (browser_warm_up.hpp, #390). Nothing goes to Apple:
    // the developer token is still read at the first song. Like the first
    // song's start, it blocks this thread until the browser is up. If it
    // fails, the first song starts the browser as before (prepare_page).
    am::daemon::BrowserWarmUp warm_up;
    auto warm_up_if_due = [&] {
        const bool due = warm_up.due(am::daemon::BrowserHost::built_in() && !quitting,
                                     server->window_count() > 0, cef.has_value());
        if (due && !start_cef(TrackSource::Catalog)) {
            std::fprintf(stderr, "couldn't start the browser ahead of the first song, which "
                                 "starts it then\n");
        }
    };

    auto update_tokens = [&] {
        start_token_updater();
        if (token_updater && std::exchange(updater_asks_keyring_again, false)) {
            token_updater->ask_keyring_again();
        }
    };

    if (playback->source() == TrackSource::None) {
        std::fprintf(stderr, "%s: stopped, nothing loaded, listening as %s. Ctrl-C quits.\n",
                     am::common::kDaemonName.data(), name);
    } else {
        const char* doing = sink ? "playing" : "pretending to play (--no-audio)";
        std::fprintf(stderr, "%s: %s the %s at %u Hz, listening as %s. Ctrl-C quits.\n",
                     am::common::kDaemonName.data(), doing, title_of(playback->source()),
                     sample_rate, name);
    }

    server->set_equalizer({.on = std::uint8_t{settings.equalizer_on},
                           .reserved = 0,
                           .gains = settings.equalizer_gains,
                           .reserved_tail = {}});
    auto current_settings = [&] {
        return am::daemon::Settings{.volume_percent = audio->volume(),
                                    .repeat = playback->repeat(),
                                    .shuffle = playback->shuffled(),
                                    .autoplay = playback->autoplay(),
                                    .equalizer_on = server->equalizer().on != 0,
                                    .equalizer_gains = server->equalizer().gains};
    };

    // run() with a look at the other threads after each pass. The timeout
    // only bounds a pass: wake(), the tick's timer and Ctrl-C all end one.
    std::expected<void, std::error_code> ran;
    while (!quitting && ran) {
        ran = reactor->run_once(kIdleTickInterval);
        take_from_other_threads();
        warm_up_if_due();
        update_tokens();
        settings_keeper.update(current_settings(), am::daemon::SettingsKeeper::Clock::now());
    }
    // A change made just before quitting.
    settings_keeper.update(current_settings(), am::daemon::SettingsKeeper::Clock::now());
    settings_keeper.flush();

    // Shutdown. Stop the audio first so nothing touches the ring buffer
    // while it's unlocked and freed; the destructors do the rest (the
    // socket file and the shared-memory name are removed).
    reactor->cancel_timer();
    media.reset(); // the player leaves the desktop's media widget
    tray.reset();  // and the icon leaves the tray
    cef.reset();   // closes the page and shuts CEF down, so nothing writes to the ring
    if (sink) {
        (void)sink->stop();
    }
    token_updater.reset(); // after the sound, in case it takes a moment
    if (locked) {
        (void)am::pal::unlock_memory(audio->ring_bytes());
    }
    telemetry->write(TelemetrySnapshot{}); // anyone still mapped sees Stopped
    // The page goes before the server gives up the daemon's name: a daemon that
    // starts then makes a page of its own under the same name (#621).
    telemetry = nullptr;
    *shm = {};
    // Their hooks point at lambdas declared after them, which go first.
    server.reset();
    playback.reset();

    if (!ran) {
        std::fprintf(stderr, "the event loop failed: %s\n", ran.error().message().c_str());
        return kExitSetupFailed;
    }
    std::fprintf(stderr, "stopped cleanly, %llu late audio buffers, %llu frames dropped\n",
                 static_cast<unsigned long long>(audio->late_buffers()),
                 static_cast<unsigned long long>(audio->dropped_frames()));
    return kExitOk;
}

} // namespace

int main(int argc, char** argv) {
    const int code = run_daemon(argc, argv);
    // Everything of ours is closed and cleaned up by now. A keyring read
    // still waiting on a password prompt, or a download on DNS, can't be stopped, so leave without
    // the global destructors that would run under it (token_reader.hpp,
    // user_token.hpp, token_updater.hpp).
    if (am::daemon::TokenReader::reads_under_way() || am::daemon::UserToken::calls_under_way() ||
        am::daemon::TokenUpdater::thread_under_way()) {
        std::fprintf(stderr, "not waiting for the keyring or the network\n");
        std::fflush(stderr);
        std::_Exit(code);
    }
    return code;
}
