// The daemon: plays audio and answers commands until it's told to quit.
//
//   scratterd [--name NAME] [--no-audio | --exclusive] [--tone-length SECONDS]
//             [--test-film | --clear-film] [--widevine-dir DIR] [--no-sandbox]
//             [--ui PROGRAM] [--vault SERVICE]
//
//   --name NAME   listen on endpoint NAME and publish telemetry as
//                 NAME_telemetry_v2 (default: the daemon's own name, which is
//                 what am-ui and amctl look for). The tests use it to run a
//                 daemon of their own next to a real one. It also replaces
//                 the product name in the media-keys bus name
//                 (org.mpris.MediaPlayer2.NAME).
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
//   --test-film   play Google's Widevine test film through CEF instead of the
//                 tone (cef_host/test_film_page.hpp). Needs a daemon built with
//                 CEF (the linux-cef preset) and an installed Widevine CDM.
//   --clear-film  the same film without encryption: CEF and the audio path as
//                 with --test-film, but no Widevine license needed.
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
//
// Exit codes: 0 after a clean shutdown (Ctrl-C or SIGTERM), 1 if setting
// something up failed, 2 for bad arguments, 3 if a daemon is already running.
//
// Until Apple Music arrives (issue #4) the "music" is a 440 Hz tone, or with
// --test-film a test film played by CEF, and it starts playing as soon as the
// daemon does. amctl, the media keys and the desktop's media widget (MPRIS on
// Linux) can pause it and change its volume, and a client can switch between
// the tone and the two films while it runs (LoadTrackReq, `amctl load`). A
// daemon built with CEF starts CEF the first time a film is asked for. The
// films can be seeked in (SeekReq, `amctl seek`, the window's bar, MPRIS);
// the tone only with --tone-length. The daemon keeps a play queue (#129,
// play_queue.hpp): when a song ends the next one plays, and Next and Previous
// (QueueReplaceReq and the others, `amctl queue`, `amctl next`, the media
// keys) move through it. Clicking the player in the media widget brings the
// window to the front, or starts it if none is open (issue #41).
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
//   6. media keys, which carry on without if the desktop has none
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
#include "daemon/cef_host/cef_host.hpp"
#include "daemon/cef_host/test_film_page.hpp"
#include "daemon/control_server.hpp"
#include "daemon/play_queue.hpp"
#include "daemon/song_info.hpp"
#include "daemon/test_sources.hpp"
#include "daemon/token_reader.hpp"
#include "daemon/user_token.hpp"
#include "ipc_channel.hpp"
#include "browser_files.hpp"
#include "media_controls.hpp"
#include "process_launch.hpp"
#include "reactor.hpp"
#include "realtime.hpp"
#include "shm_mapping.hpp"
#include "shutdown_signal.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::audio::AudioPath;
using am::audio::SpectrumAnalyzer;
using am::common::PlaybackState;
using am::common::TelemetryPage;
using am::common::TelemetrySnapshot;
using am::common::TrackSource;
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
    bool exclusive = false;                            // --exclusive
    TrackSource source = TrackSource::Tone;            // what plays first
    microseconds tone_length{0};                       // 0: the tone has no end
    std::string ui_program;                            // --ui; empty: am-ui next to the daemon
    std::string vault_service{am::pal::kVaultService}; // --vault
    am::daemon::CefHostOptions cef;
};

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
        } else {
            return std::nullopt;
        }
    }
    return options;
}

bool is_film(TrackSource source) {
    return source == TrackSource::ClearFilm || source == TrackSource::WidevineFilm;
}

// Whether CEF's page plays `source` (a film or a song), rather than the tick
// (the tone).
bool uses_page(TrackSource source) { return source != TrackSource::Tone; }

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
    }
    return "";
}

std::uint64_t frames_in(microseconds time, std::uint32_t sample_rate) {
    return static_cast<std::uint64_t>(time.count()) * sample_rate / 1'000'000;
}

TelemetrySnapshot make_snapshot(const AudioPath& audio, const SpectrumAnalyzer& spectrum,
                                const std::optional<am::pal::AudioSink>& sink,
                                microseconds length) {
    TelemetrySnapshot s{};
    s.fft_magnitude_db = spectrum.bands();
    s.pts_micros = audio.position_micros();
    s.duration_micros = static_cast<std::uint64_t>(length.count());
    s.ring_buffer_fill_pct = audio.ring_fill();
    s.clock_drift_ppm = audio.drift_ppm();
    s.sample_rate_hz = sink ? audio.sample_rate_hz() : 0;
    s.exclusive_mode_active = sink && sink->mode() == am::pal::OutputMode::Exclusive ? 1 : 0;
    s.playback_state = audio.state();
    s.volume_percent = audio.volume();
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
        std::fprintf(stderr,
                     "usage: %s [--name NAME] [--no-audio | --exclusive] [--tone-length SECONDS] "
                     "[--test-film | --clear-film] [--widevine-dir DIR] [--no-sandbox] "
                     "[--ui PROGRAM]\n",
                     argv[0]);
        return kExitBadArguments;
    }
    const char* name = options->name.c_str();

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
    audio = std::make_unique<AudioPath>(sample_rate);
    // The spectrum the window draws (#40), worked out by the tick (step 7)
    // from what render() played. `played` is where the tick empties
    // AudioPath's tap into, made once here so the tick doesn't allocate.
    const auto spectrum = std::make_unique<SpectrumAnalyzer>(sample_rate);
    std::vector<float> played(AudioPath::kTapFrames);
    am::audio::SineGenerator sine(sample_rate);
    TrackSource source = options->source; // what plays now; LoadTrackReq changes it
    // The play queue (#129). It starts as the source the daemon started with.
    // queue.index() is the item that plays, or that a switch under way is
    // going to; `playing_index` is the one in place now, for the
    // TrackChangedEvent. It's empty from a replace (or a load) until its
    // switch is done: what still plays then isn't an item of the new queue,
    // and its old index could point past the new queue's end.
    am::daemon::PlayQueue queue(
        am::common::QueueItem{.catalog_id = 0, .source = source, .reserved = {}});
    std::optional<std::size_t> playing_index = 0;
    // The song, when source is Catalog: its catalog id, and what the player
    // page said about it (am:track), once it has. Until then `song` is for
    // another id, or empty (song_info.hpp).
    std::uint64_t song_id = 0;
    am::daemon::PageTrack song;
    // Set when a song stopped by itself (it ended, or couldn't play) rather
    // than because someone asked. Loading the next song then plays it instead
    // of carrying over that Stopped. Playing clears it (publish()), as does
    // loading something else.
    bool song_stopped_itself = false;
    // How long a source is. The films loop, and so does a tone with a
    // length. A song's length is 0, "not known", until the page says, and a
    // preview's is no more than 30 seconds (song_length()).
    auto length_of = [&](TrackSource of) {
        if (of == TrackSource::Catalog) {
            return song.catalog_id == song_id ? am::daemon::song_length(song) : microseconds{0};
        }
        return is_film(of) ? microseconds{am::daemon::kTestFilmLength} : options->tone_length;
    };
    // The position bar's length for what plays now. A song doesn't loop: its
    // position stays at the end until the page says it's over.
    auto set_audio_length = [&] {
        audio->set_length_frames(frames_in(length_of(source), sample_rate),
                                 source == TrackSource::Catalog ? am::audio::AtTheEnd::Hold
                                                                : am::audio::AtTheEnd::Loop);
    };
    set_audio_length();
    if (!uses_page(source)) {
        audio->top_up(sine); // full before the first callback asks for anything
    }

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

    // While a film or a song plays, CEF's audio thread fills the ring buffer
    // instead of the tick. CEF starts with the daemon for --test-film or
    // --clear-film, otherwise the first time a client loads a film or a song,
    // and then stays up until the daemon quits (CEF can't start twice in one
    // process). Declared after `audio` and the sink so it's destroyed before
    // them.
    using Page = am::daemon::CefHostOptions::Page;
    std::optional<am::daemon::CefHost> cef;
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
    // keyring at once, also on a thread of its own (user_token.hpp). Clients
    // hear Checking until it's done, then where sign-in stands.
    am::daemon::UserToken user_token(*reactor,
                                     am::daemon::UserToken::keyring(options->vault_service));
    user_token.start_reading();
    // The player page signs MusicKit in with the keyring's Music-User-Token,
    // or signs it out: the keyring decides, not what MusicKit kept in the
    // browser profile. Handed over whenever where sign-in stands has settled
    // on something new, and when CEF starts; not while it's still being
    // checked or a sign-in is under way, which would sign the page out in
    // the middle of it.
    std::optional<am::common::AuthState> page_auth; // what the page was last given
    auto sync_user_token = [&] {
        using am::common::AuthState;
        const AuthState now = user_token.state();
        if (!cef || now == AuthState::Checking || now == AuthState::SigningIn || page_auth == now) {
            return;
        }
        page_auth = now;
        std::string token = now == AuthState::SignedIn ? user_token.token() : std::string{};
        (void)cef->set_user_token(std::move(token)); // wipes the copy; the host says if it refused
    };
    // Whether a sign-in is waiting for the developer token, which the player
    // page needs before MusicKit can sign in.
    bool sign_in_wants_token = false;
    auto start_cef = [&](TrackSource to) {
        auto options_cef = options->cef;
        options_cef.sample_rate_hz = sample_rate;
        options_cef.page = page_for(to);
        options_cef.on_page_event = [&reactor] { reactor->wake(); };
        auto started = am::daemon::CefHost::start(options_cef, *audio);
        if (!started) {
            std::fprintf(stderr, "couldn't start CEF: %s\n", started.error().c_str());
            return false;
        }
        cef.emplace(std::move(*started));
        page_open = options_cef.page;
        page_auth.reset();
        sync_user_token();
        // On Windows, CEF has just put Chromium's own Ctrl-C handler in front
        // of ours, and it would end the process without the cleanup below.
        if (auto reclaimed = shutdown->reclaim(); !reclaimed) {
            std::fprintf(stderr, "couldn't take Ctrl-C back from CEF: %s\n",
                         reclaimed.error().message().c_str());
            return false;
        }
        return true;
    };
    if (uses_page(source) && !start_cef(source)) {
        return kExitSetupFailed;
    }

    // 5. Telemetry. The page is built in place at the start of the shared
    // region; readers map the same bytes read-only.
    const std::string shm_name = options->name + "_telemetry_v2";
    auto shm = am::pal::ShmMapping::create(shm_name, am::common::kTelemetryPageSize);
    if (!shm) {
        std::fprintf(stderr, "couldn't create the telemetry page %s: %s\n", shm_name.c_str(),
                     shm.error().message().c_str());
        return kExitSetupFailed;
    }
    TelemetryPage* telemetry =
        std::construct_at(reinterpret_cast<TelemetryPage*>(shm->writable_bytes().data()));
    telemetry->write(make_snapshot(*audio, *spectrum, sink, length_of(source)));

    // Republish telemetry as soon as a command changes something, not just on
    // the next tick, so `amctl pause; amctl status` shows the new state. The
    // media widget hears about it at the same time.
    std::optional<am::pal::MediaControls> media;
    std::function<void()> tick; // step 7
    // The page and the media widget follow the audio path's state. The page
    // only plays while a film or a song is the source; with the tone it stays
    // stopped.
    auto sync_outputs = [&] {
        if (cef) {
            cef->set_state(uses_page(source) ? audio->state() : PlaybackState::Stopped);
        }
        if (media) {
            media->set_playback_state(audio->state());
            media->set_volume(audio->volume());
        }
    };

    // Switching sources (LoadTrackReq). The old source fades out and the
    // audio path throws its audio away, as for a Stop. Then the ring buffer
    // changes producer, and the new source starts in the play state the old
    // one had. The fade-out takes a tick or two, so the tick finishes the
    // switch (finish_switch below) once the audio path is quiet().
    struct Switch {
        TrackSource to;
        std::uint64_t catalog_id; // for a song
        std::size_t queue_index;  // which item of the queue it is
        PlaybackState resume;
    };
    std::optional<Switch> switching;

    // Asks the player page for the song, once it has the developer token.
    // The first song reads the token from the keyring; the page keeps it.
    auto request_song = [&] {
        if (cef->has_developer_token()) {
            cef->load_song(song_id);
            return;
        }
        std::fprintf(stderr, "reading the developer token from the keyring\n");
        token_reader.start(song_id);
    };

    // Play after a song stopped by itself (it ended, the token was missing or
    // refused, it couldn't play) asks the page for it again, and reads the
    // keyring again if the token was the trouble. Play alone would only tell
    // the page to play a song it no longer has, and clients would see
    // Playing with nothing to hear.
    //
    // The flag only goes once the player plays: a volume change, a pause or
    // a seek while stopped mustn't make the next Play forget the song is gone. The
    // song starts again from 0, so the position does too, wherever a seek
    // since the stop left it. The ring needs no discard(): render() emptied
    // it once the stop had faded out, and the page wrote nothing while
    // stopped.
    auto publish = [&] {
        const bool replay = song_stopped_itself && cef && source == TrackSource::Catalog &&
                            !switching && audio->state() == PlaybackState::Playing;
        if (audio->state() == PlaybackState::Playing) {
            song_stopped_itself = false;
        }
        if (replay) {
            std::fprintf(stderr, "playing Apple Music song %llu again\n",
                         static_cast<unsigned long long>(song_id));
            audio->set_position_frames(0);
            request_song();
        }
        sync_outputs();
        tick(); // publishes telemetry, and speeds up or slows down to match the new state
    };

    // A seek under way; see `seek` below.
    struct Seek {
        microseconds to;
        PlaybackState resume;
    };
    std::optional<Seek> seeking;

    // Apple refused the developer token: read the keyring again next time, in
    // case a new one has been imported.
    auto forget_refused_token = [&](const am::daemon::PageEvent& event) {
        if (event.kind != am::daemon::PageEventKind::Error ||
            event.error != am::daemon::PageError::Token || !cef->has_developer_token()) {
            return;
        }
        cef->forget_developer_token();
        std::fprintf(stderr, "Apple refused the developer token; sign a new one and "
                             "import it with `amapi token import`\n");
    };

    // How the Apple ID sign-in ended, as the page said (am:sign-in), or the
    // host when the page went away first. One that nobody is waiting for
    // (signed out meanwhile, or a second answer) is dropped by user_token.
    auto on_sign_in = [&](am::daemon::PageEvent& event) {
        using am::common::AuthProblem;
        using am::daemon::PageSignIn;
        sign_in_wants_token = false;
        switch (event.sign_in) {
        case PageSignIn::SignedIn:
            // MusicKit holds this token now; if the keyring won't keep it,
            // the page has to hear SignedOut again to forget it.
            page_auth.reset();
            if (user_token.save_sign_in(std::move(event.user_token))) { // wipes it either way
                std::fprintf(stderr, "saving the Apple ID sign-in in the keyring\n");
            }
            return;
        case PageSignIn::Cancelled:
            user_token.end_sign_in(AuthProblem::SignInCancelled);
            return;
        case PageSignIn::Failed:
            if (!event.text.empty()) {
                std::fprintf(stderr, "the sign-in failed: %s\n", event.text.c_str());
            }
            user_token.end_sign_in(AuthProblem::SignInFailed);
            return;
        }
    };

    // Starts the switch to `item`, item `index` of the queue. The callers
    // below change the queue only once this says Ok.
    auto start_switch = [&](const am::common::QueueItem& item, std::size_t index) {
        const TrackSource to = item.source;
        if (uses_page(to) && !am::daemon::CefHost::built_in()) {
            return am::common::CommandStatus::NotSupported;
        }
        if (uses_page(to) && !cef) {
            std::fprintf(stderr, "starting CEF for the %s\n", title_of(to));
            if (!start_cef(to)) {
                return am::common::CommandStatus::Failed;
            }
        }
        // A second load during a switch keeps the first one's play state, and
        // a load during a seek the state from before the seek. The seek is
        // dropped: the new source starts at 0.
        PlaybackState resume = switching ? switching->resume
                               : seeking ? seeking->resume
                                         : audio->state();
        // A song that stopped by itself (it ended, or the page couldn't play
        // it) wasn't stopped by anyone: whatever comes next plays.
        if (song_stopped_itself && resume == PlaybackState::Stopped) {
            resume = PlaybackState::Playing;
        }
        song_stopped_itself = false;
        // What the page said about the old source is old news now: an
        // am:ended or am:error still waiting must not stop the new one. A
        // refused token still counts, so the new song doesn't use it again.
        // The sign-in isn't about the source, so it's still heard.
        if (cef) {
            for (auto& event : cef->take_page_events()) {
                if (event.kind == am::daemon::PageEventKind::SignIn) {
                    on_sign_in(event);
                } else {
                    forget_refused_token(event);
                }
            }
        }
        seeking.reset();
        switching =
            Switch{.to = to, .catalog_id = item.catalog_id, .queue_index = index, .resume = resume};
        audio->let_page_write(false); // from here the page can't touch the ring
        audio->set_state(PlaybackState::Stopped);
        audio->discard(); // also empties what the tone left in the ring while stopped
        sync_outputs();   // the page stops too
        // The tick takes it from here, starting right after this callback, so
        // the request's ack always goes out before the TrackChangedEvent.
        (void)reactor->set_timer(std::chrono::milliseconds::zero(), [&tick] { tick(); });
        return am::common::CommandStatus::Ok;
    };
    // LoadTrackReq: the queue becomes this one item.
    auto load_track = [&](const am::common::LoadTrackBody& body) {
        const auto status = start_switch(body, 0);
        if (status == am::common::CommandStatus::Ok) {
            queue.replace(std::span(&body, 1), 0);
            playing_index.reset(); // until the switch is done
        }
        return status;
    };
    // QueueReplaceReq.
    auto replace_queue = [&](const am::common::QueueList& list) {
        const auto status = start_switch(list.items[list.current_index], list.current_index);
        if (status == am::common::CommandStatus::Ok) {
            queue.replace(list.items, list.current_index);
            playing_index.reset(); // until the switch is done
        }
        return status;
    };
    // QueueAppendReq. What plays doesn't change.
    auto append_to_queue = [&](std::span<const am::common::QueueItem> items) {
        return queue.append(items) ? am::common::CommandStatus::Ok
                                   : am::common::CommandStatus::Failed;
    };
    // Next, Previous, and the queue moving on by itself.
    auto play_item = [&](std::size_t index) {
        const auto status = start_switch(queue.at(index), index);
        if (status == am::common::CommandStatus::Ok) {
            queue.move_to(index);
        }
        return status;
    };
    auto next_track = [&] {
        if (!queue.has_next()) {
            return am::common::CommandStatus::Failed;
        }
        return play_item(queue.index() + 1);
    };
    auto current_track = [&] {
        auto track = source == TrackSource::Catalog
                         ? am::daemon::song_changed(song_id, song)
                         : am::daemon::track_changed(source, length_of(source));
        track.queue_index =
            playing_index ? static_cast<std::uint32_t>(*playing_index) : am::common::kNoQueueIndex;
        return track;
    };

    // Seeking (SeekReq, the media widget, the window's bar). Like a switch
    // without the change of source: pause, wait for the audio path to fade
    // out and throw away the old audio, then move the position and play on
    // in the state from before. Without that wait, the ring buffer's 85 ms
    // of audio from before the jump would play first. The page is paused
    // first and jumps at once, so it has new audio ready when it plays again.
    std::optional<am::daemon::ControlServer> server; // finish_seek() announces through it
    auto seek = [&](microseconds to) {
        const microseconds length = length_of(source);
        if (length == microseconds::zero()) {
            return am::common::CommandStatus::NotSupported; // the tone has no length
        }
        if (switching) {
            // The position belongs to a source that's on its way out.
            return am::common::CommandStatus::Failed;
        }
        // Past the end is the end. The test sources loop, so for them the
        // end is the start again.
        to = std::clamp(to, microseconds::zero(), length);
        // A stopped player that's seeked stays paused at that point instead of
        // starting over from 0 on play. A second seek before the first is done
        // keeps the first one's play state.
        PlaybackState resume = seeking ? seeking->resume : audio->state();
        if (resume == PlaybackState::Stopped) {
            resume = PlaybackState::Paused;
        }
        seeking = Seek{.to = to, .resume = resume};
        audio->set_state(PlaybackState::Paused);
        audio->discard(); // throw away the ring's audio even if already paused
        sync_outputs();   // pauses the page...
        if (cef && uses_page(source)) {
            cef->seek(to); // ...then moves it
        }
        // As for a switch: the ack goes out first, then the tick takes over.
        (void)reactor->set_timer(std::chrono::milliseconds::zero(), [&tick] { tick(); });
        return am::common::CommandStatus::Ok;
    };
    // Previous: the item before, or this one again from the start
    // (PlayQueue::previous_index()). A restart is a seek to 0 where what
    // plays has a length, and loading it again where it hasn't (the tone,
    // or a song before its am:track). During a switch the position belongs
    // to the old item, so it counts as 0, and so does a stopped item's: the
    // audio path only rewinds it once the fade-out is done (with no sound
    // card, never). During a seek it's where the seek goes, and the state
    // is the one the seek resumes in. A stopped item loads again too: a seek
    // would leave it paused, and one that stopped by itself plays.
    auto previous_track = [&] {
        const bool stopped = seeking ? seeking->resume == PlaybackState::Stopped
                                     : audio->state() == PlaybackState::Stopped;
        const microseconds position =
            switching || stopped ? microseconds{0}
            : seeking ? seeking->to
                      : microseconds{static_cast<std::int64_t>(audio->position_micros())};
        const std::size_t to = queue.previous_index(position);
        if (to == queue.index() && !switching && !song_stopped_itself && !stopped &&
            length_of(source) > microseconds{0}) {
            return seek(microseconds{0});
        }
        return play_item(to);
    };
    auto queue_view = [&] {
        return am::daemon::QueueView{.current_index = queue.index(), .items = queue.items()};
    };
    server.emplace(
        std::move(*listener), *audio, publish,
        am::daemon::TrackHooks{.load = load_track,
                               .current = current_track,
                               .seek = seek,
                               .replace = replace_queue,
                               .append = append_to_queue,
                               .next = next_track,
                               .previous = previous_track,
                               .queue = queue_view},
        am::daemon::AuthHooks{
            .request =
                [&](am::common::AuthAction action) {
                    using am::common::AuthAction;
                    using am::common::AuthState;
                    using am::common::CommandStatus;
                    using am::daemon::AuthAnswer;
                    switch (action) {
                    case AuthAction::Query:
                        // A keyring that wouldn't open last time may now.
                        (void)user_token.read_again_if_refused();
                        return AuthAnswer{.status = CommandStatus::Ok, .answer_now = true};
                    case AuthAction::SignOut: {
                        // Nobody signed in: nothing to take out of the
                        // keyring, so nothing starts (sign_out()). A sign-in
                        // under way ends, and its window closes.
                        const bool nobody = user_token.state() == AuthState::SignedOut;
                        if (user_token.state() == AuthState::SigningIn && cef) {
                            cef->cancel_sign_in();
                            sign_in_wants_token = false;
                        }
                        return AuthAnswer{.status = user_token.sign_out(), .answer_now = nobody};
                    }
                    case AuthAction::SignIn:
                        break;
                    }
                    // The spec's table: signed in already, or the window
                    // already open, is Ok with nothing to do; still checking,
                    // or a keyring that won't open, can't start one.
                    switch (user_token.state()) {
                    case AuthState::SignedIn:
                    case AuthState::SigningIn:
                        return AuthAnswer{.status = CommandStatus::Ok, .answer_now = true};
                    case AuthState::Checking:
                    case AuthState::Unavailable:
                        return AuthAnswer{.status = CommandStatus::Failed, .answer_now = false};
                    case AuthState::SignedOut:
                        break;
                    }
                    // Signing in opens Apple's sign-in from the player page
                    // (CefHost::sign_in()), so it needs CEF, and the player
                    // page in place of a film's. Clients hear SigningIn, then
                    // how it ended, through take_from_other_threads().
                    if (!am::daemon::CefHost::built_in()) {
                        return AuthAnswer{.status = CommandStatus::NotSupported,
                                          .answer_now = false};
                    }
                    if (is_film(switching ? switching->to : source)) {
                        std::fprintf(stderr,
                                     "can't sign in while the %s plays: the sign-in "
                                     "needs the player page\n",
                                     title_of(switching ? switching->to : source));
                        return AuthAnswer{.status = CommandStatus::Failed, .answer_now = false};
                    }
                    if (!cef) {
                        std::fprintf(stderr, "starting CEF for the Apple ID sign-in\n");
                        if (!start_cef(TrackSource::Catalog)) {
                            return AuthAnswer{.status = CommandStatus::Failed, .answer_now = false};
                        }
                    }
                    if (!user_token.begin_sign_in()) {
                        return AuthAnswer{.status = CommandStatus::Failed, .answer_now = false};
                    }
                    if (page_open != Page::Player) {
                        cef->show_player();
                        page_open = Page::Player;
                    }
                    // MusicKit needs the developer token first: once it's
                    // read, on_token() hands it over, then signs in.
                    if (cef->has_developer_token()) {
                        cef->sign_in();
                    } else {
                        std::fprintf(stderr, "reading the developer token from the keyring\n");
                        sign_in_wants_token = true;
                        token_reader.start(song_id);
                    }
                    return AuthAnswer{.status = CommandStatus::Ok, .answer_now = false};
                },
            .current =
                [&] {
                    return am::common::AuthStatusBody{.state = user_token.state(),
                                                      .problem = user_token.problem(),
                                                      .reserved = {}};
                }});

    auto show_track = [&] {
        if (media) {
            media->set_track(source == TrackSource::Catalog
                                 ? am::daemon::song_info(song_id, song)
                                 : am::daemon::track_info(source, length_of(source)));
        }
    };

    // A song can't play: the token is missing or refused, the song can't
    // play here, or it's over. Stop, and say so to everyone.
    auto stop_song = [&] {
        if (audio->state() == PlaybackState::Stopped) {
            return;
        }
        audio->set_state(PlaybackState::Stopped);
        song_stopped_itself = true;
        publish();
        server->broadcast_state();
    };

    // The tick calls this once the old source has faded out and render() has
    // emptied the ring buffer.
    auto finish_switch = [&] {
        const Switch done = *switching;
        switching.reset();
        source = done.to;
        playing_index = done.queue_index;
        if (done.to == TrackSource::Catalog) {
            song_id = done.catalog_id;
            song = {}; // until the page says what it is
            page_open = Page::Player;
            // Off the film page now, before the play state is sent below:
            // otherwise the film would play on while the keyring is read.
            cef->show_player();
            request_song();
            audio->let_page_write(true);
        } else if (is_film(done.to)) {
            if (page_open != page_for(done.to)) {
                cef->load_film(done.to == TrackSource::ClearFilm);
                page_open = page_for(done.to);
            }
            audio->let_page_write(true);
        } else {
            audio->top_up(sine); // full before render() asks, like at startup
        }
        // render() rewound when it saw the stop; without a sound card nothing
        // did. Either way the new source starts at 0.
        audio->set_position_frames(0);
        set_audio_length();
        audio->set_state(done.resume);
        if (source == TrackSource::Catalog) {
            std::fprintf(stderr, "switched to Apple Music song %llu\n",
                         static_cast<unsigned long long>(song_id));
        } else {
            std::fprintf(stderr, "switched to the %s\n", title_of(source));
        }
        show_track();
        sync_outputs();
        // The page first, as for a seek.
        telemetry->write(make_snapshot(*audio, *spectrum, sink, length_of(source)));
        server->broadcast_state();
        server->broadcast_track();
    };

    // The tick calls this once a seek's fade-out is over.
    auto finish_seek = [&] {
        const Seek done = *seeking;
        seeking.reset();
        audio->set_position_frames(frames_in(done.to, sample_rate));
        if (!uses_page(source)) {
            audio->top_up(sine);
        }
        audio->set_state(done.resume);
        sync_outputs(); // plays the page again, if it was playing
        if (media) {
            media->seeked(microseconds{static_cast<std::int64_t>(audio->position_micros())});
        }
        // The page first, so a client that reads it as soon as the event
        // arrives (`amctl seek` then `amctl status`) sees the new position.
        telemetry->write(make_snapshot(*audio, *spectrum, sink, length_of(source)));
        server->broadcast_state();
    };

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
        PlaybackState state = audio->state();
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
            (void)seek(request.position); // finish_seek() tells the widget and the clients
            return;
        case Kind::Next:
            if (queue.has_next()) {
                (void)next_track(); // finish_switch() tells the widget and the clients
                return;
            }
            state = PlaybackState::Stopped; // MPRIS asks a player with nothing next to stop
            break;
        case Kind::Previous:
            (void)previous_track();
            return;
        case Kind::Raise:
            raise_window();
            return;
        }
        if (state == audio->state() && volume == audio->volume()) {
            return;
        }
        audio->set_state(state);
        audio->set_volume(volume);
        publish();
        server->broadcast_state();
    };
    if (auto opened = am::pal::MediaControls::open(*reactor, on_media_key, options->media_name)) {
        media.emplace(std::move(*opened));
        media->set_volume(audio->volume());
        show_track();
        media->set_playback_state(audio->state());
    } else {
        std::fprintf(stderr, "no media keys: %s\n", opened.error().message().c_str());
    }

    // 7. The tick. The reactor has one timer, and it fires once, so the tick
    // sets it again each time it runs. Setting it replaces the old deadline,
    // which is how publish() moves the next tick when the state changes.
    //
    // The tick also stops the sink while nothing plays, so PipeWire's audio
    // thread (and the sound card, after a few seconds) can sleep too. It
    // waits until the audio path has faded out (AudioPath::quiet()), so the
    // last thing the sound card got was silence. Play starts it again at
    // once, because publish() runs the tick.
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
        if (switching) {
            if (audio->state() != PlaybackState::Stopped) {
                // A play or pause arrived during the switch: carry on in that
                // state once it's done, and keep the old source stopped.
                switching->resume = audio->state();
                audio->set_state(PlaybackState::Stopped);
            }
            // Without a sound card nothing runs render(), so there's nothing
            // to wait for.
            if (!sink || audio->quiet()) {
                finish_switch();
            }
        }
        if (seeking) {
            if (audio->state() != PlaybackState::Paused) {
                // Play, pause or stop during the seek: that's the state to
                // carry on in. The audio stays paused until the seek is done.
                seeking->resume = audio->state();
                audio->set_state(PlaybackState::Paused);
            }
            if (!sink || audio->quiet()) {
                finish_seek();
            }
        }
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
        if (!uses_page(source) && !switching && !seeking) {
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
        telemetry->write(make_snapshot(*audio, *spectrum, sink, length_of(source)));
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
        const bool waiting = switching || seeking;
        const bool bars_falling = window_open && !spectrum->at_floor();
        const auto next = audio->state() == PlaybackState::Playing || waiting || bars_falling
                              ? kTickInterval
                              : kIdleTickInterval;
        (void)reactor->set_timer(next, [&tick] { tick(); });
    };
    tick();

    // 8. What arrives from other threads: the developer token (token_reader),
    // the Apple ID sign-in (user_token) and the player page's events
    // (CefHost). All of them wake the reactor, and this runs on its thread.
    auto on_token = [&](am::daemon::TokenReader::Result read) {
        // For the song playing now, or for one a switch is on its way to: a
        // token that lands while a song-to-song switch fades out is kept, and
        // finish_switch() then finds it rather than reading the keyring (and
        // maybe asking for its password) a second time.
        const bool for_this_song =
            cef && source == TrackSource::Catalog && !switching && read.request == song_id;
        const bool for_next_song = cef && switching && switching->to == TrackSource::Catalog;
        // Or for a sign-in, whose page needs it as much as a song does.
        const bool for_sign_in = cef && std::exchange(sign_in_wants_token, false) &&
                                 user_token.state() == am::common::AuthState::SigningIn;
        const bool wanted =
            (for_this_song || for_next_song || for_sign_in) && !cef->has_developer_token();
        // A sign-in goes on once the page has the developer token (this one,
        // or one a song read meanwhile), and can't without it.
        auto go_on_with_sign_in = [&] {
            if (!for_sign_in) {
                return;
            }
            if (cef->has_developer_token()) {
                cef->sign_in();
            } else {
                user_token.end_sign_in(am::common::AuthProblem::SignInFailed);
            }
        };
        if (!read.token) {
            std::fprintf(stderr, "can't %s: %s\n", for_sign_in ? "sign in" : "play the song",
                         read.token.error().c_str());
            if (wanted && for_this_song) {
                stop_song();
            }
            go_on_with_sign_in();
            return;
        }
        if (!wanted) {
            am::net::wipe_secret(*read.token); // nobody wants a song any more, or the page has one
            go_on_with_sign_in();
            return;
        }
        if (!cef->set_developer_token(std::move(*read.token))) { // wipes ours either way
            if (for_this_song) {
                stop_song(); // the host said why; amLoad() without amConfigure() can't play
            }
            go_on_with_sign_in();
            return;
        }
        if (for_this_song) {
            cef->load_song(song_id);
        }
        go_on_with_sign_in();
    };
    // A song is over, or can't play: the next item plays in the same state,
    // or after the last one the daemon stops and keeps the queue.
    auto play_next_or_stop = [&] {
        if (!queue.has_next() || next_track() != am::common::CommandStatus::Ok) {
            stop_song();
        }
    };
    auto on_page_event = [&](am::daemon::PageEvent& event) {
        using Kind = am::daemon::PageEventKind;
        if (event.kind == Kind::SignIn) {
            on_sign_in(event); // whatever plays, and during a switch too
            return;
        }
        // During a switch the page still speaks for the source on its way
        // out; load_track() dropped what was waiting when it started. A
        // refused token is the exception: it's refused for every song.
        if (switching && event.kind != Kind::Ready && event.kind != Kind::State) {
            forget_refused_token(event);
            return;
        }
        switch (event.kind) {
        case Kind::Ready:
        case Kind::State:
        case Kind::SignIn: // handled above
            return;        // logged by the host; the daemon's own state is what clients see
        case Kind::Track:
            // A late am:track for a song that's no longer playing is old news.
            if (source != TrackSource::Catalog || event.track.catalog_id != song_id) {
                return;
            }
            song = std::move(event.track);
            set_audio_length();
            std::fprintf(stderr, "playing \"%s\" by %s%s\n", song.title.c_str(),
                         song.artist.c_str(),
                         song.preview ? " (a 30-second preview: nobody has signed in "
                                        "with an Apple ID yet)"
                                      : "");
            show_track();
            server->broadcast_track();
            publish();
            return;
        case Kind::Ended:
            // A song can't end before its am:track, so one ended before that
            // is the last song's, landing after the switch but before the
            // page ran amLoad() for this one.
            if (source == TrackSource::Catalog && song.catalog_id == song_id) {
                play_next_or_stop();
            }
            return;
        case Kind::Error:
            // Not held back until am:track like Ended: a song that can't load
            // says so with am:error instead of am:track.
            forget_refused_token(event);
            if (source != TrackSource::Catalog) {
                return;
            }
            // A song that isn't there or can't play here is skipped, as Apple
            // Music does. The other errors would stop every song after it too.
            if (event.error == am::daemon::PageError::NotFound ||
                event.error == am::daemon::PageError::NotPlayable) {
                std::fprintf(stderr, "skipping Apple Music song %llu: it can't play here\n",
                             static_cast<unsigned long long>(song_id));
                play_next_or_stop();
            } else {
                stop_song();
            }
            return;
        }
    };
    // They're picked up after every pass of the event loop rather than in
    // the reactor's wake callback: on Windows that belongs to ShutdownSignal
    // (shutdown_signal.hpp). Their wake() still ends the pass that's waiting.
    auto take_from_other_threads = [&] {
        if (auto read = token_reader.take()) {
            on_token(std::move(*read));
        }
        if (cef) {
            for (auto& event : cef->take_page_events()) {
                on_page_event(event);
            }
        }
        // After the page's events, so a sign-in they ended is heard in this
        // pass. The page is synced every pass (a no-op when it's up to date):
        // a late am:sign-in ok after a sign-out signed MusicKit in with no
        // change in user_token, and the page has to hear SignedOut again.
        if (user_token.take_finished()) {
            server->broadcast_auth();
        }
        sync_user_token();
    };

    std::fprintf(stderr, "%s: %s the %s at %u Hz, listening as %s. Ctrl-C quits.\n",
                 am::common::kDaemonName.data(),
                 sink ? "playing" : "pretending to play (--no-audio)", title_of(source),
                 sample_rate, name);

    // run() with a look at the other threads after each pass. The timeout
    // only bounds a pass: wake(), the tick's timer and Ctrl-C all end one.
    std::expected<void, std::error_code> ran;
    while (!quitting && ran) {
        ran = reactor->run_once(kIdleTickInterval);
        take_from_other_threads();
    }

    // Shutdown. Stop the audio first so nothing touches the ring buffer
    // while it's unlocked and freed; the destructors do the rest (the
    // socket file and the shared-memory name are removed).
    reactor->cancel_timer();
    media.reset(); // the player leaves the desktop's media widget
    cef.reset();   // closes the page and shuts CEF down, so nothing writes to the ring
    if (sink) {
        (void)sink->stop();
    }
    if (locked) {
        (void)am::pal::unlock_memory(audio->ring_bytes());
    }
    telemetry->write(TelemetrySnapshot{}); // anyone still mapped sees Stopped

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
    // still waiting on a password prompt can't be stopped, so leave without
    // the global destructors that would run under it (token_reader.hpp,
    // user_token.hpp).
    if (am::daemon::TokenReader::reads_under_way() || am::daemon::UserToken::calls_under_way()) {
        std::fprintf(stderr, "not waiting for the keyring's password prompt\n");
        std::fflush(stderr);
        std::_Exit(code);
    }
    return code;
}
