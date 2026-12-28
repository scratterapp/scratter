// End-to-end test of the daemon (src/daemon/main_daemon.cpp), issue #50, and
// of amctl (tools/amctl/), issue #51, driving it. Also checks amctl's
// coverage() list against what the daemon really handles, so every request
// the daemon learns gets an amctl command.
//
// Starts the real daemon binary as a child process, with --no-audio so it
// works on CI machines without a sound server and stays quiet on yours, and
// with a name of its own (--name) and a private $XDG_RUNTIME_DIR so it can't
// collide with a daemon you're running. Then it talks to it the way am-ui
// will: over the IPC socket, and by reading the telemetry page.
//
// The media keys part plays the desktop's side of MPRIS over D-Bus, and skips
// with no session bus (CI runs ctest under dbus-run-session, which has one).
//
// With CEF built in, the song tests start the browser too. They never read
// the real keyring: one has no session bus at all, and the other hands the
// daemon its developer token from a keyring of its own on a private bus
// (test_keyring.hpp).
//
// Linux-only for now: it starts and signals the child with posix_spawn and
// kill, and the daemon needs the Linux reactor, socket and shared memory.

#include "amctl/amctl_args.hpp"
#include "browser_files.hpp"
#include "connection_counter.hpp"
#include "daemon_process.hpp"
#include "common/ipc_messages.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/cef_host/cef_logs.hpp"
#include "credential_vault.hpp"
#include "ipc_channel.hpp"
#include "media_players.hpp"
#include "pal/linux/browser_files_internal.hpp"
#include "pal/linux/browser_sandbox_internal.hpp"
#include "private_bus.hpp"
#include "reactor.hpp"
#include "shm_mapping.hpp"
#include "test_keyring.hpp"

#include <catch2/catch_test_macros.hpp>

#include <systemd/sd-bus.h>

#include <csignal>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <spawn.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fcntl.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace am::common;
using am::pal::IoStatus;
using am::pal::IpcChannel;
using am::pal::Reactor;
using am::pal::ShmMapping;
using am::test::Daemon;
using am::test::RuntimeDir;
using am::test::Start;
using am::test::unique_name;

// The client side: one connection to the daemon, plus helpers to send a
// request and wait for a particular message back.
struct Client {
    Reactor reactor;
    std::optional<IpcChannel> channel;
    std::vector<std::byte> buffer = std::vector<std::byte>(kMaxFrameBytes);
    std::uint64_t next_seq_id = 1;

    explicit Client(Reactor r) : reactor(std::move(r)) {}

    // Keeps trying until the daemon has created its socket.
    bool connect(std::string_view name) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto c = IpcChannel::connect(reactor, name)) {
                channel.emplace(std::move(*c));
                return true;
            }
            std::this_thread::sleep_for(20ms);
        }
        return false;
    }

    // The header for the next frame: every field spelled out, since a
    // value-initialized Opcode would be 0, which isn't one. The encoders fill
    // in magic, version and the CRC (and payload_bytes, for a body).
    FrameHeader next_header(Opcode opcode) {
        return FrameHeader{.magic = 0,
                           .payload_bytes = 0,
                           .seq_id = next_seq_id++,
                           .timestamp_ns = 0,
                           .version = 0,
                           .opcode = opcode,
                           .flags = 0,
                           .header_crc32c = 0};
    }

    // Sends a frame with no body (Play, Pause, Stop) or with one. Returns the
    // seq_id used.
    std::uint64_t send(Opcode opcode) {
        const FrameHeader h = next_header(opcode);
        const auto frame = encode_header(h);
        REQUIRE(channel->send(frame) == IoStatus::Done);
        return h.seq_id;
    }
    template <WireBody Body> std::uint64_t send(Opcode opcode, const Body& body) {
        const FrameHeader h = next_header(opcode);
        const auto frame = encode_message(h, body);
        REQUIRE(channel->send(frame) == IoStatus::Done);
        return h.seq_id;
    }

    // Sends a queue list (QueueReplaceReq, QueueAppendReq). `patch` can
    // break the encoded frame first, to try bodies the encoder won't make.
    std::uint64_t send_queue(Opcode opcode, std::size_t current, std::span<const QueueItem> items,
                             const std::function<void(std::vector<std::byte>&)>& patch = {}) {
        const FrameHeader h = next_header(opcode);
        auto frame = encode_queue_message(h, current, items);
        REQUIRE(frame.has_value());
        if (patch) {
            patch(*frame);
        }
        REQUIRE(channel->send(*frame) == IoStatus::Done);
        return h.seq_id;
    }

    struct Message {
        Opcode opcode;
        std::vector<std::byte> payload;
    };

    // The next message, whatever it is, or nothing if none arrives before
    // `deadline` or the daemon hangs up.
    std::optional<Message> next_message(std::chrono::steady_clock::time_point deadline) {
        while (std::chrono::steady_clock::now() < deadline) {
            auto r = channel->receive(buffer);
            REQUIRE(r.has_value());
            if (r->status == IoStatus::PeerClosed) {
                return std::nullopt;
            }
            if (r->status == IoStatus::WouldBlock) {
                (void)reactor.run_once(10ms);
                continue;
            }
            const std::span<const std::byte> frame(buffer.data(), r->bytes);
            auto header = validate_frame(frame);
            REQUIRE(header.has_value());
            const auto payload = frame.subspan(kFrameHeaderBytes);
            return Message{.opcode = header->opcode,
                           .payload = std::vector<std::byte>(payload.begin(), payload.end())};
        }
        return std::nullopt;
    }

    // Reads messages until one with `opcode` arrives, skipping others (the
    // PlaybackStateEvents that come with every change, for example). Returns
    // its payload, or nothing on timeout or hang-up. The opcodes it skipped
    // go in `skipped`, if given.
    std::optional<std::vector<std::byte>> wait_for(Opcode opcode,
                                                   std::vector<Opcode>* skipped = nullptr) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (auto message = next_message(deadline)) {
            if (message->opcode == opcode) {
                return std::move(message->payload);
            }
            if (skipped != nullptr) {
                skipped->push_back(message->opcode);
            }
        }
        return std::nullopt;
    }

    // Waits for the CommandAck or CommandNak answering `seq_id`.
    std::optional<CommandResultBody> wait_for_result(Opcode expected, std::uint64_t seq_id) {
        auto payload = wait_for(expected);
        if (!payload) {
            return std::nullopt;
        }
        auto body = decode_body<CommandResultBody>(*payload);
        REQUIRE(body.has_value());
        CHECK(body->request_seq_id == seq_id);
        return *body;
    }
};

// Reads the telemetry page until the play state is `wanted`, or `timeout`
// passes.
bool telemetry_shows(const TelemetryPage& page, PlaybackState wanted,
                     std::chrono::milliseconds timeout = 2s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto s = page.try_read(); s && s->playback_state == wanted) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

// Starts amctl with `args` and returns its pid, or -1. Its standard output
// goes to `output_file` if one is given, else to the test's output, which
// ctest shows on failure.
pid_t start_amctl(std::vector<std::string> args, const std::filesystem::path& output_file = {}) {
    args.insert(args.begin(), AM_AMCTL_PATH);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    ::posix_spawn_file_actions_init(&actions);
    if (!output_file.empty()) {
        ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output_file.c_str(),
                                           O_WRONLY | O_CREAT | O_TRUNC, 0600);
    }
    pid_t pid = -1;
    const int spawned = ::posix_spawn(&pid, AM_AMCTL_PATH, &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    return spawned == 0 ? pid : -1;
}

// Waits for amctl to exit and returns its exit code, or -1 if it didn't exit
// normally.
int wait_for_amctl(pid_t pid) {
    if (pid < 0) {
        return -1;
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

// Runs amctl with `args` and returns its exit code.
int run_amctl(std::vector<std::string> args) {
    return wait_for_amctl(start_amctl(std::move(args)));
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

enum class Plays : std::uint8_t { Songs, Films };

// What the daemon's browser needs to start in a test. available is false, after
// printing AM_TEST_SKIPPED, without it, or when the daemon can't play `what`:
// songs need CEF or QtWebEngine, the films CEF.
struct TestBrowser {
    bool available = false;

    explicit TestBrowser(Plays what = Plays::Songs) {
        if (what == Plays::Films && !AM_DAEMON_HAS_CEF) {
            std::puts("AM_TEST_SKIPPED: the films need a daemon built with CEF");
            return;
        }
        if (!AM_DAEMON_PLAYS_SONGS) {
            std::puts("AM_TEST_SKIPPED: songs need a daemon built with CEF or QtWebEngine");
            return;
        }
        const bool sandbox = AM_DAEMON_HAS_CEF
                                 ? am::pal::check_browser_sandbox(
                                       std::filesystem::path(AM_DAEMON_PATH).parent_path())
                                       .has_value()
                                 : am::pal::linux_sandbox::user_namespaces_work();
        if (!sandbox) {
            std::puts("AM_TEST_SKIPPED: the browser's sandbox can't start here");
            return;
        }
        if (AM_DAEMON_HAS_CEF && !am::pal::find_widevine_cdm()) {
            std::puts("AM_TEST_SKIPPED: CEF needs an installed Widevine");
            return;
        }
        available = true;
    }
};

// A cache folder of the test's own, under its RuntimeDir, while it lives.
// The daemon keeps CEF's profile in the RuntimeDir when that's a tmpfs, else
// under $XDG_CACHE_HOME, and deletes what builds before #266 left under
// $XDG_CACHE_HOME either way. Chromium lets only one browser use a profile,
// so two CEF tests at once (ctest -j) would otherwise stop each other's CEF
// starting, and none should touch the real profile, which holds Apple Music's
// login.
struct ScopedCache {
    am::test::ScopedEnv env;
    explicit ScopedCache(const RuntimeDir& dir)
        : env("XDG_CACHE_HOME", (dir.path / "cache").string()) {}
};

// Maps the daemon's telemetry page, waiting for the daemon to create it.
std::optional<ShmMapping> open_telemetry(const std::string& name) {
    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    for (int i = 0; !shm && i < 500; ++i) {
        std::this_thread::sleep_for(20ms);
        shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    }
    if (!shm) {
        return std::nullopt;
    }
    return std::move(*shm);
}

std::string base64url(std::string_view in) {
    static constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    unsigned bits = 0;
    int bit_count = 0;
    for (const char c : in) {
        bits = (bits << 8U) | static_cast<unsigned char>(c);
        bit_count += 8;
        while (bit_count >= 6) {
            bit_count -= 6;
            out.push_back(kAlphabet[(bits >> static_cast<unsigned>(bit_count)) & 0x3FU]);
        }
    }
    if (bit_count > 0) {
        out.push_back(kAlphabet[(bits << static_cast<unsigned>(6 - bit_count)) & 0x3FU]);
    }
    return out;
}

// A developer token the daemon takes (net/developer_token.hpp): issued a day
// ago, good for five months more. Its signature is made up, so the daemon
// takes it, and the player page can't play a song with it.
std::string developer_token() {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const std::string payload = R"({"iss":"TEAM456XYZ","iat":)" + std::to_string(now - 86'400) +
                                R"(,"exp":)" + std::to_string(now + 150 * 86'400) + "}";
    return base64url(R"({"alg":"ES256","kid":"ABC123DEFG"})") + "." + base64url(payload) + ".sig";
}

// Waits for `line` in the log at `path`.
bool wait_for_log(const std::filesystem::path& path, std::string_view line,
                  std::chrono::milliseconds timeout = 30s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!read_file(path).contains(line)) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

// Whether the page said no to the developer token: "am:error - token" when it
// did before the song arrived, else "am:error N token" with the song's number.
bool refused_token(std::string_view log) {
    constexpr std::string_view kError = "page: am:error ";
    for (auto at = log.find(kError); at != log.npos; at = log.find(kError, at)) {
        at += kError.size();
        const auto kind = log.find(' ', at);
        if (kind != log.npos && log.substr(kind).starts_with(" token")) {
            return true;
        }
    }
    return false;
}

// Waits until the page, whose daemon logs to `path`, has refused the made-up
// developer token. False, after printing AM_TEST_SKIPPED, without the internet:
// it's Apple's MusicKit JS that refuses it.
bool page_refuses_token(const std::filesystem::path& path) {
    // The browser has to start first, and then the page waits 15 s for MusicKit JS.
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    std::string log;
    while (!refused_token(log) && std::chrono::steady_clock::now() < deadline) {
        if (log.contains("MusicKit JS did not load")) {
            std::puts("AM_TEST_SKIPPED: MusicKit JS needs the internet");
            return false;
        }
        std::this_thread::sleep_for(20ms);
        log = read_file(path);
    }
    INFO(log);
    REQUIRE(refused_token(log));
    return true;
}

} // namespace

TEST_CASE("the daemon answers commands and publishes its state", "[daemon]") {
    RuntimeDir dir;
    const std::string name = unique_name();
    Daemon daemon(name);

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));

    // Hello: the daemon says who it is, then sends the current state.
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    auto hello = client.wait_for(Opcode::HelloAck);
    REQUIRE(hello.has_value());
    auto hello_body = decode_body<HelloBody>(*hello);
    REQUIRE(hello_body.has_value());
    CHECK(peer_name(*hello_body) == kDaemonName);

    auto state = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(state.has_value());
    auto state_body = decode_body<PlaybackStateBody>(*state);
    REQUIRE(state_body.has_value());
    CHECK(state_body->state == PlaybackState::Playing);
    CHECK(state_body->volume_percent == 100);

    // And then what's playing.
    auto track = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track.has_value());
    auto track_body = decode_body<TrackChangedBody>(*track);
    REQUIRE(track_body.has_value());
    CHECK(track_body->source == TrackSource::Tone);
    CHECK(track_title(*track_body) == "440 Hz test tone");
    CHECK(track_artist(*track_body) == kAppName);
    CHECK(track_artwork_url(*track_body).empty());

    // The telemetry page exists and says the same.
    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    CHECK(telemetry_shows(page, PlaybackState::Playing));

    SECTION("load a source") {
        // Paused first, to see the play state carry over to the new source.
        auto seq = client.send(Opcode::PauseReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());

        // Loading the tone again starts it over: ack first, then the event.
        seq = client.send(
            Opcode::LoadTrackReq,
            LoadTrackBody{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}});
        auto result = client.wait_for_result(Opcode::CommandAck, seq);
        REQUIRE(result.has_value());
        CHECK(result->request_opcode == Opcode::LoadTrackReq);
        CHECK(result->status == CommandStatus::Ok);
        auto changed = client.wait_for(Opcode::TrackChangedEvent);
        REQUIRE(changed.has_value());
        CHECK(decode_body<TrackChangedBody>(*changed)->source == TrackSource::Tone);
        CHECK(telemetry_shows(page, PlaybackState::Paused));

        // A daemon built without CEF can't play the films, and says so.
        if (!AM_DAEMON_HAS_CEF) {
            for (const TrackSource film : {TrackSource::ClearFilm, TrackSource::WidevineFilm}) {
                seq = client.send(Opcode::LoadTrackReq,
                                  LoadTrackBody{.catalog_id = 0, .source = film, .reserved = {}});
                result = client.wait_for_result(Opcode::CommandNak, seq);
                REQUIRE(result.has_value());
                CHECK(result->status == CommandStatus::NotSupported);
            }
        }

        // A catalog id means Apple Music, which isn't here yet.
        seq = client.send(
            Opcode::LoadTrackReq,
            LoadTrackBody{.catalog_id = 7, .source = TrackSource::Tone, .reserved = {}});
        result = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(result.has_value());
        CHECK(result->status == CommandStatus::BadRequest);
    }

    SECTION("pause and play") {
        auto seq = client.send(Opcode::PauseReq);
        auto result = client.wait_for_result(Opcode::CommandAck, seq);
        REQUIRE(result.has_value());
        CHECK(result->request_opcode == Opcode::PauseReq);
        CHECK(result->status == CommandStatus::Ok);
        CHECK(telemetry_shows(page, PlaybackState::Paused));

        seq = client.send(Opcode::PlayReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        CHECK(telemetry_shows(page, PlaybackState::Playing));

        seq = client.send(Opcode::StopReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        CHECK(telemetry_shows(page, PlaybackState::Stopped));
    }

    SECTION("volume changes are announced, bad ones refused") {
        auto seq = client.send(Opcode::SetVolumeReq, SetVolumeBody{.volume_percent = 40});
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        auto event = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(event.has_value());
        CHECK(decode_body<PlaybackStateBody>(*event)->volume_percent == 40);

        seq = client.send(Opcode::SetVolumeReq, SetVolumeBody{.volume_percent = 101});
        auto nak = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(nak.has_value());
        CHECK(nak->status == CommandStatus::BadRequest);
    }

    SECTION("repeat changes are announced, bad ones refused (#318)") {
        CHECK(state_body->repeat_mode == RepeatMode::Off); // Off at start
        CHECK(page.read().repeat_mode == RepeatMode::Off);
        auto seq =
            client.send(Opcode::SetRepeatModeReq, SetRepeatModeBody{.mode = RepeatMode::All});
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        CHECK(page.read().repeat_mode == RepeatMode::All); // before the ack
        auto event = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(event.has_value());
        CHECK(decode_body<PlaybackStateBody>(*event)->repeat_mode == RepeatMode::All);
        CHECK(decode_body<PlaybackStateBody>(*event)->state == PlaybackState::Playing);

        // The mode it has already: still an Ack.
        seq = client.send(Opcode::SetRepeatModeReq, SetRepeatModeBody{.mode = RepeatMode::All});
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());

        seq = client.send(Opcode::SetRepeatModeReq,
                          SetRepeatModeBody{.mode = static_cast<RepeatMode>(3)});
        auto nak = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(nak.has_value());
        CHECK(nak->status == CommandStatus::BadRequest);
        CHECK(page.read().repeat_mode == RepeatMode::All);

        seq = client.send(Opcode::SetRepeatModeReq, SetRepeatModeBody{.mode = RepeatMode::One});
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        event = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(event.has_value());
        CHECK(decode_body<PlaybackStateBody>(*event)->repeat_mode == RepeatMode::One);
        CHECK(page.read().repeat_mode == RepeatMode::One);
    }

    SECTION("requests it can't handle yet get NotSupported") {
        auto seq = client.send(Opcode::SetAudioModeReq);
        auto nak = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(nak.has_value());
        CHECK(nak->status == CommandStatus::NotSupported);

        // An Apple Music song plays in a browser, so a daemon without one
        // refuses it, as it does the films. Nothing changes: the tone is
        // still what plays.
        if (!AM_DAEMON_PLAYS_SONGS) {
            seq = client.send(Opcode::LoadTrackReq, LoadTrackBody{.catalog_id = 1440833098,
                                                                  .source = TrackSource::Catalog,
                                                                  .reserved = {}});
            nak = client.wait_for_result(Opcode::CommandNak, seq);
            REQUIRE(nak.has_value());
            CHECK(nak->request_opcode == Opcode::LoadTrackReq);
            CHECK(nak->status == CommandStatus::NotSupported);
        }

        // A song without a catalog id isn't a song at all.
        seq = client.send(
            Opcode::LoadTrackReq,
            LoadTrackBody{.catalog_id = 0, .source = TrackSource::Catalog, .reserved = {}});
        nak = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(nak.has_value());
        CHECK(nak->status == CommandStatus::BadRequest);
    }

    SECTION("a seek on the tone is refused: it has no length") {
        CHECK(track_body->duration_micros == 0);
        auto seq = client.send(Opcode::SeekReq, SeekBody{.position_micros = 10'000'000});
        auto nak = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(nak.has_value());
        CHECK(nak->request_opcode == Opcode::SeekReq);
        CHECK(nak->status == CommandStatus::NotSupported);

        // And a body that doesn't decode is a bad request, as for the others.
        seq = client.send(Opcode::SeekReq);
        nak = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(nak.has_value());
        CHECK(nak->status == CommandStatus::BadRequest);
    }

    SECTION("media keys pause and resume it") {
        // The same call playerctl play-pause makes.
        sd_bus* bus = nullptr;
        if (sd_bus_open_user(&bus) < 0) {
            WARN("no D-Bus session bus here, skipping");
        } else {
            const std::string bus_name = "org.mpris.MediaPlayer2." + name;
            auto play_pause = [&] {
                return sd_bus_call_method(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                          "org.mpris.MediaPlayer2.Player", "PlayPause", nullptr,
                                          nullptr, "");
            };
            CHECK(play_pause() >= 0);
            CHECK(telemetry_shows(page, PlaybackState::Paused));
            // Connected clients hear about it, as if amctl had paused it.
            auto event = client.wait_for(Opcode::PlaybackStateEvent);
            REQUIRE(event.has_value());
            CHECK(decode_body<PlaybackStateBody>(*event)->state == PlaybackState::Paused);

            CHECK(play_pause() >= 0);
            CHECK(telemetry_shows(page, PlaybackState::Playing));
            sd_bus_flush_close_unref(bus);
        }
    }

    SECTION("a second daemon with the same name refuses to start") {
        Daemon second(name);
        CHECK(second.wait_for_exit(10s) == 3);
    }

    // SIGTERM (what `kill` and systemd send) shuts it down cleanly: exit code
    // 0, and the shared-memory name is gone.
    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
    auto gone = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE_FALSE(gone.has_value());
    CHECK(gone.error() == std::errc::no_such_file_or_directory);
    CHECK(!std::filesystem::exists(dir.path / (name + ".sock")));
}

// Seeking needs a source with a length. The films have one, but CI can't play
// them, so this gives the tone one with --tone-length. The daemon runs with
// --no-audio, so the position stays where a seek put it.
TEST_CASE("the daemon seeks, clamps at the end and tells everyone", "[daemon][seek]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-seek";
    Daemon daemon(name, {"--tone-length", "60"});

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    auto track = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track.has_value());
    CHECK(decode_body<TrackChangedBody>(*track)->duration_micros == 60'000'000);

    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    CHECK(page.read().duration_micros == 60'000'000);

    // Ack first, then the new position, and it plays on.
    auto seek_to = [&](std::uint64_t micros) -> std::optional<PlaybackStateBody> {
        const auto seq = client.send(Opcode::SeekReq, SeekBody{.position_micros = micros});
        auto ack = client.wait_for_result(Opcode::CommandAck, seq);
        REQUIRE(ack.has_value());
        CHECK(ack->request_opcode == Opcode::SeekReq);
        auto event = client.wait_for(Opcode::PlaybackStateEvent);
        if (!event) {
            return std::nullopt;
        }
        auto body = decode_body<PlaybackStateBody>(*event);
        return body ? std::optional(*body) : std::nullopt;
    };
    auto seeked = seek_to(30'000'000);
    REQUIRE(seeked.has_value());
    CHECK(seeked->position_micros == 30'000'000);
    CHECK(seeked->state == PlaybackState::Playing);
    CHECK(page.read().pts_micros == 30'000'000);

    // Past the end is the end, which for a looping source is the start.
    seeked = seek_to(10 * 60'000'000ULL);
    REQUIRE(seeked.has_value());
    CHECK(seeked->position_micros == 0);

    // Paused stays paused; stopped becomes paused at that point instead of
    // starting over from 0.
    auto seq = client.send(Opcode::StopReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    REQUIRE(client.wait_for(Opcode::PlaybackStateEvent).has_value()); // the stop
    seeked = seek_to(12'000'000);
    REQUIRE(seeked.has_value());
    CHECK(seeked->position_micros == 12'000'000);
    CHECK(seeked->state == PlaybackState::Paused);
    CHECK(telemetry_shows(page, PlaybackState::Paused));

    // MPRIS: CanSeek is on, and playerctl position 20 (SetPosition) works.
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) {
        WARN("no D-Bus session bus here, skipping the MPRIS part");
    } else {
        const std::string bus_name = "org.mpris.MediaPlayer2." + name;
        int can_seek = 0;
        CHECK(sd_bus_get_property_trivial(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                          "org.mpris.MediaPlayer2.Player", "CanSeek", nullptr, 'b',
                                          &can_seek) >= 0);
        CHECK(can_seek == 1);
        CHECK(sd_bus_call_method(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                 "org.mpris.MediaPlayer2.Player", "SetPosition", nullptr, nullptr,
                                 "ox", "/CurrentTrack",
                                 static_cast<std::int64_t>(20'000'000)) >= 0);
        auto event = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(event.has_value());
        CHECK(decode_body<PlaybackStateBody>(*event)->position_micros == 20'000'000);
        sd_bus_flush_close_unref(bus);
    }

    // amctl: to a time, then forward and back from where it is.
    CHECK(run_amctl({"--name", name, "seek", "0:45"}) == 0);
    CHECK(page.read().pts_micros == 45'000'000);
    CHECK(run_amctl({"--name", name, "seek", "+10"}) == 0);
    CHECK(page.read().pts_micros == 55'000'000);
    CHECK(run_amctl({"--name", name, "seek", "-20"}) == 0);
    CHECK(page.read().pts_micros == 35'000'000);
    CHECK(run_amctl({"--name", name, "seek", "-5:00"}) == 0); // stops at 0
    CHECK(page.read().pts_micros == 0);

    // The volume the same way.
    CHECK(run_amctl({"--name", name, "volume", "40"}) == 0);
    CHECK(run_amctl({"--name", name, "volume", "+5"}) == 0);
    CHECK(page.read().volume_percent == 45);
    CHECK(run_amctl({"--name", name, "volume", "-50"}) == 0); // stops at 0
    CHECK(page.read().volume_percent == 0);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// Children of `pid` that have exited but haven't been collected (zombies,
// "Z" in /proc/<pid>/stat).
static int zombie_children_of(pid_t pid) {
    int zombies = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator("/proc", error)) {
        const std::string pid_text = entry.path().filename().string();
        if (pid_text.find_first_not_of("0123456789") != std::string::npos) {
            continue; // /proc/self, /proc/net and so on
        }
        const std::string stat = read_file(entry.path() / "stat");
        // "<pid> (<name>) <state> <ppid> ...": the name can hold spaces and
        // brackets, so start after the last ')'.
        const auto close = stat.rfind(')');
        if (close == std::string::npos) {
            continue;
        }
        std::istringstream fields(stat.substr(close + 1));
        char state = 0;
        long parent = 0;
        if ((fields >> state >> parent) && state == 'Z' && parent == pid) {
            ++zombies;
        }
    }
    return zombies;
}

// Clicking the player in the media widget calls MPRIS Raise (issue #41). With
// no window connected the daemon starts one (here a stand-in script, through
// --ui, that notes it ran and exits); with one connected it sends that window
// a RaiseWindowEvent instead.
TEST_CASE("MPRIS Raise starts a window, or brings the open one forward", "[daemon][raise]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-raise";
    const auto started_file = dir.path / "ui-started";
    const auto signals_file = dir.path / "ui-signals";
    const auto args_file = dir.path / "ui-args";
    const auto stand_in = dir.path / "fake-ui";
    {
        // The blocked signals are read from grep's own status (/proc/self),
        // not the shell's (/proc/$$). A child starts with the mask the shell
        // got from the daemon, but bash (Arch's /bin/sh) blocks SIGCHLD in
        // itself while it starts and waits for a command, so the shell's own
        // status shows SIGCHLD blocked even when the daemon passed on none.
        std::ofstream script(stand_in);
        script << "#!/bin/sh\necho started >> '" << started_file.string() << "'\n"
               << "grep '^SigBlk' /proc/self/status > '" << signals_file.string() << "'\n"
               << "echo \"$*\" > '" << args_file.string() << "'\n";
    }
    REQUIRE(::chmod(stand_in.c_str(), 0700) == 0);
    auto times_started = [&] {
        const std::string text = read_file(started_file);
        return std::count(text.begin(), text.end(), '\n');
    };

    Daemon daemon(name, {"--ui", stand_in.string()});
    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name)); // the daemon is up, MPRIS included

    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) {
        WARN("no D-Bus session bus here, skipping");
        return;
    }
    const std::string bus_name = "org.mpris.MediaPlayer2." + name;
    auto raise = [&] {
        return sd_bus_call_method(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                  "org.mpris.MediaPlayer2", "Raise", nullptr, nullptr, "");
    };

    // The socket is up before the media controls are (startup steps 3 and
    // 6), so the first call can find nobody on the bus yet. Try until the
    // daemon answers.
    auto deadline = std::chrono::steady_clock::now() + 5s;
    int first = raise();
    while (first < 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
        first = raise();
    }
    // This client hasn't said hello, so it isn't a window: Raise starts one.
    CHECK(first >= 0);
    deadline = std::chrono::steady_clock::now() + 5s;
    while (times_started() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(times_started() == 1);
    // The daemon blocks SIGINT and SIGTERM for its signalfd. The window must
    // not inherit that, or it would ignore Ctrl-C and `kill`.
    deadline = std::chrono::steady_clock::now() + 5s;
    // The stand-in writes the arguments file last.
    while (read_file(args_file).empty() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(read_file(signals_file) == "SigBlk:\t0000000000000000\n");
    // This daemon runs under a name of its own, so the window is told which
    // daemon to connect to, and which keyring entry its sign-in is in (#283).
    std::string expected = "--name ";
    expected += name;
    expected += " --vault ";
    expected += name;
    expected += "-vault\n";
    CHECK(read_file(args_file) == expected);

    // A second click while that window is still starting (it hasn't
    // connected) doesn't start another.
    CHECK(raise() >= 0);
    std::this_thread::sleep_for(300ms);
    CHECK(times_started() == 1);

    // The stand-in has exited, and the daemon collected it: no zombie left.
    deadline = std::chrono::steady_clock::now() + 5s;
    while (zombie_children_of(daemon.pid) > 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(zombie_children_of(daemon.pid) == 0);

    // Now say hello as a window. Raise reaches it, and nothing new starts.
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name(kWindowPeerName)});
    REQUIRE(client.wait_for(Opcode::HelloAck).has_value());
    CHECK(raise() >= 0);
    const auto event = client.wait_for(Opcode::RaiseWindowEvent);
    REQUIRE(event.has_value());
    CHECK(event->empty()); // header-only
    CHECK(times_started() == 1);

    sd_bus_flush_close_unref(bus);
    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

TEST_CASE("quitting ends the daemon and tells the window (#803)", "[daemon]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-quit";
    Daemon daemon(name, {"--tone"});
    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client window(std::move(*reactor));
    REQUIRE(window.connect(name));
    window.send(Opcode::HelloReq, HelloBody{.name = make_peer_name(kWindowPeerName)});
    REQUIRE(window.wait_for(Opcode::AuthStatusEvent).has_value());

    SECTION("SIGTERM doesn't tell the window") {
        REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
        CHECK_FALSE(window.wait_for(Opcode::QuitEvent).has_value());
    }
    SECTION("amctl quit") {
        CHECK(run_amctl({"--name", name, "quit"}) == 0);
        CHECK(window.wait_for(Opcode::QuitEvent).has_value());
    }
    SECTION("closing the last window, with no tray icon to open it again") {
        window.send(Opcode::WindowClosingReq);
        CHECK(window.wait_for(Opcode::QuitEvent).has_value());
    }
    SECTION("MPRIS Quit") {
        sd_bus* bus = nullptr;
        if (sd_bus_open_user(&bus) < 0) {
            WARN("no D-Bus session bus here, skipping");
            return;
        }
        // The desktop gets its answer though the daemon is on its way out.
        CHECK(sd_bus_call_method(bus, ("org.mpris.MediaPlayer2." + name).c_str(),
                                 "/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2", "Quit",
                                 nullptr, nullptr, "") >= 0);
        sd_bus_flush_close_unref(bus);
        CHECK(window.wait_for(Opcode::QuitEvent).has_value());
    }
    CHECK(daemon.wait_for_exit(10s) == 0);
    CHECK_FALSE(std::filesystem::exists(dir.path / (name + ".sock")));
    CHECK_FALSE(std::filesystem::exists("/dev/shm" + daemon.telemetry));
}

// $XDG_RUNTIME_DIR has to be private: anyone who can write to it could swap
// the socket for their own. The daemon must refuse to start rather than use it.
// Otherwise a daemon that starts in between has its page's name removed.
TEST_CASE("a daemon that quits removes its telemetry page before it gives up its name (#621)",
          "[daemon]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-quit-order";
    Daemon daemon(name);
    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));

    // One inotify queue for both folders, so the events are in order.
    const int watch = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    REQUIRE(watch >= 0);
    REQUIRE(::inotify_add_watch(watch, "/dev/shm", IN_DELETE) >= 0);
    REQUIRE(::inotify_add_watch(watch, dir.path.c_str(), IN_DELETE) >= 0);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);

    const std::string page = daemon.telemetry.substr(1); // without shm_open()'s '/'
    const std::string socket = name + ".sock";
    std::vector<std::string> removed;
    alignas(inotify_event) std::array<char, 4096> buffer{};
    for (ssize_t got = 0; (got = ::read(watch, buffer.data(), buffer.size())) > 0;) {
        for (std::size_t at = 0; at < static_cast<std::size_t>(got);) {
            const auto* event = reinterpret_cast<const inotify_event*>(&buffer.at(at));
            const std::string file = event->len > 0 ? event->name : "";
            if (file == page || file == socket) {
                removed.push_back(file);
            }
            at += sizeof(inotify_event) + event->len;
        }
    }
    ::close(watch);
    CHECK(removed == std::vector{page, socket});
}

TEST_CASE("the daemon refuses a runtime dir other users can open", "[daemon]") {
    RuntimeDir dir;
    REQUIRE(::chmod(dir.path.c_str(), 0755) == 0);

    Daemon daemon(unique_name() + "-open-dir");
    CHECK(daemon.wait_for_exit(10s) == 1); // kExitSetupFailed
}

// The play queue (#129), driven with the tone so it runs without CEF. The
// tone never ends, so here only Next and Previous move through it; a song
// that ends moving on by itself needs the player page.
TEST_CASE("the daemon moves through its play queue and tells everyone", "[daemon][queue]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-queue";
    Daemon daemon(name, {"--tone-length", "60"});

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});

    auto next_track = [&] -> std::optional<TrackChangedBody> {
        auto payload = client.wait_for(Opcode::TrackChangedEvent);
        if (!payload) {
            return std::nullopt;
        }
        auto body = decode_body<TrackChangedBody>(*payload);
        REQUIRE(body.has_value());
        return *body;
    };
    // A QueueChangedEvent says the queue changed: its length and revision,
    // one more each time.
    std::optional<std::uint32_t> last_revision;
    auto queue_changed = [&] -> std::optional<QueueStatusBody> {
        auto payload = client.wait_for(Opcode::QueueChangedEvent);
        if (!payload) {
            return std::nullopt;
        }
        auto status = decode_body<QueueStatusBody>(*payload);
        REQUIRE(status.has_value());
        if (last_revision) {
            CHECK(status->revision == *last_revision + 1);
        }
        last_revision = status->revision;
        return *status;
    };
    // The list itself comes when asked for (QueueGetReq), to this client
    // only. (wait_for() skips what comes first, so ask after the events the
    // test waits for.)
    auto get_queue = [&] -> std::optional<QueueList> {
        const auto asked = client.send(Opcode::QueueGetReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, asked).has_value());
        auto payload = client.wait_for(Opcode::QueueListEvent);
        if (!payload) {
            return std::nullopt;
        }
        auto list = decode_queue_list(Opcode::QueueListEvent, *payload);
        REQUIRE(list.has_value());
        CHECK(list->revision == last_revision);
        return std::move(*list);
    };
    auto next_queue = [&] -> std::optional<QueueList> {
        const auto status = queue_changed();
        if (!status) {
            return std::nullopt;
        }
        auto list = get_queue();
        if (list) {
            CHECK(list->items.size() == status->count);
        }
        return list;
    };

    // After the hello: the track, then the queue, which is what the daemon
    // started with.
    auto track = next_track();
    REQUIRE(track.has_value());
    CHECK(track->queue_index == 0);
    auto queue = next_queue();
    REQUIRE(queue.has_value());
    CHECK(queue->current_index == 0);
    REQUIRE(queue->items.size() == 1);
    CHECK(queue->items[0].source == TrackSource::Tone);

    // Replace: ack, the new queue, then the switch to its current item.
    const QueueItem tone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};
    const std::vector three(3, tone);
    auto seq = client.send_queue(Opcode::QueueReplaceReq, 1, three);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    auto status = queue_changed();
    REQUIRE(status.has_value());
    CHECK(status->count == 3);
    track = next_track();
    REQUIRE(track.has_value());
    CHECK(track->queue_index == 1);
    queue = get_queue();
    REQUIRE(queue.has_value());
    CHECK(queue->current_index == 1);
    CHECK(queue->items.size() == 3);

    // Next, and Next again on the last item, which stops (#290) and keeps
    // the queue. Play starts it again.
    seq = client.send(Opcode::NextTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    track = next_track();
    REQUIRE(track.has_value());
    CHECK(track->queue_index == 2);
    seq = client.send(Opcode::NextTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    const auto stop_event = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(stop_event.has_value());
    CHECK(decode_body<PlaybackStateBody>(*stop_event)->state == PlaybackState::Stopped);
    seq = client.send(Opcode::PlayReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    const auto play_event = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(play_event.has_value());
    CHECK(decode_body<PlaybackStateBody>(*play_event)->state == PlaybackState::Playing);

    // Previous near the start goes back one...
    seq = client.send(Opcode::PreviousTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    track = next_track();
    REQUIRE(track.has_value());
    CHECK(track->queue_index == 1);

    // ...and further in, it starts this one again: a seek to 0.
    seq = client.send(Opcode::SeekReq, SeekBody{.position_micros = 30'000'000});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    auto state = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(state.has_value());
    CHECK(decode_body<PlaybackStateBody>(*state)->position_micros == 30'000'000);
    seq = client.send(Opcode::PreviousTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    state = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(state.has_value());
    CHECK(decode_body<PlaybackStateBody>(*state)->position_micros == 0);
    CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Playing);

    // Append: what plays doesn't change.
    seq = client.send_queue(Opcode::QueueAppendReq, 0, std::span(&tone, 1));
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    queue = next_queue();
    REQUIRE(queue.has_value());
    CHECK(queue->current_index == 1);
    CHECK(queue->items.size() == 4);

    // A list the decoder refuses: the index past the end.
    seq = client.send_queue(Opcode::QueueReplaceReq, 0, three, [](std::vector<std::byte>& frame) {
        frame[kFrameHeaderBytes + offsetof(QueueListHead, current_index)] = std::byte{3};
    });
    auto nak = client.wait_for_result(Opcode::CommandNak, seq);
    REQUIRE(nak.has_value());
    CHECK(nak->status == CommandStatus::BadRequest);

    // LoadTrackReq makes the queue one item again.
    seq = client.send(Opcode::LoadTrackReq, tone);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    status = queue_changed();
    REQUIRE(status.has_value());
    CHECK(status->count == 1);
    track = next_track();
    REQUIRE(track.has_value());
    CHECK(track->queue_index == 0);
    queue = get_queue();
    REQUIRE(queue.has_value());
    CHECK(queue->current_index == 0);
    CHECK(queue->items.size() == 1);

    // The media keys: Next moves on, and on the last item it stops.
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) {
        WARN("no D-Bus session bus here, skipping the MPRIS part");
    } else {
        const std::string bus_name = "org.mpris.MediaPlayer2." + name;
        auto press = [&](const char* method) {
            CHECK(sd_bus_call_method(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                     "org.mpris.MediaPlayer2.Player", method, nullptr, nullptr,
                                     "") >= 0);
        };
        seq = client.send_queue(Opcode::QueueReplaceReq, 0, std::span(three).first(2));
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        track = next_track();
        REQUIRE(track.has_value());
        CHECK(track->queue_index == 0);
        press("Next");
        track = next_track();
        REQUIRE(track.has_value());
        CHECK(track->queue_index == 1);
        press("Previous");
        track = next_track();
        REQUIRE(track.has_value());
        CHECK(track->queue_index == 0);
        press("Next");
        REQUIRE(next_track().has_value());
        press("Next"); // the last item: stop
        bool stopped = false;
        while (!stopped) {
            state = client.wait_for(Opcode::PlaybackStateEvent);
            REQUIRE(state.has_value());
            stopped = decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Stopped;
        }
        sd_bus_flush_close_unref(bus);
    }

    // amctl: replace, next, previous, and the queue printed with what plays marked.
    CHECK(run_amctl({"--name", name, "queue", "tone", "tone", "tone"}) == 0);
    CHECK(run_amctl({"--name", name, "next"}) == 0);
    CHECK(run_amctl({"--name", name, "next"}) == 0);
    CHECK(run_amctl({"--name", name, "next"}) == 0); // nothing after the last: it stops
    CHECK(run_amctl({"--name", name, "previous"}) == 0);
    CHECK(run_amctl({"--name", name, "queue", "add", "tone"}) == 0);
    const auto queue_file = dir.path / "queue.txt";
    CHECK(wait_for_amctl(start_amctl({"--name", name, "queue"}, queue_file)) == 0);
    CHECK(read_file(queue_file) == "queue     4 items\n"
                                   "     1  tone\n"
                                   ">    2  tone\n"
                                   "     3  tone\n"
                                   "     4  tone\n");
    CHECK(wait_for_amctl(start_amctl({"--name", name, "queue", "--json"}, queue_file)) == 0);
    const std::string queue_json = read_file(queue_file);
    CHECK(queue_json.starts_with("{\"queue\":{\"current_index\":1,\"revision\":"));
    CHECK(queue_json.ends_with(",{\"source\":\"tone\",\"catalog_id\":0}]}}\n"));

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// Editing the queue (#466) and shuffle (#468) through amctl, down to an empty
// queue. What the daemon answers in each case is in test_control_server.cpp.
TEST_CASE("amctl edits the daemon's queue", "[daemon][queue][amctl]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-edits";
    Daemon daemon(name, {"--tone-length", "60"});
    const auto shm = open_telemetry(name);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());

    const auto queue_file = dir.path / "queue.txt";
    auto shown = [&] {
        CHECK(wait_for_amctl(start_amctl({"--name", name, "queue"}, queue_file)) == 0);
        return read_file(queue_file);
    };
    CHECK(run_amctl({"--name", name, "queue", "next", "tone", "tone"}) == 0);
    CHECK(run_amctl({"--name", name, "queue", "play", "2"}) == 0);
    CHECK(shown() == "queue     3 items\n     1  tone\n>    2  tone\n     3  tone\n");
    CHECK(run_amctl({"--name", name, "queue", "move", "2", "3"}) == 0);
    CHECK(shown() == "queue     3 items\n     1  tone\n     2  tone\n>    3  tone\n");
    CHECK(run_amctl({"--name", name, "queue", "remove", "4"}) == 1);
    CHECK(run_amctl({"--name", name, "shuffle", "on"}) == 0);
    CHECK(page.read().shuffle == 1);

    // What plays, and the last: the daemon stops on the new last one.
    CHECK(run_amctl({"--name", name, "queue", "remove", "3"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(shown() == "queue     2 items\n     1  tone\n>    2  tone\n");
    CHECK(run_amctl({"--name", name, "queue", "clear"}) == 0);
    CHECK(shown() == "queue     1 item\n>    1  tone\n");
    CHECK(run_amctl({"--name", name, "queue", "remove", "1"}) == 0);
    CHECK(shown() == "queue     0 items\n");
    CHECK(run_amctl({"--name", name, "queue", "clear"}) == 0);

    // As at start: what's queued next plays.
    CHECK(run_amctl({"--name", name, "queue", "next", "tone"}) == 0);
    CHECK(telemetry_shows(page, PlaybackState::Playing));
    CHECK(page.read().shuffle == 1);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// Repeat All (#318): Next on the last item goes to the first, and Previous
// early on the first goes to the last. What happens when a song ends is in
// test_playback.cpp: only an Apple Music song ends by itself.
TEST_CASE("with repeat All the daemon's queue goes round", "[daemon][queue][repeat]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-repeat";
    Daemon daemon(name, {"--tone-length", "60"});

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    REQUIRE(client.wait_for(Opcode::PlaybackStateEvent).has_value());
    REQUIRE(client.wait_for(Opcode::TrackChangedEvent).has_value());

    auto next_index = [&] -> std::optional<std::uint32_t> {
        auto payload = client.wait_for(Opcode::TrackChangedEvent);
        if (!payload) {
            return std::nullopt;
        }
        auto body = decode_body<TrackChangedBody>(*payload);
        REQUIRE(body.has_value());
        return body->queue_index;
    };

    auto seq = client.send(Opcode::SetRepeatModeReq, SetRepeatModeBody{.mode = RepeatMode::All});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    auto event = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(event.has_value());
    CHECK(decode_body<PlaybackStateBody>(*event)->repeat_mode == RepeatMode::All);

    // The mode stays when the queue is replaced.
    const QueueItem tone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};
    const std::vector three(3, tone);
    seq = client.send_queue(Opcode::QueueReplaceReq, 2, three);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(next_index() == 2u);

    seq = client.send(Opcode::NextTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(next_index() == 0u);

    seq = client.send(Opcode::PreviousTrackReq); // near the start of the first
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(next_index() == 2u);

    // amctl: back to Off, and Next on the last item stops again.
    CHECK(run_amctl({"--name", name, "repeat", "off"}) == 0);
    event = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(event.has_value());
    CHECK(decode_body<PlaybackStateBody>(*event)->repeat_mode == RepeatMode::Off);
    seq = client.send(Opcode::NextTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    event = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(event.has_value());
    CHECK(decode_body<PlaybackStateBody>(*event)->state == PlaybackState::Stopped);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// Previous on a stopped item with a length loads it again rather than
// seeking to 0: a seek would turn Stopped into Paused. The first item always
// restarts in place, so this needs no position.
TEST_CASE("Previous on a stopped item keeps it stopped", "[daemon][queue]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-previous-stopped";
    Daemon daemon(name, {"--tone-length", "60"});

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    REQUIRE(client.wait_for(Opcode::TrackChangedEvent).has_value());

    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());

    auto seq = client.send(Opcode::StopReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    REQUIRE(client.wait_for(Opcode::PlaybackStateEvent).has_value()); // the stop

    seq = client.send(Opcode::PreviousTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    auto state = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(state.has_value());
    CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Stopped);
    CHECK(decode_body<PlaybackStateBody>(*state)->position_micros == 0);
    // The page is written before the event goes out.
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    auto track = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track.has_value());
    CHECK(decode_body<TrackChangedBody>(*track)->queue_index == 0);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// A stopped item's position counts as 0, so Previous goes to the item before
// rather than starting this one again. The audio path only rewinds the
// position once its fade-out is done, and with --no-audio never, so the
// position it reports after a stop is still where the item was.
TEST_CASE("Previous on a stopped item further in goes back one", "[daemon][queue]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-previous-stopped-in";
    Daemon daemon(name, {"--tone-length", "60"});

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    REQUIRE(client.wait_for(Opcode::TrackChangedEvent).has_value());

    const QueueItem tone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};
    const std::vector two(2, tone);
    auto seq = client.send_queue(Opcode::QueueReplaceReq, 1, two);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    auto track = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track.has_value());
    REQUIRE(decode_body<TrackChangedBody>(*track)->queue_index == 1);

    seq = client.send(Opcode::SeekReq, SeekBody{.position_micros = 30'000'000});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    seq = client.send(Opcode::StopReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());

    seq = client.send(Opcode::PreviousTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    track = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track.has_value());
    CHECK(decode_body<TrackChangedBody>(*track)->queue_index == 0);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// Previous on the first item always starts it again, wherever it is. With a
// length that's a seek to 0, which says the new position and keeps the play
// state; without one (the tone with no --tone-length) it loads the item
// again, which says what plays.
TEST_CASE("Previous on the first item starts it again", "[daemon][queue]") {
    RuntimeDir dir;
    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());

    SECTION("with a length, a seek to 0") {
        const std::string name = unique_name() + "-previous-first";
        Daemon daemon(name, {"--tone-length", "60"});
        Client client(std::move(*reactor));
        REQUIRE(client.connect(name));
        client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
        REQUIRE(client.wait_for(Opcode::QueueChangedEvent).has_value()); // after its state, track

        auto seq = client.send(Opcode::PauseReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        REQUIRE(client.wait_for(Opcode::PlaybackStateEvent).has_value()); // the pause
        seq = client.send(Opcode::PreviousTrackReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        const auto state = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(state.has_value());
        CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Paused);
        CHECK(decode_body<PlaybackStateBody>(*state)->position_micros == 0);

        REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
        CHECK(daemon.wait_for_exit(10s) == 0);
    }

    SECTION("without one, a load") {
        const std::string name = unique_name() + "-previous-tone";
        Daemon daemon(name);
        Client client(std::move(*reactor));
        REQUIRE(client.connect(name));
        client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
        REQUIRE(client.wait_for(Opcode::QueueChangedEvent).has_value());

        const auto seq = client.send(Opcode::PreviousTrackReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        const auto state = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(state.has_value());
        CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Playing);
        const auto track = client.wait_for(Opcode::TrackChangedEvent);
        REQUIRE(track.has_value());
        CHECK(decode_body<TrackChangedBody>(*track)->queue_index == 0);
        CHECK(decode_body<TrackChangedBody>(*track)->source == TrackSource::Tone);

        REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
        CHECK(daemon.wait_for_exit(10s) == 0);
    }
}

// A stop someone asked for lasts: Next to another item, or a load, keeps it
// stopped. Next on the last item, from a client or the media keys, asks the
// player to stop (#290), and a stopped one has nothing to change.
TEST_CASE("a stopped queue stays stopped as it moves", "[daemon][queue]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-stopped-queue";
    Daemon daemon(name, {"--tone-length", "60"});

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    REQUIRE(client.wait_for(Opcode::QueueChangedEvent).has_value());

    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());

    const QueueItem tone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};
    const std::vector two(2, tone);
    auto seq = client.send_queue(Opcode::QueueReplaceReq, 0, two);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    auto track = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track.has_value());
    REQUIRE(decode_body<TrackChangedBody>(*track)->queue_index == 0);

    seq = client.send(Opcode::StopReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    REQUIRE(client.wait_for(Opcode::PlaybackStateEvent).has_value()); // the stop

    // Next: the switch says where it is before what plays, both Stopped.
    seq = client.send(Opcode::NextTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    auto state = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(state.has_value());
    CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Stopped);
    track = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track.has_value());
    CHECK(decode_body<TrackChangedBody>(*track)->queue_index == 1);
    CHECK(page.read().playback_state == PlaybackState::Stopped);

    // Next on the last item: a stop, which changes nothing here. The asker
    // still gets the state after the ack, as after a switch (amctl waits for
    // it), and it says Stopped.
    seq = client.send(Opcode::NextTrackReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    state = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(state.has_value());
    CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Stopped);
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(run_amctl({"--name", name, "next"}) == 0); // the same from amctl

    // The media keys' Next on the last item, while stopped: nothing to say.
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) {
        WARN("no D-Bus session bus here, skipping the MPRIS part");
    } else {
        const std::string bus_name = "org.mpris.MediaPlayer2." + name;
        CHECK(sd_bus_call_method(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                 "org.mpris.MediaPlayer2.Player", "Next", nullptr, nullptr,
                                 "") >= 0);
        sd_bus_flush_close_unref(bus);
        // The call returns once the daemon has handled the key, so an event
        // it caused would come before the Pong of a Ping sent now.
        client.send(Opcode::Ping);
        std::vector<Opcode> skipped;
        REQUIRE(client.wait_for(Opcode::Pong, &skipped).has_value());
        CHECK(std::ranges::find(skipped, Opcode::PlaybackStateEvent) == skipped.end());
        CHECK(page.read().playback_state == PlaybackState::Stopped);
    }

    // A load keeps it stopped too.
    seq = client.send(Opcode::LoadTrackReq, tone);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    state = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(state.has_value());
    CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Stopped);
    track = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track.has_value());
    CHECK(decode_body<TrackChangedBody>(*track)->queue_index == 0);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// #174: a switch holds the audio path at Stopped until the old source has
// faded out, and a seek holds it at Paused. A Stop or a Pause that arrives
// meanwhile still counts: it's what the switch or the seek ends in. Each pair
// of requests goes out back to back, so the second one usually lands while
// the first is under way (with --no-audio, before the next tick); landing
// after it has to end the same way.
TEST_CASE("a stop during a switch, or a pause during a seek, is what it ends in",
          "[daemon][queue][seek]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-held-state";
    Daemon daemon(name, {"--tone-length", "60"});

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    REQUIRE(client.wait_for(Opcode::QueueChangedEvent).has_value());

    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(page.read().playback_state == PlaybackState::Playing);

    // Reads until the second request's ack is in and `done` has seen the
    // first one finish, then until the Pong of a Ping sent after that, so
    // nothing either of them caused is still on its way. Returns the last
    // PlaybackStateEvent.
    auto settle = [&](std::uint64_t second,
                      const std::function<bool(const Client::Message&)>& done) {
        std::optional<PlaybackStateBody> last;
        bool acked = false;
        bool finished = false;
        bool pinged = false;
        bool ponged = false;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (auto message = client.next_message(deadline)) {
            if (message->opcode == Opcode::PlaybackStateEvent) {
                const auto state = decode_body<PlaybackStateBody>(message->payload);
                REQUIRE(state.has_value());
                last = *state;
            }
            if (message->opcode == Opcode::CommandAck) {
                const auto result = decode_body<CommandResultBody>(message->payload);
                REQUIRE(result.has_value());
                acked = acked || result->request_seq_id == second;
            }
            finished = finished || done(*message);
            if (message->opcode == Opcode::Pong) {
                ponged = true;
                break;
            }
            if (acked && finished && !pinged) {
                client.send(Opcode::Ping);
                pinged = true;
            }
        }
        CHECK(ponged);
        return last;
    };

    SECTION("a stop during a switch") {
        const QueueItem tone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};
        const auto load = client.send(Opcode::LoadTrackReq, tone);
        const auto stop = client.send(Opcode::StopReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, load).has_value());
        const auto last = settle(stop, [](const Client::Message& message) {
            return message.opcode == Opcode::TrackChangedEvent;
        });
        REQUIRE(last.has_value());
        CHECK(last->state == PlaybackState::Stopped);
        CHECK(page.read().playback_state == PlaybackState::Stopped);
    }
    SECTION("a pause during a seek") {
        constexpr std::uint64_t kTo = 30'000'000;
        const auto seek = client.send(Opcode::SeekReq, SeekBody{.position_micros = kTo});
        const auto pause = client.send(Opcode::PauseReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seek).has_value());
        // The seek is done once a state says it's there; until then the
        // position is the old one, a moment after the start.
        const auto last = settle(pause, [](const Client::Message& message) {
            if (message.opcode != Opcode::PlaybackStateEvent) {
                return false;
            }
            const auto state = decode_body<PlaybackStateBody>(message.payload);
            return state.has_value() && state->position_micros >= kTo;
        });
        REQUIRE(last.has_value());
        CHECK(last->state == PlaybackState::Paused);
        CHECK(last->position_micros >= kTo);
        CHECK(page.read().playback_state == PlaybackState::Paused);
    }

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// The telemetry page is current when the ack of a Play, Pause, Stop or volume
// change arrives: the daemon publishes before it answers, without waiting
// for the timer's tick (#207). One read, no waiting.
TEST_CASE("the telemetry page is current when a command's ack arrives", "[daemon]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-ack-telemetry";
    Daemon daemon(name);

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    REQUIRE(client.wait_for(Opcode::QueueChangedEvent).has_value());

    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing));

    auto seq = client.send(Opcode::PauseReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(page.read().playback_state == PlaybackState::Paused);

    seq = client.send(Opcode::PlayReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(page.read().playback_state == PlaybackState::Playing);

    seq = client.send(Opcode::SetVolumeReq, SetVolumeBody{.volume_percent = 40});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(page.read().volume_percent == 40);

    seq = client.send(Opcode::StopReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(page.read().playback_state == PlaybackState::Stopped);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// With no options the daemon starts quiet with nothing loaded (#166, #181).
// --tone (which the other tests pass) plays the tone from the start.
// #190: the audio path's own state is held at Stopped for a switch and at
// Paused for a seek, but clients and the telemetry page show the state it
// ends in, so a seek of a playing song never shows Paused, and a Play during
// a switch is seen at once.
TEST_CASE("clients and telemetry show the state a switch or a seek ends in (#190)",
          "[daemon][queue][seek]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-shown-state";
    Daemon daemon(name, {"--tone-length", "60"});

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    REQUIRE(client.wait_for(Opcode::QueueChangedEvent).has_value());

    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing));

    SECTION("a seek of a playing song shows Playing throughout") {
        constexpr std::uint64_t kTo = 30'000'000;
        const auto seek = client.send(Opcode::SeekReq, SeekBody{.position_micros = kTo});
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seek).has_value());
        // Until the seek is done (a state at its position), every state
        // event and every look at the page says Playing.
        bool arrived = false;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!arrived) {
            const auto message = client.next_message(deadline);
            REQUIRE(message.has_value());
            CHECK(page.read().playback_state == PlaybackState::Playing);
            if (message->opcode == Opcode::PlaybackStateEvent) {
                const auto state = decode_body<PlaybackStateBody>(message->payload);
                REQUIRE(state.has_value());
                CHECK(state->state == PlaybackState::Playing);
                arrived = state->position_micros >= kTo;
            }
        }
    }
    SECTION("a play during a switch is acked and seen at once") {
        const auto stop = client.send(Opcode::StopReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, stop).has_value());
        REQUIRE(client.wait_for(Opcode::PlaybackStateEvent).has_value());
        REQUIRE(telemetry_shows(page, PlaybackState::Stopped));

        const QueueItem tone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};
        const auto load = client.send(Opcode::LoadTrackReq, tone);
        const auto play = client.send(Opcode::PlayReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, load).has_value());
        REQUIRE(client.wait_for_result(Opcode::CommandAck, play).has_value());
        // The event the Play caused: Playing, whether the switch is done or
        // not, and the page agrees by then.
        const auto event = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(event.has_value());
        const auto state = decode_body<PlaybackStateBody>(*event);
        REQUIRE(state.has_value());
        CHECK(state->state == PlaybackState::Playing);
        CHECK(page.read().playback_state == PlaybackState::Playing);
    }

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// With no options the daemon starts quiet with nothing loaded (#166, #181).
// --tone (which the other tests pass) plays the tone from the start.
TEST_CASE("the daemon starts stopped with nothing loaded unless asked to play", "[daemon]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-quiet";
    Daemon daemon(name, {}, Start::Quiet);
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (run_amctl({"--name", name, "status"}) != 0) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(20ms);
    }
    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(page.read().duration_micros == 0);

    // Connect over IPC: initial track is None and the queue is empty.
    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    REQUIRE(client.wait_for(Opcode::HelloAck).has_value());
    auto state_payload = client.wait_for(Opcode::PlaybackStateEvent);
    REQUIRE(state_payload.has_value());
    CHECK(decode_body<PlaybackStateBody>(*state_payload)->state == PlaybackState::Stopped);
    auto track_payload = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(track_payload.has_value());
    const auto initial_track = decode_body<TrackChangedBody>(*track_payload);
    REQUIRE(initial_track.has_value());
    CHECK(initial_track->source == TrackSource::None);
    CHECK(initial_track->queue_index == am::common::kNoQueueIndex);
    CHECK(track_title(*initial_track).empty());
    auto queue_payload = client.wait_for(Opcode::QueueChangedEvent);
    REQUIRE(queue_payload.has_value());
    CHECK(decode_body<QueueStatusBody>(*queue_payload)->count == 0);

    const auto get_seq = client.send(Opcode::QueueGetReq);
    REQUIRE(client.wait_for_result(Opcode::CommandAck, get_seq).has_value());
    auto list_payload = client.wait_for(Opcode::QueueListEvent);
    REQUIRE(list_payload.has_value());
    const auto initial_queue = decode_queue_list(Opcode::QueueListEvent, *list_payload);
    REQUIRE(initial_queue.has_value());
    CHECK(initial_queue->items.empty());
    CHECK(initial_queue->current_index == am::common::kNoQueueIndex);

    // The repeat mode can be set with nothing loaded (#318).
    CHECK(run_amctl({"--name", name, "repeat", "all"}) == 0);
    CHECK(page.read().repeat_mode == RepeatMode::All);
    CHECK(page.read().playback_state == PlaybackState::Stopped);

    // Play, Pause, Stop and toggle are no-ops; Next, Previous and Seek fail.
    CHECK(run_amctl({"--name", name, "play"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(run_amctl({"--name", name, "toggle"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(run_amctl({"--name", name, "pause"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(run_amctl({"--name", name, "stop"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(run_amctl({"--name", name, "next"}) == 1);
    CHECK(run_amctl({"--name", name, "previous"}) == 1);
    CHECK(run_amctl({"--name", name, "seek", "10"}) == 1);

    // amctl queue and watch show "nothing loaded" and an empty queue.
    const auto queue_file = dir.path / "quiet-queue.txt";
    CHECK(wait_for_amctl(start_amctl({"--name", name, "queue"}, queue_file)) == 0);
    CHECK(read_file(queue_file) == "queue     0 items\n");

    const auto track_file = dir.path / "quiet-track.txt";
    CHECK(wait_for_amctl(start_amctl({"--name", name, "current"}, track_file)) == 0);
    CHECK(read_file(track_file) == "track     nothing loaded\n");

    const auto watch_file = dir.path / "quiet-watch.txt";
    const pid_t watcher = start_amctl({"--name", name, "watch"}, watch_file);
    REQUIRE(watcher > 0);
    const auto watch_deadline = std::chrono::steady_clock::now() + 5s;
    while (read_file(watch_file).find("queue     0 items") == std::string::npos) {
        REQUIRE(std::chrono::steady_clock::now() < watch_deadline);
        std::this_thread::sleep_for(10ms);
    }
    CHECK(read_file(watch_file).find("track     nothing loaded") != std::string::npos);

    const auto watch_json_file = dir.path / "quiet-watch.json";
    const pid_t json_watcher = start_amctl({"--name", name, "watch", "--json"}, watch_json_file);
    REQUIRE(json_watcher > 0);
    const auto json_deadline = std::chrono::steady_clock::now() + 5s;
    while (read_file(watch_json_file).find("{\"queue\":") == std::string::npos) {
        REQUIRE(std::chrono::steady_clock::now() < json_deadline);
        std::this_thread::sleep_for(10ms);
    }
    const std::string watched_json = read_file(watch_json_file);
    CHECK(watched_json.find("{\"track\":{\"source\":\"none\",\"catalog_id\":0,") !=
          std::string::npos);
    CHECK(watched_json.find("\"items\":[]}}") != std::string::npos);

    // MPRIS reports no track and ignores Play / PlayPause while nothing is loaded.
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) {
        WARN("no D-Bus session bus here, skipping the MPRIS part");
    } else {
        const std::string bus_name = "org.mpris.MediaPlayer2." + name;
        sd_bus_message* reply = nullptr;
        REQUIRE(sd_bus_get_property(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                    "org.mpris.MediaPlayer2.Player", "Metadata", nullptr, &reply,
                                    "a{sv}") >= 0);
        REQUIRE(sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0);
        // MPRIS represents "nothing loaded" as a single mpris:trackid = NoTrack entry.
        REQUIRE(sd_bus_message_enter_container(reply, 'e', "sv") == 1);
        const char* key = nullptr;
        const char* track_id = nullptr;
        REQUIRE(sd_bus_message_read_basic(reply, 's', static_cast<void*>(&key)) >= 0);
        CHECK(std::string_view(key) == "mpris:trackid");
        REQUIRE(sd_bus_message_enter_container(reply, 'v', "o") >= 0);
        REQUIRE(sd_bus_message_read_basic(reply, 'o', static_cast<void*>(&track_id)) >= 0);
        CHECK(std::string_view(track_id) == "/org/mpris/MediaPlayer2/TrackList/NoTrack");
        REQUIRE(sd_bus_message_exit_container(reply) >= 0);
        REQUIRE(sd_bus_message_exit_container(reply) >= 0);
        CHECK(sd_bus_message_enter_container(reply, 'e', "sv") == 0);
        sd_bus_message_unref(reply);

        CHECK(sd_bus_call_method(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                 "org.mpris.MediaPlayer2.Player", "Play", nullptr, nullptr,
                                 "") >= 0);
        CHECK(sd_bus_call_method(bus, bus_name.c_str(), "/org/mpris/MediaPlayer2",
                                 "org.mpris.MediaPlayer2.Player", "PlayPause", nullptr, nullptr,
                                 "") >= 0);
        CHECK(page.read().playback_state == PlaybackState::Stopped);
        sd_bus_flush_close_unref(bus);
    }

    // Appending to an empty queue loads item 0 and plays it (nobody asked for a Stop).
    CHECK(run_amctl({"--name", name, "queue", "add", "tone"}) == 0);
    CHECK(telemetry_shows(page, PlaybackState::Playing));
    // A Stop someone asked for carries over to the next load, as before #166.
    CHECK(run_amctl({"--name", name, "stop"}) == 0);
    CHECK(run_amctl({"--name", name, "load", "tone"}) == 0);
    CHECK(run_amctl({"--name", name, "status"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(run_amctl({"--name", name, "play"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Playing);
    CHECK(wait_for_amctl(start_amctl({"--name", name, "current", "--json"}, track_file)) == 0);
    CHECK(read_file(track_file).starts_with("{\"track\":{\"source\":\"tone\",\"catalog_id\":0,"));

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
    CHECK(wait_for_amctl(watcher) == 0);
    CHECK(wait_for_amctl(json_watcher) == 0);
}

TEST_CASE("amctl help needs no daemon", "[daemon][amctl]") {
    RuntimeDir dir;
    const auto file = dir.path / "help.txt";
    CHECK(wait_for_amctl(start_amctl({"--name", unique_name(), "--help"}, file)) == 0);
    CHECK(read_file(file) == am::amctl::kUsage);
}

TEST_CASE("amctl drives the daemon", "[daemon][amctl]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-amctl";

    // No daemon yet: every command fails with exit code 1.
    CHECK(run_amctl({"--name", name, "status"}) == 1);
    CHECK(run_amctl({"--name", name, "pause"}) == 1);

    Daemon daemon(name);
    // Wait until it's listening; status works once the telemetry page exists,
    // which the daemon creates after its socket.
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (run_amctl({"--name", name, "status"}) != 0) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(20ms);
    }

    auto shm = ShmMapping::open_read_only(name + "_telemetry_v2", kTelemetryPageSize);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());

    // The daemon updates the page before it acks a command, so the new state
    // is there the moment amctl returns, with no waiting for the next tick.
    CHECK(run_amctl({"--name", name, "pause"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Paused);
    CHECK(run_amctl({"--name", name, "play"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Playing);
    CHECK(run_amctl({"--name", name, "stop"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Stopped);
    CHECK(run_amctl({"--name", name, "volume", "30"}) == 0);
    CHECK(page.read().volume_percent == 30);
    CHECK(run_amctl({"--name", name, "repeat", "one"}) == 0);
    CHECK(page.read().repeat_mode == RepeatMode::One);
    CHECK(run_amctl({"--name", name, "repeat", "sometimes"}) == 2);
    CHECK(run_amctl({"--name", name, "shuffle", "on"}) == 0);
    CHECK(page.read().shuffle == 1);
    CHECK(run_amctl({"--name", name, "shuffle", "off"}) == 0);
    CHECK(page.read().shuffle == 0);

    // toggle plays when stopped or paused, and pauses when playing.
    CHECK(run_amctl({"--name", name, "toggle"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Playing);
    CHECK(run_amctl({"--name", name, "toggle"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Paused);

    CHECK(run_amctl({"--name", name, "ping"}) == 0);
    CHECK(run_amctl({"--name", name, "seek", "1:00"}) == 1); // the tone has no length
    CHECK(run_amctl({"--name", name, "load", "tone"}) == 0);
    CHECK(telemetry_shows(page, PlaybackState::Paused)); // carried over, once the switch is done
    if (!AM_DAEMON_HAS_CEF) {
        CHECK(run_amctl({"--name", name, "load", "clear-film"}) == 1);
    }
    if (!AM_DAEMON_PLAYS_SONGS) {
        // A song needs a browser, and amctl says that's why.
        const auto out = dir.path / "load-song.txt";
        CHECK(wait_for_amctl(start_amctl({"--name", name, "load", "song", "1440833098"}, out)) ==
              1);
        CHECK(read_file(out) == "load song 1440833098: this daemon was built without CEF, so it "
                                "can only play the tone\n");
    }
    CHECK(run_amctl({"--name", name, "load", "song", "0"}) == 2);

    const auto json_file = dir.path / "status.json";
    CHECK(wait_for_amctl(start_amctl({"--name", name, "status", "--json"}, json_file)) == 0);
    const std::string json = read_file(json_file);
    CHECK(json.starts_with("{\"state\":\"paused\","));
    CHECK(json.find("\"volume_percent\":30,") != std::string::npos);
    CHECK(json.find("\"repeat\":\"one\",\"shuffle\":false,") != std::string::npos);

    // Bad arguments never reach the daemon.
    CHECK(run_amctl({"--name", name, "volume", "101"}) == 2);
    CHECK(run_amctl({"--name", name, "rewind"}) == 2);

    // watch prints the current state, then each change, and stops cleanly
    // when the daemon quits.
    const auto watch_file = dir.path / "watch.txt";
    const pid_t watcher = start_amctl({"--name", name, "watch", "--json"}, watch_file);
    REQUIRE(watcher > 0);
    const auto first_line = std::chrono::steady_clock::now() + 5s;
    // The queue comes last of what the hello brings: amctl asks for it when
    // the QueueChangedEvent arrives.
    while (read_file(watch_file).find("{\"queue\":") == std::string::npos) {
        REQUIRE(std::chrono::steady_clock::now() < first_line);
        std::this_thread::sleep_for(10ms);
    }
    CHECK(run_amctl({"--name", name, "play"}) == 0);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
    CHECK(wait_for_amctl(watcher) == 0);
    const std::string watched = read_file(watch_file);
    CHECK(watched.starts_with("{\"state\":\"paused\","));
    CHECK(watched.find("\"repeat\":\"one\",\"shuffle\":false}") != std::string::npos);
    CHECK(watched.find("{\"state\":\"playing\",") != std::string::npos);
    // And the track, with its metadata (#106).
    CHECK(watched.find("{\"track\":{\"source\":\"tone\",\"catalog_id\":0,") != std::string::npos);
    CHECK(watched.find("\"title\":\"440 Hz test tone\",\"artist\":\"" + std::string(kAppName) +
                       "\",\"album\":\"\",\"artwork_url\":\"\",") != std::string::npos);
    // And the queue (#129): the track says which item it is.
    CHECK(watched.find(",\"queue_index\":0}}") != std::string::npos);
    // (Its revision is 3: shuffle on, shuffle off and `load tone` above.)
    CHECK(watched.find(
              "{\"queue\":{\"current_index\":0,\"revision\":3,\"items\":[{\"source\":\"tone\","
              "\"catalog_id\":0}]}}") != std::string::npos);
}

namespace {

std::optional<AuthState> next_auth_state(Client& client) {
    auto payload = client.wait_for(Opcode::AuthStatusEvent);
    if (!payload) {
        return std::nullopt;
    }
    auto body = decode_body<AuthStatusBody>(*payload);
    REQUIRE(body.has_value());
    return body->state;
}

} // namespace

// The daemon looks under a service nobody has signed in to (daemon_process.hpp),
// so it finds no sign-in, or no keyring at all on a machine without one.
TEST_CASE("the daemon says where the Apple ID sign-in stands", "[daemon][auth]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-auth";
    Daemon daemon(name);

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});

    // After the hello, the state as it is; if the keyring is still being
    // read, another event follows once it's done.
    auto state = next_auth_state(client);
    REQUIRE(state.has_value());
    if (*state == AuthState::Checking) {
        state = next_auth_state(client);
        REQUIRE(state.has_value());
    }
    CHECK((*state == AuthState::SignedOut || *state == AuthState::Unavailable));
    const AuthState settled = *state;

    // A query: an ack, then the state, to the asker.
    auto seq = client.send(Opcode::AuthEscalationReq,
                           AuthEscalationBody{.action = AuthAction::Query, .reserved = {}});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(next_auth_state(client) == settled);

    // Signing in needs a browser to serve the sign-in page, which a daemon
    // without one can't; with no keyring there'd be nowhere to keep it anyway.
    // A daemon with one would start it and read the keyring for the developer
    // token, so it isn't asked, here or through amctl below.
    const bool refuses_sign_in = !AM_DAEMON_PLAYS_SONGS || settled != AuthState::SignedOut;
    std::optional<CommandResultBody> nak;
    if (refuses_sign_in) {
        seq = client.send(Opcode::AuthEscalationReq,
                          AuthEscalationBody{.action = AuthAction::SignIn, .reserved = {}});
        nak = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(nak.has_value());
        CHECK(nak->status == (settled == AuthState::SignedOut ? CommandStatus::NotSupported
                                                              : CommandStatus::Failed));
    }

    // Signing out with nobody signed in still works and still says so; with
    // no keyring there's nothing to sign out of.
    seq = client.send(Opcode::AuthEscalationReq,
                      AuthEscalationBody{.action = AuthAction::SignOut, .reserved = {}});
    if (settled == AuthState::SignedOut) {
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        CHECK(next_auth_state(client) == AuthState::SignedOut);
    } else {
        nak = client.wait_for_result(Opcode::CommandNak, seq);
        REQUIRE(nak.has_value());
        CHECK(nak->status == CommandStatus::Failed);
    }

    // A header with no body is refused.
    seq = client.send(Opcode::AuthEscalationReq);
    nak = client.wait_for_result(Opcode::CommandNak, seq);
    REQUIRE(nak.has_value());
    CHECK(nak->status == CommandStatus::BadRequest);

    // The same through amctl.
    CHECK(run_amctl({"--name", name, "auth"}) == 0);
    if (refuses_sign_in) {
        CHECK(run_amctl({"--name", name, "auth", "sign-in"}) == 1);
    }
    CHECK(run_amctl({"--name", name, "auth", "sign-out"}) ==
          (settled == AuthState::SignedOut ? 0 : 1));
    CHECK(run_amctl({"--name", name, "auth", "now"}) == 2);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

TEST_CASE("a keyring that wouldn't open is read again on a query", "[daemon][auth]") {
    // A keyring on a bus of the test's own that answers every call the way
    // a locked one whose password prompt was dismissed does.
    const am::test::PrivateBus bus("daemon-auth-locked");
    if (!bus.running()) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    const am::test::TestKeyring keyring(bus, "org.freedesktop.Secret.Error.IsLocked");
    REQUIRE(keyring.running());
    RuntimeDir dir;
    const std::string name = unique_name() + "-auth-locked";
    Daemon daemon(name);

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    auto next_status = [&] {
        auto payload = client.wait_for(Opcode::AuthStatusEvent);
        REQUIRE(payload.has_value());
        auto body = decode_body<AuthStatusBody>(*payload);
        REQUIRE(body.has_value());
        return *body;
    };

    // There's a keyring, but it wouldn't be read: Unavailable, and the
    // problem says why, on this event and the ones after it.
    auto status = next_status();
    if (status.state == AuthState::Checking) {
        status = next_status();
    }
    CHECK(status.state == AuthState::Unavailable);
    CHECK(status.problem == AuthProblem::VaultRefused);

    // A query reads it again: Checking to the asker, then the result.
    const auto seq = client.send(Opcode::AuthEscalationReq,
                                 AuthEscalationBody{.action = AuthAction::Query, .reserved = {}});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    status = next_status();
    CHECK(status.state == AuthState::Checking);
    CHECK(status.problem == AuthProblem::None); // a new attempt
    status = next_status();
    CHECK(status.state == AuthState::Unavailable);
    CHECK(status.problem == AuthProblem::VaultRefused);

    // amctl waits for that read rather than printing "checking", and says
    // which kind of Unavailable it is.
    const std::filesystem::path out = dir.path / "auth.txt";
    CHECK(wait_for_amctl(start_amctl({"--name", name, "auth"}, out)) == 0);
    const std::string printed = read_file(out);
    CHECK(printed.find("the keyring wouldn't hand over the sign-in") != std::string::npos);
    CHECK(printed.find("checking") == std::string::npos);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

namespace {

// A test keyring that holds a sign-in, for the daemon on a bus of the test's
// own. Null (and the test skipped) when there's no dbus-daemon to run one.
struct SignedInKeyring {
    explicit SignedInKeyring(const char* bus_name, std::string delete_error = {}) : bus(bus_name) {
        if (!bus.running()) {
            return;
        }
        am::test::KeyringBehavior behavior;
        behavior.secret = "test-music-user-token";
        behavior.delete_error = std::move(delete_error);
        keyring.emplace(bus, std::move(behavior));
    }
    am::test::PrivateBus bus;
    std::optional<am::test::TestKeyring> keyring;
};

AuthStatusBody next_auth_status(Client& client) {
    auto payload = client.wait_for(Opcode::AuthStatusEvent);
    REQUIRE(payload.has_value());
    auto body = decode_body<AuthStatusBody>(*payload);
    REQUIRE(body.has_value());
    return *body;
}

// Says hello and returns the state once the startup read is done.
AuthStatusBody settled_auth_status(Client& client) {
    client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
    auto status = next_auth_status(client);
    if (status.state == AuthState::Checking) {
        status = next_auth_status(client);
    }
    return status;
}

} // namespace

TEST_CASE("a release build turns crash dumps off, unless it's told not to (#299)", "[daemon]") {
    rlimit ours{};
    REQUIRE(::getrlimit(RLIMIT_CORE, &ours) == 0);
#ifdef NDEBUG
    const rlim_t usual = 1; // none (src/pal/linux/crash_dumps.cpp)
#else
    const rlim_t usual = ours.rlim_cur;
#endif
    const auto limit_of = [](const std::string& name, const std::vector<std::string>& extra) {
        Daemon daemon(name, extra);
        auto reactor = Reactor::create();
        REQUIRE(reactor.has_value());
        Client client(std::move(*reactor));
        REQUIRE(client.connect(name)); // so it's past its start
        rlimit limit{};
        REQUIRE(::prlimit(daemon.pid, RLIMIT_CORE, nullptr, &limit) == 0);
        REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
        CHECK(daemon.wait_for_exit(10s) == 0);
        return limit.rlim_cur;
    };
    RuntimeDir dir;
    CHECK(limit_of(unique_name() + "-dumps-usual", {}) == usual);
    CHECK(limit_of(unique_name() + "-dumps-kept", {"--crash-dumps"}) == ours.rlim_cur);
}

TEST_CASE("a signed-in daemon signs out, and only asks the keyring once", "[daemon][auth]") {
    SignedInKeyring keys("daemon-auth-signed-in");
    if (!keys.keyring) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    REQUIRE(keys.keyring->running());
    RuntimeDir dir;
    const std::string name = unique_name() + "-auth-signed-in";
    Daemon daemon(name);

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    auto status = settled_auth_status(client);
    CHECK(status.state == AuthState::SignedIn);
    CHECK(status.problem == AuthProblem::None);

    // SignIn with someone signed in already has nothing to do: an ack, then
    // the state to the asker straight away, as for a Query.
    auto seq = client.send(Opcode::AuthEscalationReq,
                           AuthEscalationBody{.action = AuthAction::SignIn, .reserved = {}});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(next_auth_status(client).state == AuthState::SignedIn);

    const std::filesystem::path out = dir.path / "auth.txt";
    CHECK(wait_for_amctl(start_amctl({"--name", name, "auth"}, out)) == 0);
    CHECK(read_file(out).find("signed in with an Apple ID") != std::string::npos);
    CHECK(run_amctl({"--name", name, "auth", "sign-in"}) == 0);
    CHECK(keys.keyring->deletes() == 0);

    // amctl's sign-out takes the token out of the keyring, and every client
    // hears that nobody is signed in now.
    CHECK(run_amctl({"--name", name, "auth", "sign-out"}) == 0);
    CHECK(keys.keyring->deletes() == 1);
    status = next_auth_status(client);
    CHECK(status.state == AuthState::SignedOut);
    CHECK(status.problem == AuthProblem::None);

    // Signed out, a SignOut is answered straight away and doesn't go to the
    // keyring again (on a locked one, that's a password prompt).
    seq = client.send(Opcode::AuthEscalationReq,
                      AuthEscalationBody{.action = AuthAction::SignOut, .reserved = {}});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    CHECK(next_auth_status(client).state == AuthState::SignedOut);
    CHECK(run_amctl({"--name", name, "auth", "sign-out"}) == 0);
    CHECK(keys.keyring->deletes() == 1);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

TEST_CASE("a sign-out the keyring refuses stays signed in and says so", "[daemon][auth]") {
    // Reads work, but deleting fails the way a dismissed unlock prompt does.
    SignedInKeyring keys("daemon-auth-refused", "org.freedesktop.Secret.Error.IsLocked");
    if (!keys.keyring) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    REQUIRE(keys.keyring->running());
    RuntimeDir dir;
    const std::string name = unique_name() + "-auth-refused";
    Daemon daemon(name);

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    REQUIRE(settled_auth_status(client).state == AuthState::SignedIn);

    // The ack says it has started; the state comes once the keyring is done,
    // still SignedIn, with the problem saying why.
    const auto seq = client.send(Opcode::AuthEscalationReq,
                                 AuthEscalationBody{.action = AuthAction::SignOut, .reserved = {}});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    auto status = next_auth_status(client);
    CHECK(status.state == AuthState::SignedIn);
    CHECK(status.problem == AuthProblem::VaultRefused);
    CHECK(keys.keyring->deletes() == 1);

    // amctl fails rather than carrying on as if signed out, and says why.
    const std::filesystem::path out = dir.path / "sign-out.txt";
    CHECK(wait_for_amctl(start_amctl({"--name", name, "auth", "sign-out"}, out)) == 1);
    const std::string printed = read_file(out);
    CHECK(printed.find("didn't sign out") != std::string::npos);
    CHECK(printed.find("the keyring wouldn't let the daemon in") != std::string::npos);
    CHECK(keys.keyring->deletes() == 2);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

TEST_CASE("signing out while playing the test tone leaves it playing (#263)", "[daemon][auth]") {
    SignedInKeyring keys("daemon-auth-tone");
    if (!keys.keyring) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    REQUIRE(keys.keyring->running());
    RuntimeDir dir;
    const std::string name = unique_name() + "-auth-tone";
    Daemon daemon(name);
    const auto shm = open_telemetry(name);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing, 10s));

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    REQUIRE(settled_auth_status(client).state == AuthState::SignedIn);

    const auto seq = client.send(Opcode::AuthEscalationReq,
                                 AuthEscalationBody{.action = AuthAction::SignOut, .reserved = {}});
    REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
    std::vector<Opcode> skipped;
    const auto auth_payload = client.wait_for(Opcode::AuthStatusEvent, &skipped);
    REQUIRE(auth_payload.has_value());
    const auto auth = decode_body<AuthStatusBody>(*auth_payload);
    REQUIRE(auth.has_value());
    CHECK(auth->state == AuthState::SignedOut);
    CHECK(auth->problem == AuthProblem::None);
    CHECK(std::ranges::find(skipped, Opcode::PlaybackStateEvent) == skipped.end());

    // Round-trip a Ping to ensure no trailing PlaybackStateEvent was queued.
    skipped.clear();
    client.send(Opcode::Ping);
    REQUIRE(client.wait_for(Opcode::Pong, &skipped).has_value());
    CHECK(std::ranges::find(skipped, Opcode::PlaybackStateEvent) == skipped.end());
    CHECK(telemetry_shows(page, PlaybackState::Playing, 1s));

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

TEST_CASE("what loads after a song stopped by itself plays", "[daemon][cef]") {
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    // No session bus, so reading the developer token from the keyring fails
    // at once: the song stops by itself, as it does when the page can't play
    // it.
    const am::test::ScopedEnv no_bus("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent");
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const std::string name = unique_name() + "-song-stopped";
    Daemon daemon(name);
    const auto shm = open_telemetry(name);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing, 10s));

    // Starting CEF the first time takes a while.
    REQUIRE(run_amctl({"--name", name, "load", "song", "1440833098"}) == 0);
    REQUIRE(telemetry_shows(page, PlaybackState::Stopped, 30s));

    // Previous on it loads it again rather than seeking, and plays: the
    // switch says Playing, then the song stops by itself once more.
    {
        auto reactor = Reactor::create();
        REQUIRE(reactor.has_value());
        Client client(std::move(*reactor));
        REQUIRE(client.connect(name));
        client.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test_daemon")});
        REQUIRE(client.wait_for(Opcode::QueueChangedEvent).has_value()); // after its state, track
        const auto seq = client.send(Opcode::PreviousTrackReq);
        REQUIRE(client.wait_for_result(Opcode::CommandAck, seq).has_value());
        auto state = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(state.has_value());
        CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Playing);
        const auto track = client.wait_for(Opcode::TrackChangedEvent);
        REQUIRE(track.has_value());
        CHECK(decode_body<TrackChangedBody>(*track)->catalog_id == 1440833098);
        state = client.wait_for(Opcode::PlaybackStateEvent);
        REQUIRE(state.has_value());
        CHECK(decode_body<PlaybackStateBody>(*state)->state == PlaybackState::Stopped);
    }

    // Nobody stopped it, so what loads next plays, though a load otherwise
    // keeps the play state.
    CHECK(run_amctl({"--name", name, "load", AM_DAEMON_HAS_CEF ? "clear-film" : "tone"}) == 0);
    CHECK(telemetry_shows(page, PlaybackState::Playing, 10s));

    // Stopped by someone, it stays stopped across a load.
    CHECK(run_amctl({"--name", name, "stop"}) == 0);
    CHECK(run_amctl({"--name", name, "load", "tone"}) == 0);
    CHECK_FALSE(telemetry_shows(page, PlaybackState::Playing));
    CHECK(page.read().playback_state == PlaybackState::Stopped);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

TEST_CASE("a song goes to the player page, and stops when the page can't play it",
          "[daemon][cef]") {
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    // The developer token comes from a keyring of the test's own, on a bus
    // of its own, never from the real one.
    const am::test::PrivateBus bus("daemon-song");
    if (!bus.running()) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    am::test::KeyringBehavior behavior;
    behavior.secret = developer_token();
    behavior.only_name = am::pal::kDeveloperTokenSecret; // nobody signed in to an Apple ID
    const am::test::TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const std::string name = unique_name() + "-song-page";
    const std::filesystem::path log = dir.path / "daemon.log";
    Daemon daemon(name, {}, Start::Tone, log);
    const auto shm = open_telemetry(name);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing, 10s));

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));

    // The ack first (starting CEF the first time doesn't hold it up past
    // the 2 s every request gets), then the song, known by its id alone
    // until the page says more.
    constexpr std::uint64_t kSong = 1440833098;
    const auto seq = client.send(
        Opcode::LoadTrackReq,
        LoadTrackBody{.catalog_id = kSong, .source = TrackSource::Catalog, .reserved = {}});
    const auto result = client.wait_for_result(Opcode::CommandAck, seq);
    REQUIRE(result.has_value());
    CHECK(result->status == CommandStatus::Ok);
    const auto changed = client.wait_for(Opcode::TrackChangedEvent);
    REQUIRE(changed.has_value());
    const auto track = decode_body<TrackChangedBody>(*changed);
    REQUIRE(track.has_value());
    CHECK(track->source == TrackSource::Catalog);
    CHECK(track->catalog_id == kSong);
    CHECK(track->duration_micros == 0);
    CHECK(track_title(*track).empty());

    // The daemon reads the token and hands it and the song to the page.
    // MusicKit won't take a made-up token, so the page answers with
    // am:error token. The daemon forgets it, loads the page again and reads the
    // keyring once more, in case a new one was imported (#766). It's still the
    // refused one, so the song stops by itself.
    if (!page_refuses_token(log)) {
        return;
    }
    REQUIRE(telemetry_shows(page, PlaybackState::Stopped, 30s));
    CHECK(keyring.secret_reads() == 2);

    // Play asks again from the start, the same two reads, and the song stops
    // again.
    CHECK(run_amctl({"--name", name, "play"}) == 0);
    CHECK(telemetry_shows(page, PlaybackState::Stopped, 10s));
    CHECK(keyring.secret_reads() == 4);

    // A volume change or a pause in between doesn't make Play forget the
    // song is gone: it still asks the page again, and doesn't sit in
    // Playing over silence.
    CHECK(run_amctl({"--name", name, "volume", "40"}) == 0);
    CHECK(run_amctl({"--name", name, "pause"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Paused);
    CHECK(run_amctl({"--name", name, "play"}) == 0);
    CHECK(telemetry_shows(page, PlaybackState::Stopped, 10s));
    CHECK(keyring.secret_reads() == 6);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

TEST_CASE("a song asked for while the keyring is read uses that one read", "[daemon][cef]") {
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    const am::test::PrivateBus bus("daemon-song-switch");
    if (!bus.running()) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    // A keyring slow to answer, as one waiting on its unlock prompt is.
    am::test::KeyringBehavior behavior;
    behavior.secret = developer_token();
    behavior.only_name = am::pal::kDeveloperTokenSecret; // nobody signed in to an Apple ID
    behavior.secret_delay = 2s;
    const am::test::TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const std::string name = unique_name() + "-song-switch";
    const std::filesystem::path log = dir.path / "daemon.log";
    Daemon daemon(name, {}, Start::Tone, log);
    const auto shm = open_telemetry(name);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing, 10s));

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    auto load_song = [&](std::uint64_t id) {
        const auto seq = client.send(
            Opcode::LoadTrackReq,
            LoadTrackBody{.catalog_id = id, .source = TrackSource::Catalog, .reserved = {}});
        const auto result = client.wait_for_result(Opcode::CommandAck, seq);
        REQUIRE(result.has_value());
        CHECK(result->status == CommandStatus::Ok);
    };

    // The first song starts the keyring read. The second comes before it's
    // done: the switch from one song to the other must neither throw that
    // read's token away nor start a second read (a second password prompt).
    constexpr std::uint64_t kFirst = 1440833098;
    constexpr std::uint64_t kSecond = 1440833099;
    load_song(kFirst);
    const auto deadline = std::chrono::steady_clock::now() + 30s; // starting CEF takes a while
    while (keyring.secret_reads() == 0) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(10ms);
    }
    load_song(kSecond);
    bool switched = false;
    while (!switched) {
        const auto changed = client.wait_for(Opcode::TrackChangedEvent);
        REQUIRE(changed.has_value());
        const auto track = decode_body<TrackChangedBody>(*changed);
        REQUIRE(track.has_value());
        switched = track->catalog_id == kSecond;
    }
    CHECK(keyring.secret_reads() == 1);

    // The token reaches the page with the second song, and the page refuses
    // it, as it's made up. The daemon reads the keyring once more for a newer
    // one (#766), and the song stops by itself.
    if (!page_refuses_token(log)) {
        return;
    }
    REQUIRE(telemetry_shows(page, PlaybackState::Stopped, 30s));
    CHECK(keyring.secret_reads() == 2);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// Chromium's logs can hold addresses and errors from the player page, so
// only their owner may read them, whatever the profile folder's mode (#294).
TEST_CASE("CEF's logs are owner-only", "[daemon][cef]") {
    const TestBrowser browser(Plays::Films);
    if (!browser.available) {
        return;
    }
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const std::string name = unique_name() + "-cef-logs";
    Daemon daemon(name, {"--clear-film"});
    const auto shm = open_telemetry(name); // only once its CEF is up
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing, 60s));

    // The test's environment is the daemon's, so this is where its profile is.
    const auto standard = am::pal::browser_profile_dir();
    REQUIRE(standard.has_value());
    const auto profile = standard->parent_path() / ("browser-" + name);
    for (const auto log_name : am::daemon::kCefLogNames) {
        const auto log = profile / log_name;
        INFO(log.string());
        struct stat info{};
        CHECK(::stat(log.c_str(), &info) == 0); // there, made before CEF's start
        CHECK((info.st_mode & 07777U) == 0600);
    }

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// Stopping the daemon right after CEF starts used to close the browser
// synchronously inside OnAfterCreated(), crashing inside CEF's browser
// creation while the core dump held the process past the shutdown wait (#306).
TEST_CASE("stopping the daemon right after its browser starts exits cleanly (#306)",
          "[daemon][cef]") {
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    const am::test::ScopedEnv no_bus("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent");
    for (int attempt = 0; attempt < 3; ++attempt) {
        CAPTURE(attempt);
        RuntimeDir dir;
        const ScopedCache cache(dir);
        const std::string name = unique_name() + "-cef-early-stop-" + std::to_string(attempt);
        if (AM_DAEMON_HAS_CEF) {
            Daemon daemon(name, {"--clear-film"});
            const auto shm = open_telemetry(name); // appears right after CefInitialize()
            REQUIRE(shm.has_value());
            REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
            CHECK(daemon.wait_for_exit(10s) == 0);
            continue;
        }
        const std::filesystem::path log = dir.path / "daemon.log";
        Daemon daemon(name, {}, Start::Quiet, log);
        REQUIRE(open_telemetry(name).has_value());
        const pid_t loading = start_amctl({"--name", name, "load", "song", "1440833098"});
        REQUIRE(wait_for_log(log, "web view started"));
        REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
        (void)wait_for_amctl(loading); // it may not get its answer any more
        CHECK(daemon.wait_for_exit(10s) == 0);
    }
}

// A daemon that outlives its desktop session would otherwise hang or fail when
// the display it connected to goes away (#649).
TEST_CASE("the daemon's browser connects to no display (#649)", "[daemon][cef]") {
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    const am::test::ScopedEnv no_bus("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent");
    const am::test::ScopedEnv no_wayland("WAYLAND_DISPLAY", std::nullopt);
    const auto stops_cleanly = [](const std::string& suffix) {
        RuntimeDir dir;
        const ScopedCache cache(dir);
        const std::string name = unique_name() + suffix;
        const std::filesystem::path log = dir.path / "daemon.log";
        Daemon daemon(name, {}, Start::Quiet, log);
        REQUIRE(open_telemetry(name).has_value());
        const pid_t loading = start_amctl({"--name", name, "load", "song", "1440833098"});
        CHECK(wait_for_log(log, AM_DAEMON_HAS_CEF ? "started (sandbox" : "web view started"));
        REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
        (void)wait_for_amctl(loading); // it may not get its answer any more
        CHECK(daemon.wait_for_exit(10s) == 0);
    };

    SECTION("with no display named") {
        const am::test::ScopedEnv no_display("DISPLAY", std::nullopt);
        stops_cleanly("-no-display");
    }
    SECTION("with an X server listening") {
        const am::test::XServerProbe server;
        REQUIRE(server.ready());
        const am::test::ScopedEnv display("DISPLAY", server.display());
        stops_cleanly("-x-display");
        CHECK(server.connections() == 0);
    }
}

// Chromium registers a media player of its own once a page plays, whose
// controls go around the daemon (#396).
TEST_CASE("the daemon is the only media player on the bus while a page plays", "[daemon][cef]") {
    const TestBrowser browser(Plays::Films);
    if (!browser.available) {
        return;
    }
    // A bus of the test's own, so the desktop's players aren't on it.
    const am::test::PrivateBus private_bus("daemon-one-player");
    if (!private_bus.running()) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const std::string name = unique_name() + "-one-player";
    const std::filesystem::path log = dir.path / "daemon.log";
    Daemon daemon(name, {"--clear-film"}, Start::Quiet, log);

    // The film comes from the internet, and needs a CEF that decodes AAC.
    const auto logged = [&log](std::string_view line) {
        return read_file(log).find(line) != std::string::npos;
    };
    const auto film_deadline = std::chrono::steady_clock::now() + 60s;
    while (!logged("page audio started") && std::chrono::steady_clock::now() < film_deadline) {
        if (logged("Shaka Player did not load") || logged("cannot decode AAC")) {
            std::puts("AM_TEST_SKIPPED: the film needs the internet and a CEF with AAC");
            return;
        }
        std::this_thread::sleep_for(50ms);
    }
    INFO(read_file(log));
    REQUIRE(logged("page audio started"));

    // Chromium's shows up within a moment of the sound.
    sd_bus* bus = nullptr;
    REQUIRE(sd_bus_open_user(&bus) >= 0);
    const std::vector<std::string> only_ours = {"org.mpris.MediaPlayer2." + name};
    std::vector<std::string> players;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    do {
        players = am::test::media_players(bus);
        std::this_thread::sleep_for(50ms);
    } while (players == only_ours && std::chrono::steady_clock::now() < deadline);
    CHECK(players == only_ours);
    sd_bus_flush_close_unref(bus);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

// Chromium lets one browser use a profile at a time, so before each name had
// its own the second daemon's CEF didn't start (#308).
TEST_CASE("two daemons with their own names run browsers side by side (#308)", "[daemon][cef]") {
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const std::string first_name = unique_name() + "-cef-first";
    const std::string second_name = unique_name() + "-cef-second";
    if (!AM_DAEMON_HAS_CEF) {
        const am::test::PrivateBus bus("daemon-side-by-side");
        if (!bus.running()) {
            std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
            return;
        }
        am::test::KeyringBehavior behavior;
        behavior.secret = developer_token();
        behavior.only_name = am::pal::kDeveloperTokenSecret;
        const am::test::TestKeyring keyring(bus, std::move(behavior));
        REQUIRE(keyring.running());
        const std::filesystem::path first_log = dir.path / "first.log";
        const std::filesystem::path second_log = dir.path / "second.log";
        Daemon first(first_name, {}, Start::Quiet, first_log);
        Daemon second(second_name, {}, Start::Quiet, second_log);
        // Each page has to answer, while both browsers are up.
        for (const auto& name : {first_name, second_name}) {
            REQUIRE(open_telemetry(name).has_value());
            CHECK(run_amctl({"--name", name, "load", "song", "1440833098"}) == 0);
        }
        if (!page_refuses_token(first_log) || !page_refuses_token(second_log)) {
            return;
        }
        for (Daemon* daemon : {&second, &first}) {
            REQUIRE(::kill(daemon->pid, SIGTERM) == 0);
            CHECK(daemon->wait_for_exit(10s) == 0);
        }
        return;
    }
    Daemon first(first_name, {"--clear-film"});
    const auto first_shm = open_telemetry(first_name); // only once its CEF is up
    REQUIRE(first_shm.has_value());
    Daemon second(second_name, {"--clear-film"});
    const auto second_shm = open_telemetry(second_name);
    REQUIRE(second_shm.has_value());

    const auto& first_page = *reinterpret_cast<const TelemetryPage*>(first_shm->bytes().data());
    const auto& second_page = *reinterpret_cast<const TelemetryPage*>(second_shm->bytes().data());
    CHECK(telemetry_shows(second_page, PlaybackState::Playing, 60s));
    CHECK(telemetry_shows(first_page, PlaybackState::Playing, 60s));

    REQUIRE(::kill(second.pid, SIGTERM) == 0);
    CHECK(second.wait_for_exit(10s) == 0);
    REQUIRE(::kill(first.pid, SIGTERM) == 0);
    CHECK(first.wait_for_exit(10s) == 0);
}

namespace {

// Has the system refuse this thread new user namespaces, and every program it
// starts. False when it can't.
bool refuse_user_namespaces() {
    std::array filter = {
        sock_filter BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        sock_filter BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone, 1, 0),
        sock_filter BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_unshare, 0, 3),
        // Both take their flags first.
        sock_filter BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args)),
        sock_filter BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_NEWUSER, 0, 1),
        sock_filter BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        sock_filter BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    const sock_fprog program{.len = static_cast<unsigned short>(filter.size()),
                             .filter = filter.data()};
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}

} // namespace

TEST_CASE("after the browser fails to start, later loads fail too and the daemon plays on",
          "[daemon][cef]") {
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    // A keyring of the test's own, with nobody signed in.
    const am::test::PrivateBus bus("daemon-cef-failed");
    if (!bus.running()) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    const am::test::TestKeyring keyring(bus, am::test::KeyringBehavior{});
    REQUIRE(keyring.running());
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const std::string name = unique_name() + "-cef-failed";
    std::optional<Daemon> started;
    if (AM_DAEMON_HAS_CEF) {
        // Chromium lets one browser use a profile at a time, by a lock in the
        // profile. With one it can't take there, CefInitialize() fails, as it did
        // when an old daemon still had the profile (#138).
        const auto standard = am::pal::browser_profile_dir();
        REQUIRE(standard.has_value());
        REQUIRE(std::filesystem::create_directories(standard->parent_path() / ("browser-" + name) /
                                                    "SingletonLock" / "taken"));
        started.emplace(name);
    } else {
        // QtWebEngine has no such lock. It can't start where the system doesn't
        // allow user namespaces, as on Ubuntu. The filter lasts as long as its
        // thread, so only the daemon started from it gets it.
        bool refused = false;
        std::thread([&] {
            refused = refuse_user_namespaces();
            if (refused) {
                started.emplace(name);
            }
        }).join();
        if (!refused) {
            std::puts("AM_TEST_SKIPPED: can't refuse the browser its sandbox here");
            return;
        }
    }
    Daemon& daemon = *started;
    const auto shm = open_telemetry(name);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing, 10s));

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));
    const auto load = [&client] {
        const auto seq = client.send(
            Opcode::LoadTrackReq,
            AM_DAEMON_HAS_CEF
                ? LoadTrackBody{.catalog_id = 0, .source = TrackSource::ClearFilm, .reserved = {}}
                : LoadTrackBody{
                      .catalog_id = 1440833098, .source = TrackSource::Catalog, .reserved = {}});
        return client.wait_for_result(Opcode::CommandNak, seq);
    };

    const auto first = load();
    REQUIRE(first.has_value());
    CHECK(first->status == CommandStatus::Failed);
    // The second load used to call CefInitialize() again and crash.
    const auto second = load();
    REQUIRE(second.has_value());
    CHECK(second->status == CommandStatus::Failed);

    // A sign-in needs the browser too, so it's refused while signed out, which the
    // window has words for (command_failure_text(), #308).
    CHECK(settled_auth_status(client).state == AuthState::SignedOut);
    const auto asked =
        client.send(Opcode::AuthEscalationReq,
                    AuthEscalationBody{.action = AuthAction::SignIn, .reserved = {}});
    const auto sign_in = client.wait_for_result(Opcode::CommandNak, asked);
    REQUIRE(sign_in.has_value());
    CHECK(sign_in->status == CommandStatus::Failed);

    // Still up, still playing the tone, and still answering.
    CHECK(run_amctl({"--name", name, "status"}) == 0);
    CHECK(page.read().playback_state == PlaybackState::Playing);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
}

namespace {

// Where the daemon `name` started under a RuntimeDir and a ScopedCache keeps its
// browser profile when its runtime folder is a tmpfs (#266), and where builds
// before #266 kept it.
std::filesystem::path memory_profile(const RuntimeDir& dir, const std::string& name) {
    return dir.path / kAppName / ("browser-" + name);
}
std::filesystem::path disk_profile(const RuntimeDir& dir) {
    return dir.path / "cache" / kAppName / "browser";
}

// Whether the daemon will keep its profile in `dir`: a RuntimeDir is under
// the system temp folder, a tmpfs on most desktops but not on every machine.
bool profile_in_memory(const RuntimeDir& dir) {
    const auto facts = am::pal::linux_profile::folder_facts(dir.path);
    return facts && facts->tmpfs;
}

// The files under `root` (its folders' too, without following symlinks) that
// hold `needle`. Only their paths: what they hold is for the test to know.
std::vector<std::filesystem::path> files_holding(const std::filesystem::path& root,
                                                 std::string_view needle) {
    std::vector<std::filesystem::path> found;
    std::error_code error;
    std::filesystem::recursive_directory_iterator it(root, error);
    for (const std::filesystem::recursive_directory_iterator end; !error && it != end;
         it.increment(error)) {
        std::error_code type_error;
        if (it->is_regular_file(type_error) &&
            read_file(it->path()).find(needle) != std::string::npos) {
            found.push_back(it->path());
        }
    }
    CHECK_FALSE(error);
    return found;
}

// What's at the top of `root`, by name, for the test's output.
std::string top_entries(const std::filesystem::path& root) {
    std::string names;
    std::error_code error;
    for (std::filesystem::directory_iterator it(root, error), end; !error && it != end;
         it.increment(error)) {
        names += it->path().filename().string() + "; ";
    }
    return names;
}

} // namespace

TEST_CASE("the browser's profile is in memory, and the one left on disk goes (#266)",
          "[daemon][cef]") {
    const TestBrowser browser(Plays::Films);
    if (!browser.available) {
        return;
    }
    // No session bus, so the keyring isn't read at all.
    const am::test::ScopedEnv no_bus("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent");
    RuntimeDir dir;
    if (!profile_in_memory(dir)) {
        std::puts("AM_TEST_SKIPPED: the system temp folder isn't a tmpfs here");
        return;
    }
    const ScopedCache cache(dir);
    const am::test::ScopedEnv home("HOME", (dir.path / "home").string());

    // A profile as builds before #266 left it under the cache folder:
    // MusicKit's local storage with a token in it, a cookie, and one of
    // Chromium's temporary files.
    const std::string sentinel = "AmTestProfileSentinel" + std::to_string(::getpid());
    const auto old = disk_profile(dir);
    const auto leveldb = old / "Default" / "Local Storage" / "leveldb";
    REQUIRE(std::filesystem::create_directories(leveldb));
    std::ofstream(leveldb / "000003.log") << "media-user-token" << sentinel;
    std::ofstream(old / "Default" / "Cookies") << sentinel;
    std::ofstream(old / ".org.chromium.Chromium.Ab12Cd") << sentinel;
    REQUIRE(files_holding(old, sentinel).size() == 3);

    // The Widevine film, which also has the CDM store a license, if there's
    // a CDM to play it with; otherwise the clear one.
    const bool widevine = am::pal::find_widevine_cdm().has_value();
    const std::string name = unique_name() + "-profile";
    Daemon daemon(name, {widevine ? "--test-film" : "--clear-film"});
    const auto shm = open_telemetry(name);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());

    // Played for a few seconds: the page, its storage and the CDM in use.
    // (With --no-audio the position stays at 0, so the play state it is.)
    REQUIRE(telemetry_shows(page, PlaybackState::Playing, 60s));
    std::this_thread::sleep_for(5s);
    CHECK(page.read().playback_state == PlaybackState::Playing);

    // The browser's profile is in the runtime folder, with what CEF keeps.
    const auto now = memory_profile(dir, name);
    INFO("at the top of the profile in memory: " << top_entries(now));
    CHECK(std::filesystem::is_directory(now / "Default"));
    if (widevine) {
        CHECK(std::filesystem::is_regular_file(now / "WidevineCdm" /
                                               "latest-component-updated-widevine-cdm"));
    }

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);

    // The old profile is gone entirely, and no file anywhere holds what it
    // did. In the home folder Chromium makes only its certificate database
    // (NSS's, shared with every Chromium of this user's, and empty).
    CHECK_FALSE(std::filesystem::exists(old));
    CHECK(files_holding(dir.path, sentinel).empty());
    const auto nss = dir.path / "home" / ".local" / "share" / "pki" / "nssdb";
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(dir.path / "home", error), end;
         !error && it != end; it.increment(error)) {
        std::error_code type_error;
        if (!it->is_directory(type_error)) {
            INFO(it->path().string());
            CHECK(it->path().parent_path() == nss);
        }
    }
}

// The same for QtWebEngine, whose profile is never on disk.
TEST_CASE("the Qt player leaves nothing of its page on disk (#266)", "[daemon][qt]") {
    if (AM_DAEMON_HAS_CEF) {
        std::puts("AM_TEST_SKIPPED: CEF has a profile, and a test of its own");
        return;
    }
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    const am::test::PrivateBus bus("daemon-qt-profile");
    if (!bus.running()) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    const std::string token = developer_token();
    am::test::KeyringBehavior behavior;
    behavior.secret = token;
    behavior.only_name = am::pal::kDeveloperTokenSecret;
    const am::test::TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const am::test::ScopedEnv home("HOME", (dir.path / "home").string());
    const am::test::ScopedEnv state("XDG_STATE_HOME", (dir.path / "state").string());
    const am::test::ScopedEnv data("XDG_DATA_HOME", (dir.path / "data").string());
    const am::test::ScopedEnv config("XDG_CONFIG_HOME", (dir.path / "config").string());
    const std::string name = unique_name() + "-qt-profile";
    const std::filesystem::path log = dir.path / "daemon.log";
    Daemon daemon(name, {}, Start::Quiet, log);
    REQUIRE(open_telemetry(name).has_value());
    CHECK(run_amctl({"--name", name, "load", "song", "1440833098"}) == 0);
    if (!page_refuses_token(log)) { // it has had the token by then
        return;
    }

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);
    CHECK(files_holding(dir.path, token).empty());
    // Our own log and lock, and the certificate database every Chromium of this
    // user's shares. Nothing else.
    const auto lock = dir.path / (name + ".lock");
    const auto nss = dir.path / "home" / ".pki" / "nssdb";
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(dir.path, error), end;
         !error && it != end; it.increment(error)) {
        std::error_code type_error;
        if (!it->is_directory(type_error)) {
            INFO(it->path().string());
            CHECK((it->path() == log || it->path() == lock || it->path().parent_path() == nss));
        }
    }
    CHECK_FALSE(error);
}

TEST_CASE("a signed-in player page leaves the Music-User-Token nowhere on disk (#266)",
          "[daemon][cef]") {
    // MusicKit keeps the Music-User-Token in the page's local storage, which
    // the browser keeps in its profile. It only gets that far with a
    // developer token Apple takes, which a test can't make up.
    const char* developer = std::getenv("AM_TEST_DEVELOPER_TOKEN");
    if (developer == nullptr || *developer == '\0') {
        std::puts("AM_TEST_SKIPPED: set AM_TEST_DEVELOPER_TOKEN to a real developer token");
        return;
    }
    const TestBrowser browser;
    if (!browser.available) {
        return;
    }
    const am::test::PrivateBus bus("daemon-token-on-disk");
    if (!bus.running()) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    // The developer token, and a made-up sign-in, from a keyring of the
    // test's own.
    const std::string sentinel = "AmTestUserTokenSentinel" + std::to_string(::getpid());
    am::test::KeyringBehavior behavior;
    behavior.secret = developer;
    behavior.only_name = am::pal::kDeveloperTokenSecret;
    behavior.other_secret = sentinel;
    const am::test::TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    RuntimeDir dir;
    const ScopedCache cache(dir);
    const am::test::ScopedEnv home("HOME", (dir.path / "home").string());
    const std::string name = unique_name() + "-token-on-disk";
    Daemon daemon(name);
    const auto shm = open_telemetry(name);
    REQUIRE(shm.has_value());
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    REQUIRE(telemetry_shows(page, PlaybackState::Playing, 10s));

    // A song makes the daemon start CEF, configure MusicKit and hand it the
    // token. Apple refuses the made-up one, so the song may stop; either way
    // MusicKit has had it by then.
    REQUIRE(run_amctl({"--name", name, "load", "song", "1440833098"}) == 0);
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (keyring.secret_reads() < 2 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(50ms);
    }
    CHECK(keyring.secret_reads() >= 2); // the sign-in and the developer token
    std::this_thread::sleep_for(10s);

    REQUIRE(::kill(daemon.pid, SIGTERM) == 0);
    CHECK(daemon.wait_for_exit(10s) == 0);

    // Not in the page's storage, wherever the profile is, nor anywhere else
    // the daemon could have written.
    INFO("at the top of the profile in memory: " << top_entries(memory_profile(dir, name)));
    INFO("at the top of the profile on disk: " << top_entries(disk_profile(dir)));
    CHECK(files_holding(dir.path, sentinel).empty());
    CHECK(files_holding(dir.path, developer).empty());
}

TEST_CASE("amctl has a command for every request the daemon handles", "[daemon][amctl]") {
    using am::amctl::Coverage;
    RuntimeDir dir;
    const std::string name = unique_name() + "-coverage";
    Daemon daemon(name);

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    Client client(std::move(*reactor));
    REQUIRE(client.connect(name));

    // Send each request header-only. Some need a body and get BadRequest,
    // which is fine: the point is whether the daemon knows the request at all.
    for (unsigned byte = 0; byte <= 0xFF; ++byte) {
        const auto opcode = static_cast<Opcode>(byte);
        if (!is_known_opcode(opcode)) {
            continue;
        }
        const Coverage c = am::amctl::coverage(opcode);
        if (c.kind == Coverage::Kind::FromDaemon || opcode == Opcode::QuitReq) {
            continue; // a quit ends the daemon, so it comes last
        }
        INFO("opcode 0x" << std::hex << byte);
        const auto seq = client.send(opcode);
        if (opcode == Opcode::Ping) {
            CHECK(client.wait_for(Opcode::Pong).has_value());
            continue;
        }
        // Wait for whichever answer comes, Ack or Nak.
        std::optional<CommandResultBody> answer;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!answer && std::chrono::steady_clock::now() < deadline) {
            auto r = client.channel->receive(client.buffer);
            REQUIRE(r.has_value());
            REQUIRE(r->status != IoStatus::PeerClosed);
            if (r->status == IoStatus::WouldBlock) {
                (void)client.reactor.run_once(10ms);
                continue;
            }
            const std::span<const std::byte> frame(client.buffer.data(), r->bytes);
            auto header = validate_frame(frame);
            REQUIRE(header.has_value());
            if (header->opcode == Opcode::CommandAck || header->opcode == Opcode::CommandNak) {
                auto body = decode_body<CommandResultBody>(frame.subspan(kFrameHeaderBytes));
                REQUIRE(body.has_value());
                answer = *body;
            }
        }
        REQUIRE(answer.has_value());
        CHECK(answer->request_seq_id == seq);
        if (c.kind == Coverage::Kind::NotYet) {
            // If this fails, the daemon has learned this request: give amctl a
            // command for it and change its line in coverage() to Command.
            CHECK(answer->status == CommandStatus::NotSupported);
        } else {
            CHECK(answer->status != CommandStatus::NotSupported);
        }
    }

    CHECK(am::amctl::coverage(Opcode::QuitReq).kind == Coverage::Kind::Command);
    const auto quit = client.send(Opcode::QuitReq);
    CHECK(client.wait_for_result(Opcode::CommandAck, quit).has_value());
    CHECK(daemon.wait_for_exit(10s) == 0);
}
