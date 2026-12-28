// amctl: a small command-line remote for the daemon, like mpc for mpd.
// It lets you drive the daemon by hand (and from tests) without am-ui, and
// it can do everything am-ui can ask the daemon for (see coverage() in
// amctl_args.hpp).
//
//   amctl pause          sends PauseReq and prints the daemon's answer
//   amctl volume 30      sends SetVolumeReq (volume +5 changes it from what it is)
//   amctl load tone      sends LoadTrackReq
//   amctl station ra.1   sends PlayStationReq and waits for the StationResultEvent
//   amctl seek 1:23      sends SeekReq (seek +10 jumps from where it is)
//   amctl next           sends NextTrackReq (previous: PreviousTrackReq)
//   amctl repeat all     sends SetRepeatModeReq (off, all or one)
//   amctl shuffle on     sends QueueShuffleReq
//   amctl autoplay on    sends SetAutoplayReq
//   amctl equalizer on   sends SetEqualizerReq; plain `amctl equalizer` prints the
//                        EqualizerEvent the daemon sends after its hello
//   amctl queue song 1 2 sends QueueReplaceReq (queue add: QueueAppendReq,
//                        queue next: QueuePlayNextReq); plain `amctl queue` sends QueueGetReq and
//                        prints the play queue
//   amctl queue remove 3 sends QueueGetReq for the queue's revision, then
//                        QueueRemoveReq (queue move: QueueMoveReq, queue play:
//                        QueuePlayItemReq)
//   amctl queue clear    sends QueueClearReq
//   amctl quit           sends QuitReq
//   amctl ping           sends Ping and prints how long the Pong took
//   amctl auth           sends AuthEscalationReq and prints where the Apple
//                        ID sign-in stands (auth sign-out forgets it)
//   amctl current        prints the TrackChangedEvent the daemon sends after its hello
//   amctl watch          prints each PlaybackStateEvent and TrackChangedEvent
//                        as it arrives, and the queue (asked for with
//                        QueueGetReq) each time a QueueChangedEvent says it
//                        changed
//   amctl status         reads the telemetry page; no IPC at all
//
// `amctl help` prints the full list. Exit codes: 0 when the daemon
// did what was asked, 1 when it said no or couldn't be reached, 2 for bad
// arguments.
//
// One command per run: connect, say hello, send the request, wait for the
// message that answers it, print it, disconnect.

#include "amctl/amctl_args.hpp"
#include "common/ipc_messages.hpp"
#include "common/telemetry_shm.hpp"
#include "ipc_channel.hpp"
#include "reactor.hpp"
#include "shm_mapping.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::amctl::Arguments;
using am::amctl::auth_state_text;
using am::amctl::Command;
using am::amctl::status_name;
using namespace am::common;
using am::pal::IoStatus;
using am::pal::IpcChannel;
using am::pal::Reactor;
using Clock = std::chrono::steady_clock;

// The daemon answers in well under a millisecond. Two seconds means it's stuck.
constexpr auto kReplyTimeout = 2s;
// How long `amctl auth sign-out` waits for the keyring once the daemon has
// started: a locked one asks for its password first, which takes a person.
constexpr std::chrono::seconds kKeyringTimeout = 2min;
// A little longer than the daemon waits for its page (kStationWait).
constexpr std::chrono::seconds kStationTimeout = 70s;

enum ExitCode : int {
    kExitOk = 0,
    kExitFailed = 1,
    kExitBadArguments = 2,
};

std::string_view state_name(PlaybackState state) {
    switch (state) {
    case PlaybackState::Stopped:
        return "stopped";
    case PlaybackState::Playing:
        return "playing";
    case PlaybackState::Paused:
        return "paused";
    case PlaybackState::Buffering:
        return "buffering";
    }
    return "unknown";
}

bool is_no_daemon(std::error_code error) {
    return error == std::errc::connection_refused || error == std::errc::no_such_file_or_directory;
}

// "m:ss", e.g. 3:07.
std::string minutes_seconds(std::uint64_t micros) {
    const std::uint64_t seconds = micros / 1'000'000;
    char text[32];
    std::snprintf(text, sizeof text, "%llu:%02llu", static_cast<unsigned long long>(seconds / 60),
                  static_cast<unsigned long long>(seconds % 60));
    return text;
}

// ---- amctl status ------------------------------------------------------------

int show_status(const Arguments& args) {
    const std::string shm_name = args.name + "_telemetry_v2";
    auto shm = am::pal::ShmMapping::open_read_only(shm_name, kTelemetryPageSize);
    if (!shm) {
        if (shm.error() == std::errc::no_such_file_or_directory) {
            std::fprintf(stderr, "no daemon running as %s\n", args.name.c_str());
        } else {
            std::fprintf(stderr, "couldn't open the telemetry page %s: %s\n", shm_name.c_str(),
                         shm.error().message().c_str());
        }
        return kExitFailed;
    }
    // The daemon built a TelemetryPage at the start of this region. read()
    // retries until it gets a snapshot that wasn't being written at the time.
    const auto& page = *reinterpret_cast<const TelemetryPage*>(shm->bytes().data());
    const TelemetrySnapshot s = page.read();

    if (args.json) {
        // Every value is a number or one of the fixed state names, so nothing
        // needs escaping. sample_rate_hz is 0 when there's no audio output.
        std::printf(
            "{\"state\":\"%s\",\"position_micros\":%llu,\"duration_micros\":%llu,"
            "\"volume_percent\":%u,\"repeat\":\"%s\",\"shuffle\":%s,"
            "\"sample_rate_hz\":%u,\"exclusive\":%s,\"ring_buffer_fill\":%.3f,"
            "\"clock_drift_ppm\":%.3f}\n",
            state_name(s.playback_state).data(), static_cast<unsigned long long>(s.pts_micros),
            static_cast<unsigned long long>(s.duration_micros),
            static_cast<unsigned>(s.volume_percent), am::amctl::repeat_name(s.repeat_mode).data(),
            s.shuffle != 0 ? "true" : "false", s.sample_rate_hz,
            s.exclusive_mode_active != 0 ? "true" : "false",
            static_cast<double>(s.ring_buffer_fill_pct), static_cast<double>(s.clock_drift_ppm));
        return kExitOk;
    }

    std::printf("state:    %s\n", state_name(s.playback_state).data());
    if (s.duration_micros > 0) {
        std::printf("position: %s of %s\n", minutes_seconds(s.pts_micros).c_str(),
                    minutes_seconds(s.duration_micros).c_str());
    } else {
        std::printf("position: %s\n", minutes_seconds(s.pts_micros).c_str());
    }
    std::printf("volume:   %u%%\n", static_cast<unsigned>(s.volume_percent));
    std::printf("repeat:   %s\n", am::amctl::repeat_name(s.repeat_mode).data());
    std::printf("shuffle:  %s\n", s.shuffle != 0 ? "on" : "off");
    if (s.sample_rate_hz == 0) {
        std::printf("output:   none (daemon started with --no-audio)\n");
    } else {
        std::printf("output:   %u Hz%s, ring buffer %.0f%% full, clock drift %+.1f ppm\n",
                    s.sample_rate_hz, s.exclusive_mode_active != 0 ? " exclusive" : "",
                    static_cast<double>(s.ring_buffer_fill_pct) * 100.0,
                    static_cast<double>(s.clock_drift_ppm));
    }
    return kExitOk;
}

// ---- Talking to the daemon ---------------------------------------------------

FrameHeader make_header(Opcode opcode, std::uint64_t seq_id) {
    // encode_header() fills in magic, version and the checksum.
    return FrameHeader{.magic = 0,
                       .payload_bytes = 0,
                       .seq_id = seq_id,
                       .timestamp_ns = 0,
                       .version = 0,
                       .opcode = opcode,
                       .flags = 0,
                       .header_crc32c = 0};
}

// Sends one whole frame. A brand-new connection has plenty of room, so
// WouldBlock here means something is badly wrong; treat it like an error.
bool send_frame(IpcChannel& channel, std::span<const std::byte> frame) {
    auto sent = channel.send(frame);
    if (!sent) {
        std::fprintf(stderr, "sending to the daemon failed: %s\n", sent.error().message().c_str());
        return false;
    }
    if (*sent != IoStatus::Done) {
        std::fprintf(stderr, "the daemon isn't taking messages\n");
        return false;
    }
    return true;
}

// One connection to the daemon. The channel keeps a reference to the reactor
// it was opened with, so a Connection is made once, on the heap, and never
// moved (see connect()).
struct Connection {
    Reactor reactor;
    std::optional<IpcChannel> channel; // set by connect()
    std::vector<std::byte> buffer = std::vector<std::byte>(kMaxFrameBytes);

    explicit Connection(Reactor r) : reactor(std::move(r)) {}
};

struct Frame {
    FrameHeader header;
    std::span<const std::byte> payload; // points into Connection::buffer
};

// Why next_frame() came back without a frame. It prints its own message for
// Failed; the caller decides what a hang-up or a timeout means.
enum class ReadError : std::uint8_t { HungUp, TimedOut, Failed };

// Waits for the next message, until `deadline` (or forever, for watch).
std::expected<Frame, ReadError> next_frame(Connection& c,
                                           std::optional<Clock::time_point> deadline) {
    for (;;) {
        auto received = c.channel->receive(c.buffer);
        if (!received) {
            std::fprintf(stderr, "reading from the daemon failed: %s\n",
                         received.error().message().c_str());
            return std::unexpected(ReadError::Failed);
        }
        if (received->status == IoStatus::PeerClosed) {
            return std::unexpected(ReadError::HungUp);
        }
        if (received->status == IoStatus::WouldBlock) {
            // Nothing yet. Sleep in the reactor until the socket is readable
            // or the time is up. Without a deadline, wake once a second just
            // to check again; the socket wakes it sooner.
            auto left = std::chrono::milliseconds{1000};
            if (deadline) {
                left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - Clock::now());
                if (left <= 0ms) {
                    return std::unexpected(ReadError::TimedOut);
                }
            }
            if (auto ran = c.reactor.run_once(left); !ran) {
                std::fprintf(stderr, "waiting for the daemon failed: %s\n",
                             ran.error().message().c_str());
                return std::unexpected(ReadError::Failed);
            }
            continue;
        }

        const std::span<const std::byte> frame(c.buffer.data(), received->bytes);
        auto header = validate_frame(frame);
        if (!header) {
            std::fprintf(stderr, "the daemon sent a broken frame (error %d)\n",
                         static_cast<int>(header.error()));
            return std::unexpected(ReadError::Failed);
        }
        return Frame{*header, frame.subspan(kFrameHeaderBytes)};
    }
}

// For commands waiting on an answer, where a hang-up or silence is a failure.
void report(ReadError error, std::chrono::seconds waited = kReplyTimeout) {
    if (error == ReadError::HungUp) {
        std::fprintf(stderr, "the daemon hung up\n");
    } else if (error == ReadError::TimedOut) {
        std::fprintf(stderr, "the daemon didn't answer within %lld s\n",
                     static_cast<long long>(waited.count()));
    }
}

// Reads messages until one with `opcode` arrives, skipping everything else
// (the HelloAck, PlaybackStateEvents...), for up to `timeout`.
std::optional<Frame> wait_for(Connection& c, Opcode opcode,
                              std::chrono::seconds timeout = kReplyTimeout) {
    const auto deadline = Clock::now() + timeout;
    for (;;) {
        auto frame = next_frame(c, deadline);
        if (!frame) {
            report(frame.error(), timeout);
            return std::nullopt;
        }
        if (frame->header.opcode == opcode) {
            return *frame;
        }
    }
}

// Waits for how the station of PlayStationReq `seq_id` ended.
std::optional<CommandResultBody> wait_for_station(Connection& c, std::uint64_t seq_id) {
    const auto deadline = Clock::now() + kStationTimeout;
    for (;;) {
        const auto event = next_frame(c, deadline);
        if (!event) {
            report(event.error());
            return std::nullopt;
        }
        if (event->header.opcode != Opcode::StationResultEvent) {
            continue;
        }
        const auto body = decode_body<CommandResultBody>(event->payload);
        if (!body) {
            std::fprintf(stderr, "the daemon sent an answer amctl can't read\n");
            return std::nullopt;
        }
        if (body->request_seq_id == seq_id && body->request_opcode == Opcode::PlayStationReq) {
            return *body;
        }
    }
}

// Waits for the CommandAck or CommandNak answering request `seq_id`.
std::optional<CommandResultBody> wait_for_answer(Connection& c, std::uint64_t seq_id,
                                                 AuthStatusBody* auth = nullptr) {
    const auto deadline = Clock::now() + kReplyTimeout;
    for (;;) {
        auto frame = next_frame(c, deadline);
        if (!frame) {
            report(frame.error());
            return std::nullopt;
        }
        if (auth != nullptr && frame->header.opcode == Opcode::AuthStatusEvent) {
            if (const auto status = decode_body<AuthStatusBody>(frame->payload)) {
                *auth = *status;
            }
            continue;
        }
        if (frame->header.opcode != Opcode::CommandAck &&
            frame->header.opcode != Opcode::CommandNak) {
            continue;
        }
        auto body = decode_body<CommandResultBody>(frame->payload);
        if (!body) {
            std::fprintf(stderr, "the daemon sent an answer amctl can't read\n");
            return std::nullopt;
        }
        if (body->request_seq_id == seq_id) {
            return *body;
        }
    }
}

std::optional<PlaybackStateBody> read_state(const Frame& frame) {
    auto body = decode_body<PlaybackStateBody>(frame.payload);
    if (!body) {
        std::fprintf(stderr, "the daemon sent a state amctl can't read\n");
        return std::nullopt;
    }
    return *body;
}

// Connects and says hello. The daemon answers a hello with a HelloAck and then
// a PlaybackStateEvent with the current state, which toggle and watch use.
std::unique_ptr<Connection> connect(const Arguments& args) {
    auto reactor = Reactor::create();
    if (!reactor) {
        std::fprintf(stderr, "couldn't start the event loop: %s\n",
                     reactor.error().message().c_str());
        return nullptr;
    }
    auto c = std::make_unique<Connection>(std::move(*reactor));
    auto channel = IpcChannel::connect(c->reactor, args.name);
    if (!channel) {
        if (is_no_daemon(channel.error())) {
            std::fprintf(stderr, "no daemon running as %s\n", args.name.c_str());
        } else {
            std::fprintf(stderr, "couldn't connect to %s: %s\n", args.name.c_str(),
                         channel.error().message().c_str());
            if (channel.error() == std::errc::permission_denied ||
                channel.error() == std::errc::not_a_directory) {
                std::fprintf(stderr,
                             "either the daemon runs as another user, or the folder for the "
                             "socket ($XDG_RUNTIME_DIR on Linux) isn't yours and closed to "
                             "everyone else (mode 0700)\n");
            }
        }
        return nullptr;
    }
    c->channel.emplace(std::move(*channel));

    // Also so the daemon's log says "amctl connected" instead of "a client
    // (no hello yet)".
    const auto hello = encode_message(make_header(Opcode::HelloReq, 1),
                                      HelloBody{.name = make_peer_name("amctl")});
    if (!send_frame(*c->channel, hello)) {
        return nullptr;
    }
    return c;
}

constexpr std::uint64_t kRequestSeqId = 2; // the hello was 1

// ---- amctl ping --------------------------------------------------------------

int ping(Connection& c) {
    // The hello's answer comes first, so wait for it before starting the clock.
    if (!wait_for(c, Opcode::HelloAck)) {
        return kExitFailed;
    }
    const auto sent_at = Clock::now();
    if (!send_frame(*c.channel, encode_header(make_header(Opcode::Ping, kRequestSeqId)))) {
        return kExitFailed;
    }
    // The daemon's Pong carries the Ping's seq_id, like ipc_ping_pong does.
    for (;;) {
        auto pong = wait_for(c, Opcode::Pong);
        if (!pong) {
            return kExitFailed;
        }
        if (pong->header.seq_id == kRequestSeqId) {
            const auto took =
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - sent_at);
            std::printf("pong in %lld us\n", static_cast<long long>(took.count()));
            return kExitOk;
        }
    }
}

// ---- amctl watch and amctl current -------------------------------------------------------------

void print_state(const PlaybackStateBody& state, bool json) {
    if (json) {
        std::printf("{\"state\":\"%s\",\"position_micros\":%llu,\"volume_percent\":%u,"
                    "\"repeat\":\"%s\",\"shuffle\":%s}\n",
                    state_name(state.state).data(),
                    static_cast<unsigned long long>(state.position_micros),
                    static_cast<unsigned>(state.volume_percent),
                    am::amctl::repeat_name(state.repeat_mode).data(),
                    state.shuffle != 0 ? "true" : "false");
    } else {
        std::printf("%-9s %s  volume %u%%  repeat %s  shuffle %s\n", state_name(state.state).data(),
                    minutes_seconds(state.position_micros).c_str(),
                    static_cast<unsigned>(state.volume_percent),
                    am::amctl::repeat_name(state.repeat_mode).data(),
                    state.shuffle != 0 ? "on" : "off");
    }
    std::fflush(stdout); // so a script reading the pipe sees each line at once
}

// `text` as a JSON string, quotes included. Titles are UTF-8 from the daemon;
// only quotes, backslashes and control characters need escaping.
std::string json_string(std::string_view text) {
    std::string out = "\"";
    for (const char ch : text) {
        if (ch == '"' || ch == '\\') {
            out += '\\';
            out += ch;
        } else if (static_cast<unsigned char>(ch) < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof escaped, "\\u%04x", static_cast<unsigned>(ch));
            out += escaped;
        } else {
            out += ch;
        }
    }
    out += '"';
    return out;
}

void print_track(const TrackChangedBody& track, bool json) {
    if (json) {
        std::printf(
            "{\"track\":{\"source\":\"%s\",\"catalog_id\":%llu,\"title\":%s,\"artist\":%s,"
            "\"album\":%s,\"artwork_url\":%s,\"duration_micros\":%llu,\"queue_index\":%u}}\n",
            am::amctl::source_name(track.source).data(),
            static_cast<unsigned long long>(track.catalog_id),
            json_string(track_title(track)).c_str(), json_string(track_artist(track)).c_str(),
            json_string(track_album(track)).c_str(), json_string(track_artwork_url(track)).c_str(),
            static_cast<unsigned long long>(track.duration_micros),
            static_cast<unsigned>(track.queue_index));
    } else if (track.source == TrackSource::None) {
        std::printf("track     nothing loaded\n");
    } else {
        const std::string title(track_title(track));
        const std::string artist(track_artist(track));
        const std::string album(track_album(track));
        std::printf("track     %s\n", title.c_str());
        if (!artist.empty()) {
            std::printf("artist    %s\n", artist.c_str());
        }
        if (!album.empty()) {
            std::printf("album     %s\n", album.c_str());
        }
    }
    std::fflush(stdout);
}

void print_problem(PlaybackProblem problem, bool had_one, bool json) {
    const std::string name(am::amctl::problem_name(problem));
    if (json) {
        std::printf("{\"problem\":\"%s\"}\n", name.c_str());
    } else if (problem != PlaybackProblem::None || had_one) {
        std::printf("problem   %s\n", name.c_str());
    }
    std::fflush(stdout);
}

// "tone", "song 1440833098": the words `amctl queue` takes.
std::string item_name(const QueueItem& item) {
    std::string name(am::amctl::source_name(item.source));
    if (item.source == TrackSource::Catalog) {
        name += " " + std::to_string(item.catalog_id);
    }
    return name;
}

void print_queue(const QueueList& queue, bool json) {
    if (json) {
        std::string items;
        for (const QueueItem& item : queue.items) {
            items += items.empty() ? "" : ",";
            items += "{\"source\":\"" + std::string(am::amctl::source_name(item.source)) +
                     "\",\"catalog_id\":" + std::to_string(item.catalog_id) + "}";
        }
        std::printf("{\"queue\":{\"current_index\":%u,\"revision\":%u,\"items\":[%s]}}\n",
                    static_cast<unsigned>(queue.current_index),
                    static_cast<unsigned>(queue.revision), items.c_str());
    } else {
        std::printf("queue     %zu item%s\n", queue.items.size(),
                    queue.items.size() == 1 ? "" : "s");
        for (std::size_t i = 0; i < queue.items.size(); ++i) {
            std::printf("%s %4zu  %s\n", i == queue.current_index ? ">" : " ", i + 1,
                        item_name(queue.items[i]).c_str());
        }
    }
    std::fflush(stdout);
}

// What's loaded comes after the hello, by itself.
int show_track(Connection& c, bool json) {
    const auto event = wait_for(c, Opcode::TrackChangedEvent);
    if (!event) {
        return kExitFailed;
    }
    const auto track = decode_body<TrackChangedBody>(event->payload);
    if (!track) {
        std::fprintf(stderr, "the daemon sent a track amctl can't read\n");
        return kExitFailed;
    }
    print_track(*track, json);
    return kExitOk;
}

std::optional<QueueList> read_queue(const Frame& frame) {
    auto queue = decode_queue_list(frame.header.opcode, frame.payload);
    if (!queue) {
        std::fprintf(stderr, "the daemon sent a queue amctl can't read\n");
        return std::nullopt;
    }
    return std::move(*queue);
}

// Asks the daemon for the whole queue; a QueueListEvent comes back.
bool ask_for_queue(Connection& c) {
    return send_frame(*c.channel, encode_header(make_header(Opcode::QueueGetReq, kRequestSeqId)));
}

// The first events are the state, the track and the queue's revision at the
// time of the hello; after that, one per change. The queue itself is asked
// for when its revision isn't the one last printed, with one QueueGetReq in
// flight at most (the spec's QueueChangedEvent row): changes that come while
// a list is on its way are asked for once it's here. Ends cleanly when the
// daemon quits.
int watch(Connection& c, bool json) {
    std::optional<std::uint32_t> printed_revision;
    std::optional<std::uint32_t> newest_revision; // from the last QueueChangedEvent
    bool list_asked_for = false;
    bool had_problem = false;
    auto ask_if_behind = [&] {
        if (list_asked_for || newest_revision == printed_revision) {
            return true;
        }
        list_asked_for = true;
        return ask_for_queue(c);
    };
    for (;;) {
        auto frame = next_frame(c, std::nullopt);
        if (!frame) {
            if (frame.error() == ReadError::HungUp) {
                if (!json) {
                    std::printf("the daemon quit\n");
                }
                return kExitOk;
            }
            return kExitFailed;
        }
        if (frame->header.opcode == Opcode::TrackChangedEvent) {
            auto track = decode_body<TrackChangedBody>(frame->payload);
            if (!track) {
                std::fprintf(stderr, "the daemon sent a track amctl can't read\n");
                return kExitFailed;
            }
            print_track(*track, json);
            continue;
        }
        if (frame->header.opcode == Opcode::QueueChangedEvent) {
            auto status = decode_body<QueueStatusBody>(frame->payload);
            if (!status) {
                std::fprintf(stderr, "the daemon sent a queue change amctl can't read\n");
                return kExitFailed;
            }
            newest_revision = status->revision;
            if (!ask_if_behind()) {
                return kExitFailed;
            }
            continue;
        }
        if (frame->header.opcode == Opcode::QueueListEvent) {
            auto queue = read_queue(*frame);
            if (!queue) {
                return kExitFailed;
            }
            list_asked_for = false;
            if (queue->revision != printed_revision) {
                print_queue(*queue, json);
                printed_revision = queue->revision;
            }
            // The queue changed again while this list was on its way.
            if (!ask_if_behind()) {
                return kExitFailed;
            }
            continue;
        }
        if (frame->header.opcode == Opcode::PlaybackProblemEvent) {
            const auto body = decode_body<PlaybackProblemBody>(frame->payload);
            if (!body) {
                std::fprintf(stderr, "the daemon sent a problem amctl can't read\n");
                return kExitFailed;
            }
            print_problem(body->problem, had_problem, json);
            had_problem = body->problem != PlaybackProblem::None;
            continue;
        }
        if (frame->header.opcode != Opcode::PlaybackStateEvent) {
            continue;
        }
        auto state = read_state(*frame);
        if (!state) {
            return kExitFailed;
        }
        print_state(*state, json);
    }
}

// ---- amctl queue (no items) -------------------------------------------------

// QueueGetReq: an ack, then the queue.
std::optional<QueueList> get_queue(Connection& c) {
    if (!ask_for_queue(c)) {
        return std::nullopt;
    }
    const auto answer = wait_for_answer(c, kRequestSeqId);
    if (!answer) {
        return std::nullopt;
    }
    if (answer->status != CommandStatus::Ok) {
        std::printf("queue: %s\n", status_name(answer->status).data());
        return std::nullopt;
    }
    auto frame = wait_for(c, Opcode::QueueListEvent);
    if (!frame) {
        return std::nullopt;
    }
    return read_queue(*frame);
}

int show_queue(Connection& c, bool json) {
    const auto queue = get_queue(c);
    if (!queue) {
        return kExitFailed;
    }
    print_queue(*queue, json);
    return kExitOk;
}

// ---- equalizer ---------------------------------------------------------------

int equalizer(Connection& c, const Arguments& args) {
    // How it's set comes after the hello, and on and off keep its gains.
    const auto event = wait_for(c, Opcode::EqualizerEvent);
    if (!event) {
        return kExitFailed;
    }
    const auto now = decode_body<EqualizerBody>(event->payload);
    if (!now) {
        std::fprintf(stderr, "the daemon sent an equalizer amctl can't read\n");
        return kExitFailed;
    }
    if (!args.equalizer_on) {
        std::printf("equalizer: %s\n", now->on != 0 ? "on" : "off");
        for (std::size_t band = 0; band < kEqualizerBands; ++band) {
            std::printf("%6d Hz  %+5.1f dB\n", am::amctl::kBandHz[band], now->gains[band] / 10.0);
        }
        return kExitOk;
    }
    EqualizerBody wanted = *now;
    wanted.on = *args.equalizer_on ? 1 : 0;
    wanted.gains = args.equalizer_gains.value_or(now->gains);
    if (!send_frame(*c.channel,
                    encode_message(make_header(Opcode::SetEqualizerReq, kRequestSeqId), wanted))) {
        return kExitFailed;
    }
    const auto answer = wait_for_answer(c, kRequestSeqId);
    if (!answer) {
        return kExitFailed;
    }
    std::printf("equalizer %s: %s\n", wanted.on != 0 ? "on" : "off",
                am::amctl::answer_text(Command::Equalizer, answer->status).data());
    return answer->status == CommandStatus::Ok ? kExitOk : kExitFailed;
}

// ---- auth ------------------------------------------------------------------

// What went wrong on the way, after the state (AuthStatusBody::problem). A
// value a later daemon adds still says that something failed.
std::string_view auth_problem_text(AuthProblem problem) {
    switch (problem) {
    case AuthProblem::None:
        return {};
    case AuthProblem::VaultRefused:
        return "the keyring wouldn't let the daemon in (a dismissed password prompt?)";
    case AuthProblem::SignInCancelled:
        return "the sign-in was closed, or not finished in time";
    case AuthProblem::SignInFailed:
        return "Apple didn't take the sign-in";
    case AuthProblem::TokenRefused:
        return "Apple stopped taking the saved sign-in, so it was forgotten";
    }
    return "something went wrong (the daemon's log says what)";
}

// A sign-in under way: the daemon sends this client the sign-in page's
// address once the page is served, which can wait for the keyring's password
// (the page needs the developer token). The user opens it in a browser; it
// works once, for this user only (spec 3.3.3), and the sign-in goes on after
// amctl exits. One that ends first (SignedOut, or SignedIn from another
// client's page) says so instead.
int sign_in_page(Connection& c) {
    std::fprintf(stderr, "waiting for the sign-in page (the keyring may ask for its password)\n");
    const auto deadline = Clock::now() + kKeyringTimeout;
    for (;;) {
        auto frame = next_frame(c, deadline);
        if (!frame) {
            report(frame.error(), kKeyringTimeout);
            return kExitFailed;
        }
        if (frame->header.opcode == Opcode::SignInPageEvent) {
            const auto page = decode_body<SignInPageBody>(frame->payload);
            if (!page) {
                std::fprintf(stderr, "the daemon sent a sign-in page amctl can't read\n");
                return kExitFailed;
            }
            const std::string url(sign_in_page_url(*page));
            std::printf("auth sign-in: open this in your browser to sign in (it works once):\n"
                        "%s\n",
                        url.c_str());
            return kExitOk;
        }
        if (frame->header.opcode != Opcode::AuthStatusEvent) {
            continue;
        }
        const auto status = decode_body<AuthStatusBody>(frame->payload);
        if (!status) {
            std::fprintf(stderr, "the daemon sent a sign-in state amctl can't read\n");
            return kExitFailed;
        }
        if (status->state == AuthState::SigningIn) {
            continue;
        }
        std::printf("auth sign-in: %s\n", auth_state_text(status->state, status->problem).data());
        if (const std::string_view why = auth_problem_text(status->problem); !why.empty()) {
            std::printf("last attempt: %s\n", why.data());
        }
        return status->state == AuthState::SignedIn ? kExitOk : kExitFailed;
    }
}

// The AuthStatusEvent after the ack is the answer: straight away for a
// query, once the keyring is done for a sign-out, which can take a while if
// the keyring asks for its password first. (The one that follows the
// HelloAck came before the ack, so it's skipped.) A query answered with
// Checking (the daemon's first read, or a keyring that wouldn't open being
// read again) waits for the read's result the same way. A sign-out that
// ends anything but signed out has failed, and says why. A sign-in under
// way waits for the sign-in page's address (sign_in_page()).
int auth(Connection& c, const Arguments& args) {
    const std::string_view what = args.auth_action == AuthAction::SignIn    ? "auth sign-in"
                                  : args.auth_action == AuthAction::SignOut ? "auth sign-out"
                                                                            : "auth";
    if (!send_frame(
            *c.channel,
            encode_message(make_header(Opcode::AuthEscalationReq, kRequestSeqId),
                           AuthEscalationBody{.action = args.auth_action, .reserved = {}}))) {
        return kExitFailed;
    }
    AuthStatusBody auth_now{}; // Checking, until the daemon says
    const auto answer = wait_for_answer(c, kRequestSeqId, &auth_now);
    if (!answer) {
        return kExitFailed;
    }
    if (answer->status != CommandStatus::Ok) {
        std::printf(
            "%s: %s\n", what.data(),
            am::amctl::auth_refusal_text(args.auth_action, answer->status, auth_now).data());
        return kExitFailed;
    }
    const bool signing_out = args.auth_action == AuthAction::SignOut;
    if (signing_out) {
        std::fprintf(stderr, "waiting for the keyring (it may ask for its password)\n");
    }
    auto event =
        wait_for(c, Opcode::AuthStatusEvent, signing_out ? kKeyringTimeout : kReplyTimeout);
    if (!event) {
        return kExitFailed;
    }
    auto status = decode_body<AuthStatusBody>(event->payload);
    if (status && status->state == AuthState::Checking) {
        std::fprintf(stderr, "waiting for the keyring (it may ask for its password)\n");
        event = wait_for(c, Opcode::AuthStatusEvent, kKeyringTimeout);
        if (!event) {
            return kExitFailed;
        }
        status = decode_body<AuthStatusBody>(event->payload);
    }
    if (!status) {
        std::fprintf(stderr, "the daemon sent a sign-in state amctl can't read\n");
        return kExitFailed;
    }
    if (args.auth_action == AuthAction::SignIn && status->state == AuthState::SigningIn) {
        return sign_in_page(c);
    }
    const bool failed = signing_out && status->state != AuthState::SignedOut;
    if (failed) {
        const std::string_view why = auth_problem_text(status->problem);
        std::printf("%s: didn't sign out: %s; still %s\n", what.data(),
                    why.empty() ? "the daemon's log says why" : why.data(),
                    auth_state_text(status->state, status->problem).data());
        return kExitFailed;
    }
    std::printf("%s: %s\n", what.data(), auth_state_text(status->state, status->problem).data());
    const bool said_already =
        status->state == AuthState::Unavailable && status->problem == AuthProblem::VaultRefused;
    if (const std::string_view why = auth_problem_text(status->problem);
        !why.empty() && !said_already) {
        std::printf("last attempt: %s\n", why.data());
    }
    return kExitOk;
}

// ---- play, pause, stop, toggle, volume, load, seek, the queue ----------------

// Where `amctl seek` jumps to. A relative jump starts from the position in
// the event that follows the HelloAck, which is where playback is right now,
// and stops at 0. The daemon stops at the end.
std::optional<std::uint64_t> seek_target(Connection& c, const Arguments& args) {
    const std::uint64_t jump = args.seek_seconds * 1'000'000;
    if (args.seek_direction == 0) {
        return jump;
    }
    auto event = wait_for(c, Opcode::PlaybackStateEvent);
    if (!event) {
        return std::nullopt;
    }
    auto state = read_state(*event);
    if (!state) {
        return std::nullopt;
    }
    const std::uint64_t from = state->position_micros;
    if (args.seek_direction < 0) {
        return from > jump ? from - jump : 0;
    }
    return std::min(from + jump, kMaxSeekMicros);
}

// `queue play`, `queue remove` and `queue move` name a place in the queue as it
// is now, so they ask for it first and send its revision along.
int edit_queue(Connection& c, const Arguments& args) {
    constexpr std::uint64_t kEditSeqId = kRequestSeqId + 1; // the QueueGetReq was kRequestSeqId
    const auto queue = get_queue(c);
    if (!queue) {
        return kExitFailed;
    }
    const std::string place = std::to_string(args.queue_index + 1);
    std::string what;
    bool sent = false;
    // Whether it switches to another item, or to none.
    bool moves = false;
    if (args.command == Command::QueueMove) {
        what = "queue move " + place + " " + std::to_string(args.move_to + 1);
        sent = send_frame(*c.channel, encode_message(make_header(Opcode::QueueMoveReq, kEditSeqId),
                                                     QueueMoveBody{.from = args.queue_index,
                                                                   .to = args.move_to,
                                                                   .revision = queue->revision,
                                                                   .reserved = {}}));
    } else if (args.command == Command::QueueRemove) {
        what = "queue remove " + place;
        moves = args.queue_index == queue->current_index;
        sent =
            send_frame(*c.channel, encode_message(make_header(Opcode::QueueRemoveReq, kEditSeqId),
                                                  QueueRemoveBody{.index = args.queue_index,
                                                                  .revision = queue->revision,
                                                                  .reserved = {}}));
    } else {
        what = "queue play " + place;
        moves = true;
        sent =
            send_frame(*c.channel, encode_message(make_header(Opcode::QueuePlayItemReq, kEditSeqId),
                                                  QueuePlayItemBody{.index = args.queue_index,
                                                                    .revision = queue->revision,
                                                                    .reserved = {}}));
    }
    if (!sent) {
        return kExitFailed;
    }
    const auto answer = wait_for_answer(c, kEditSeqId);
    if (!answer) {
        return kExitFailed;
    }
    // The switch is done when its TrackChangedEvent arrives.
    if (moves && answer->status == CommandStatus::Ok && !wait_for(c, Opcode::TrackChangedEvent)) {
        return kExitFailed;
    }
    std::printf("%s: %s\n", what.c_str(),
                am::amctl::answer_text(args.command, answer->status).data());
    return answer->status == CommandStatus::Ok ? kExitOk : kExitFailed;
}

int send_request(Connection& c, const Arguments& args) {
    Command command = args.command;
    if (command == Command::Toggle) {
        // Same rule as the play/pause media key: pause if playing, otherwise
        // play. The current state is in the event that follows the HelloAck.
        auto event = wait_for(c, Opcode::PlaybackStateEvent);
        if (!event) {
            return kExitFailed;
        }
        auto state = read_state(*event);
        if (!state) {
            return kExitFailed;
        }
        command = state->state == PlaybackState::Playing ? Command::Pause : Command::Play;
    }

    bool sent = false;
    std::string what; // for the printed answer, e.g. "volume 30: ok"
    switch (command) {
    case Command::Play:
        what = "play";
        sent = send_frame(*c.channel, encode_header(make_header(Opcode::PlayReq, kRequestSeqId)));
        break;
    case Command::Pause:
        what = "pause";
        sent = send_frame(*c.channel, encode_header(make_header(Opcode::PauseReq, kRequestSeqId)));
        break;
    case Command::Stop:
        what = "stop";
        sent = send_frame(*c.channel, encode_header(make_header(Opcode::StopReq, kRequestSeqId)));
        break;
    case Command::Volume: {
        std::uint8_t now = 0;
        if (args.volume_direction != 0) {
            // From what it is in the event that follows the HelloAck.
            const auto event = wait_for(c, Opcode::PlaybackStateEvent);
            const auto state = event ? read_state(*event) : std::nullopt;
            if (!state) {
                return kExitFailed;
            }
            now = state->volume_percent;
        }
        const std::uint8_t percent = am::amctl::volume_target(args, now);
        what = "volume " + std::to_string(percent);
        sent =
            send_frame(*c.channel, encode_message(make_header(Opcode::SetVolumeReq, kRequestSeqId),
                                                  SetVolumeBody{.volume_percent = percent}));
        break;
    }
    case Command::Repeat:
        what = "repeat " + std::string(am::amctl::repeat_name(args.repeat_mode));
        sent = send_frame(*c.channel,
                          encode_message(make_header(Opcode::SetRepeatModeReq, kRequestSeqId),
                                         SetRepeatModeBody{.mode = args.repeat_mode}));
        break;
    case Command::Shuffle:
        what = args.shuffle ? "shuffle on" : "shuffle off";
        sent = send_frame(
            *c.channel,
            encode_message(make_header(Opcode::QueueShuffleReq, kRequestSeqId),
                           QueueShuffleBody{.on = static_cast<std::uint8_t>(args.shuffle ? 1 : 0),
                                            .reserved = {}}));
        break;
    case Command::Autoplay: {
        what = args.autoplay ? "autoplay on" : "autoplay off";
        // An older daemon would hang up on the request (spec 3.2.1).
        const auto event = wait_for(c, Opcode::PlaybackStateEvent);
        const auto state = event ? read_state(*event) : std::nullopt;
        if (!state) {
            return kExitFailed;
        }
        if (state->autoplay == AutoplayState::Unsupported) {
            std::printf("%s: this daemon can't do that\n", what.c_str());
            return kExitFailed;
        }
        sent = send_frame(*c.channel,
                          encode_message(make_header(Opcode::SetAutoplayReq, kRequestSeqId),
                                         SetAutoplayBody{.on = static_cast<std::uint8_t>(
                                                             args.autoplay ? 1 : 0)}));
        break;
    }
    case Command::Load:
        what = "load " + std::string(am::amctl::source_name(args.source));
        if (args.source == TrackSource::Catalog) {
            what += " " + std::to_string(args.catalog_id);
        }
        sent =
            send_frame(*c.channel, encode_message(make_header(Opcode::LoadTrackReq, kRequestSeqId),
                                                  LoadTrackBody{.catalog_id = args.catalog_id,
                                                                .source = args.source,
                                                                .reserved = {}}));
        break;
    case Command::Station: {
        what = "station " + args.station_id;
        const auto body = make_play_station(args.station_id);
        if (!body) {
            return kExitFailed; // parse_arguments() checked it
        }
        sent = send_frame(
            *c.channel, encode_message(make_header(Opcode::PlayStationReq, kRequestSeqId), *body));
        break;
    }
    case Command::Seek: {
        const auto target = seek_target(c, args);
        if (!target) {
            return kExitFailed;
        }
        what = "seek " + minutes_seconds(*target);
        sent = send_frame(*c.channel, encode_message(make_header(Opcode::SeekReq, kRequestSeqId),
                                                     SeekBody{.position_micros = *target}));
        break;
    }
    case Command::Next:
        what = "next";
        sent =
            send_frame(*c.channel, encode_header(make_header(Opcode::NextTrackReq, kRequestSeqId)));
        break;
    case Command::Quit:
        what = "quit";
        sent = send_frame(*c.channel, encode_header(make_header(Opcode::QuitReq, kRequestSeqId)));
        break;
    case Command::QueueClear:
        what = "queue clear";
        sent = send_frame(*c.channel,
                          encode_header(make_header(Opcode::QueueClearReq, kRequestSeqId)));
        break;
    case Command::Previous:
        what = "previous";
        sent = send_frame(*c.channel,
                          encode_header(make_header(Opcode::PreviousTrackReq, kRequestSeqId)));
        break;
    case Command::ReplaceQueue:
    case Command::AppendToQueue:
    case Command::QueueNext: {
        const bool replace = command == Command::ReplaceQueue;
        const bool next = command == Command::QueueNext;
        const Opcode opcode = replace ? Opcode::QueueReplaceReq
                              : next  ? Opcode::QueuePlayNextReq
                                      : Opcode::QueueAppendReq;
        what = (replace ? "queue "
                : next  ? "queue next "
                        : "queue add ") +
               std::to_string(args.queue_items.size()) +
               (args.queue_items.size() == 1 ? " item" : " items");
        const auto frame =
            encode_queue_message(make_header(opcode, kRequestSeqId), 0, args.queue_items);
        if (!frame) {
            std::fprintf(stderr, "amctl can't send that queue\n"); // parse_queue_items() checked it
            return kExitFailed;
        }
        sent = send_frame(*c.channel, *frame);
        break;
    }
    case Command::Toggle: // turned into Play or Pause above
    case Command::Ping:   // main() sends these elsewhere; listed to keep the switch complete
    case Command::Help:
    case Command::Status:
    case Command::Current:
    case Command::Watch:
    case Command::ShowQueue:
    case Command::QueueRemove:
    case Command::QueueMove:
    case Command::QueuePlay:
    case Command::Auth:
    case Command::Equalizer:
        return kExitFailed;
    }
    if (!sent) {
        return kExitFailed;
    }

    auto answer = wait_for_answer(c, kRequestSeqId);
    if (!answer) {
        return kExitFailed;
    }
    // The Ack only says that Apple is being asked.
    if (command == Command::Station && answer->status == CommandStatus::Ok) {
        answer = wait_for_station(c, kRequestSeqId);
        if (!answer) {
            return kExitFailed;
        }
    }
    // A seek, or a switch to another item, is done when its
    // PlaybackStateEvent arrives, a moment after the ack. Wait for it, so
    // `amctl seek 1:23; amctl status` shows 1:23. (A Previous that restarts
    // what plays is a seek.)
    const bool moves = command == Command::Seek || command == Command::Next ||
                       command == Command::Previous || command == Command::ReplaceQueue;
    if (moves && answer->status == CommandStatus::Ok && !wait_for(c, Opcode::PlaybackStateEvent)) {
        return kExitFailed;
    }
    std::printf("%s: %s\n", what.c_str(), am::amctl::answer_text(command, answer->status).data());
    return answer->status == CommandStatus::Ok ? kExitOk : kExitFailed;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string_view> words;
    for (int i = 1; i < argc; ++i) {
        words.emplace_back(argv[i]);
    }
    const auto args = am::amctl::parse_arguments(words);
    if (!args) {
        std::fprintf(stderr, "amctl: %s\n\n%s", args.error().c_str(), am::amctl::kUsage.data());
        return kExitBadArguments;
    }
    if (args->command == Command::Help) {
        std::fputs(am::amctl::kUsage.data(), stdout);
        return kExitOk;
    }
    if (args->command == Command::Status) {
        return show_status(*args);
    }

    auto connection = connect(*args);
    if (!connection) {
        return kExitFailed;
    }
    switch (args->command) {
    case Command::Ping:
        return ping(*connection);
    case Command::Current:
        return show_track(*connection, args->json);
    case Command::Watch:
        return watch(*connection, args->json);
    case Command::ShowQueue:
        return show_queue(*connection, args->json);
    case Command::QueueRemove:
    case Command::QueueMove:
    case Command::QueuePlay:
        return edit_queue(*connection, *args);
    case Command::Auth:
        return auth(*connection, *args);
    case Command::Equalizer:
        return equalizer(*connection, *args);
    default:
        return send_request(*connection, *args);
    }
}
