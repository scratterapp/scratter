#include "client/daemon_link.hpp"

#include "client/queue_fetch.hpp"
#include "common/ipc_messages.hpp"
#include "reactor.hpp"

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace am::client {

namespace {

using namespace am::common;
using Clock = std::chrono::steady_clock;

bool is_no_daemon(std::error_code error) {
    return error == std::errc::connection_refused || error == std::errc::no_such_file_or_directory;
}

CommandOutcome outcome_of(CommandStatus status) {
    switch (status) {
    case CommandStatus::Ok:
        return CommandOutcome::Ok;
    case CommandStatus::BadRequest:
        return CommandOutcome::BadRequest;
    case CommandStatus::NotSupported:
        return CommandOutcome::NotSupported;
    case CommandStatus::Failed:
        return CommandOutcome::Failed;
    }
    return CommandOutcome::Failed; // is_valid() already refused anything else
}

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

// A command the window asked for, waiting in the queue.
struct Request {
    RequestId id = 0;
    Command command = Command::Play;
    std::uint8_t volume_percent = 0;          // SetVolume only
    RepeatMode repeat_mode = RepeatMode::Off; // SetRepeatMode only
    bool shuffle = false;                     // SetShuffle only
    bool autoplay = false;                    // SetAutoplay only
    EqualizerBody equalizer{};                // SetEqualizer only
    PlayStationBody station{};                // PlayStation only
    TrackSource source = TrackSource::Tone;   // LoadTrack only
    std::uint64_t position_micros = 0;        // Seek only
    std::uint64_t catalog_id = 0;             // LoadTrack of TrackSource::Catalog only
    std::vector<QueueItem> queue_items;       // ReplaceQueue, AppendQueue and PlayNext
    std::size_t queue_index = 0;              // ReplaceQueue, and the item for the three below
    std::size_t queue_to = 0;                 // MoveInQueue only
    std::uint32_t queue_revision = 0;         // RemoveFromQueue, MoveInQueue and PlayFromQueue
    bool play_if_paused = false;              // ReplaceQueue and PlayFromQueue
};

// A command that went out, waiting for its CommandAck or CommandNak.
struct Pending {
    RequestId id = 0;
    Command command = Command::Play;
    Clock::time_point deadline{};
    bool play_if_paused = false; // send PlayReq on Ok if not playing
    bool silent = false;         // internal follow-up: don't overwrite DaemonState::last_result
};

enum class SendResult : std::uint8_t { Sent, BadRequest, ConnectionLost };

} // namespace

struct DaemonLink::Impl {
    Impl(DaemonLinkOptions o, WakeCallback w, pal::Reactor r)
        : options(std::move(o)), on_change(std::move(w)), reactor(std::move(r)) {}

    const DaemonLinkOptions options;
    const WakeCallback on_change;
    pal::Reactor reactor; // used only on `thread`, apart from wake() and stop()
    std::thread thread;

    // ---- Shared by both threads, under `mutex` ----
    mutable std::mutex mutex;
    DaemonState state;
    std::vector<Request> queue;
    std::uint64_t next_seq_id = 1;

    // ---- The connection thread's own ----
    std::optional<pal::IpcChannel> channel;
    std::vector<std::byte> buffer = std::vector<std::byte>(kMaxFrameBytes);
    std::optional<Clock::time_point> hello_deadline; // set until the HelloAck arrives
    Clock::time_point settled_at{};                  // HelloAck + first_reply_timeout (#530)
    std::vector<Pending> pending;
    std::optional<RequestId> station; // Acked, and its StationResultEvent still to come
    Clock::time_point station_deadline{};
    Clock::time_point next_connect_at{};
    QueueFetch queue_fetch; // when to send the link's own QueueGetReq (#359)

    // The connection thread's whole life.
    void run() {
        reactor.set_wake_callback([this] { send_queued(); });
        try_connect();
        if (auto ran = reactor.run(); !ran) {
            set_status(LinkStatus::Failed, ran.error());
        }
        channel.reset(); // closed on the thread that owns it
    }

    // Changes the shared state with `change`, then tells the window if
    // anything is different. The wake callback runs outside the lock, so the
    // window can call state() from it without deadlocking.
    template <typename Change> void publish(Change&& change) {
        bool changed = false;
        {
            std::lock_guard lock(mutex);
            const DaemonState before = state;
            std::forward<Change>(change)(state);
            changed = !(before == state);
        }
        if (changed && on_change) {
            on_change();
        }
    }

    void set_status(LinkStatus status, std::error_code error = {}) {
        publish([&](DaemonState& s) {
            s.status = status;
            s.error = error;
            s.looked = true;
            s.playback_problem = common::PlaybackProblem::None;
            s.sign_in_page_due = false;
        });
    }

    void finish(RequestId id, Command command, CommandOutcome outcome) {
        publish([&](DaemonState& s) {
            s.last_result = CommandResult{id, command, outcome};
            if (command == Command::PlayStation && outcome != CommandOutcome::Ok) {
                set_station_result(s, id, outcome, true); // no StationResultEvent follows
            }
            if (command == Command::SignIn && outcome != CommandOutcome::Ok) {
                s.sign_in_page_due = false; // no address follows
            }
        });
    }

    std::uint64_t take_seq_id() {
        std::lock_guard lock(mutex);
        return next_seq_id++;
    }

    // When to give up on the answer to what's being sent now: longer just
    // after connecting, while the daemon may be starting the browser.
    Clock::time_point answer_deadline() const {
        return std::max(Clock::now() + options.reply_timeout, settled_at);
    }

    // ---- Connecting and hanging up ----

    void try_connect() {
        auto connected = pal::IpcChannel::connect(reactor, options.name);
        if (!connected) {
            if (is_no_daemon(connected.error())) {
                set_status(LinkStatus::NotRunning);
            } else {
                // permission_denied, for one: the socket checks from PR #59
                // turned the daemon down. The error says why.
                set_status(LinkStatus::Failed, connected.error());
            }
            next_connect_at = Clock::now() + options.retry_interval;
            arm_timer();
            return;
        }
        channel.emplace(std::move(*connected));
        channel->set_readable_callback([this] { read_messages(); });

        const auto hello = encode_message(make_header(Opcode::HelloReq, take_seq_id()),
                                          HelloBody{.name = make_peer_name(kWindowPeerName)});
        if (!send_frame(hello)) {
            return; // send_frame() already hung up
        }
        hello_deadline = Clock::now() + options.reply_timeout;
        set_status(LinkStatus::Connecting);
        arm_timer();
    }

    // Closes the connection and schedules the next try. `status` is
    // NotRunning when the daemon hung up, Failed when we gave up on it.
    void hang_up(LinkStatus status, std::error_code error = {}) {
        channel.reset(); // allowed from inside the channel's own callback
        hello_deadline.reset();
        queue_fetch.reset();
        const CommandOutcome lost = error == std::errc::timed_out ? CommandOutcome::TimedOut
                                                                  : CommandOutcome::ConnectionLost;
        // The station before what's pending, which can be a newer one.
        if (const auto asked = std::exchange(station, std::nullopt)) {
            finish_station(*asked, lost);
        }
        for (const Pending& p : pending) {
            if (!p.silent) {
                finish(p.id, p.command, lost);
            }
        }
        pending.clear();
        set_status(status, error);
        next_connect_at = Clock::now() + options.retry_interval;
        arm_timer();
    }

    void finish_station(RequestId id, CommandOutcome outcome) {
        publish([&](DaemonState& s) { set_station_result(s, id, outcome, false); });
    }

    // Never replaces a newer station's: the window waits for that one, and only the last is kept.
    static void set_station_result(DaemonState& s, RequestId id, CommandOutcome outcome,
                                   bool refused) {
        if (s.station_result && s.station_result->id > id) {
            return;
        }
        s.station_result = CommandResult{id, Command::PlayStation, outcome};
        s.station_refused = refused;
    }

    // For what a click started, when it leaves the player paused or stopped.
    void play_unless_playing() {
        PlaybackState current = PlaybackState::Stopped;
        {
            std::lock_guard lock(mutex);
            current = state.playback;
        }
        if (current == PlaybackState::Playing || current == PlaybackState::Buffering) {
            return;
        }
        const RequestId play_id = take_seq_id();
        if (send_frame(encode_header(make_header(Opcode::PlayReq, play_id)))) {
            pending.push_back({.id = play_id,
                               .command = Command::Play,
                               .deadline = answer_deadline(),
                               .play_if_paused = false,
                               .silent = true});
        }
    }

    // Sends one frame. A full socket means the daemon has stopped reading
    // (it reads everything as it arrives), so that counts as stuck. A closed one
    // counts as sent: read_messages() still takes what the daemon said first, a
    // QuitEvent perhaps, then hangs up, which fails whatever waits for an answer.
    bool send_frame(std::span<const std::byte> frame) {
        auto sent = channel->send(frame);
        if (!sent) {
            hang_up(LinkStatus::Failed, sent.error());
            return false;
        }
        if (*sent == pal::IoStatus::WouldBlock) {
            hang_up(LinkStatus::Failed, std::make_error_code(std::errc::timed_out));
            return false;
        }
        return true;
    }

    // ---- The one reactor timer ----
    //
    // The reactor has one timer, and the link needs four kinds of deadline:
    // the next connection attempt, the hello's answer, each command's answer,
    // and a station's songs. So the timer is always set for the earliest of whichever apply.

    void arm_timer() {
        std::optional<Clock::time_point> next;
        if (!channel) {
            next = next_connect_at;
        } else {
            next = hello_deadline;
            for (const Pending& p : pending) {
                if (!next || p.deadline < *next) {
                    next = p.deadline;
                }
            }
            if (station && (!next || station_deadline < *next)) {
                next = station_deadline;
            }
        }
        if (!next) {
            reactor.cancel_timer();
            return;
        }
        const auto delay =
            std::max(std::chrono::milliseconds{0},
                     std::chrono::ceil<std::chrono::milliseconds>(*next - Clock::now()));
        if (auto set = reactor.set_timer(delay, [this] { on_timer(); }); !set) {
            set_status(LinkStatus::Failed, set.error());
        }
    }

    void on_timer() {
        const auto now = Clock::now();
        if (!channel) {
            if (now >= next_connect_at) {
                try_connect();
            } else {
                arm_timer();
            }
            return;
        }
        const bool hello_late = hello_deadline && now >= *hello_deadline;
        const bool answer_late =
            std::ranges::any_of(pending, [&](const Pending& p) { return now >= p.deadline; });
        if (hello_late || answer_late) {
            hang_up(LinkStatus::Failed, std::make_error_code(std::errc::timed_out));
            return;
        }
        if (station && now >= station_deadline) {
            // The daemon answers everything else, so the connection stays.
            finish_station(*std::exchange(station, std::nullopt), CommandOutcome::TimedOut);
        }
        arm_timer();
    }

    // ---- Messages from the daemon ----

    // The readable callback: takes every waiting message.
    void read_messages() {
        while (channel) {
            auto received = channel->receive(buffer);
            if (!received) {
                hang_up(LinkStatus::Failed, received.error());
                return;
            }
            if (received->status == pal::IoStatus::PeerClosed) {
                hang_up(LinkStatus::NotRunning);
                return;
            }
            if (received->status == pal::IoStatus::WouldBlock) {
                return;
            }
            const std::span<const std::byte> frame(buffer.data(), received->bytes);
            auto header = validate_frame(frame);
            if (!header || !handle(*header, frame.subspan(kFrameHeaderBytes))) {
                hang_up(LinkStatus::Failed, std::make_error_code(std::errc::bad_message));
                return;
            }
        }
    }

    // One valid frame. False if its body doesn't decode.
    bool handle(const FrameHeader& header, std::span<const std::byte> payload) {
        switch (header.opcode) {
        case Opcode::HelloAck: {
            auto body = decode_body<HelloBody>(payload);
            if (!body) {
                return false;
            }
            hello_deadline.reset();
            settled_at = Clock::now() + options.first_reply_timeout;
            publish([&](DaemonState& s) {
                s.status = LinkStatus::Connected;
                s.error = {};
                ++s.connection_count;
                s.daemon_name = peer_name(*body);
                // What a daemon from before said no longer counts; this one
                // sends its own state straight after the hello.
                s.has_playback = false;
                s.has_track = false;
                s.has_queue = false;
                s.queue_revision = 0;
                s.queue_list.reset();
                s.has_auth = false;
                s.has_equalizer = false;
            });
            queue_fetch.reset();
            arm_timer();
            return true;
        }
        case Opcode::PlaybackStateEvent: {
            auto body = decode_body<PlaybackStateBody>(payload);
            if (!body) {
                return false;
            }
            publish([&](DaemonState& s) {
                if (!s.has_playback) {
                    s.state_arrived_at = Clock::now(); // the first of this connection
                }
                s.has_playback = true;
                s.playback = body->state;
                s.volume_percent = body->volume_percent;
                s.repeat_mode = body->repeat_mode;
                s.shuffle = body->shuffle != 0;
                s.autoplay = body->autoplay;
                s.position_micros = body->position_micros;
            });
            return true;
        }
        case Opcode::TrackChangedEvent: {
            auto body = decode_body<TrackChangedBody>(payload);
            if (!body) {
                return false;
            }
            publish([&](DaemonState& s) {
                s.has_track = true;
                s.track_source = body->source;
                s.track_title = std::string(track_title(*body));
                s.track_artist = std::string(track_artist(*body));
                s.track_album = std::string(track_album(*body));
                s.track_artwork_url = std::string(track_artwork_url(*body));
                s.track_duration_micros = body->duration_micros;
                s.track_catalog_id = body->catalog_id;
                s.track_queue_index = body->queue_index;
                s.track_queue_revision = s.queue_revision;
            });
            // A refused QueueGetReq waits for an event like this one to ask
            // again (once per event; nothing when nothing is behind).
            if (queue_fetch.retry()) {
                ask_for_queue();
            }
            return true;
        }
        case Opcode::QueueChangedEvent: {
            auto body = decode_body<QueueStatusBody>(payload);
            if (!body) {
                return false;
            }
            publish([&](DaemonState& s) {
                s.has_queue = true;
                s.queue_revision = body->revision;
            });
            if (queue_fetch.changed(body->revision)) {
                ask_for_queue();
            }
            return true;
        }
        case Opcode::QueueListEvent: {
            auto list = decode_queue_list(header.opcode, payload);
            if (!list) {
                return false;
            }
            const std::uint32_t revision = list->revision;
            auto shared = std::make_shared<const QueueList>(std::move(*list));
            publish([&](DaemonState& s) { s.queue_list = std::move(shared); });
            // The queue changed again while this list was on its way.
            if (queue_fetch.listed(revision)) {
                ask_for_queue();
            }
            return true;
        }
        case Opcode::AuthStatusEvent: {
            auto body = decode_body<AuthStatusBody>(payload);
            if (!body) {
                return false;
            }
            publish([&](DaemonState& s) {
                s.has_auth = true;
                if (s.auth == common::AuthState::SigningIn &&
                    body->state != common::AuthState::SigningIn) {
                    s.sign_in_page_due = false; // it ended without one
                }
                s.auth = body->state;
                s.auth_problem = body->problem;
            });
            return true;
        }
        case Opcode::PlaybackProblemEvent: {
            auto body = decode_body<PlaybackProblemBody>(payload);
            if (!body) {
                return false;
            }
            publish([&](DaemonState& s) { s.playback_problem = body->problem; });
            return true;
        }
        case Opcode::EqualizerEvent: {
            auto body = decode_body<EqualizerBody>(payload);
            if (!body) {
                return false;
            }
            publish([&](DaemonState& s) {
                s.has_equalizer = true;
                s.equalizer = *body;
            });
            return true;
        }
        case Opcode::SignInPageEvent: {
            // decode_body() takes only a plain http://127.0.0.1 address
            // (is_sign_in_page_url()), so the window can't be sent elsewhere.
            auto body = decode_body<SignInPageBody>(payload);
            if (!body) {
                return false;
            }
            publish([&](DaemonState& s) {
                s.sign_in_page_url = std::string(sign_in_page_url(*body));
                ++s.sign_in_page_count;
                s.sign_in_page_due = false;
            });
            return true;
        }
        case Opcode::StationResultEvent: {
            auto body = decode_body<CommandResultBody>(payload);
            if (!body) {
                return false;
            }
            if (body->request_opcode != Opcode::PlayStationReq) {
                return true;
            }
            if (station == body->request_seq_id) {
                station.reset();
            }
            const CommandOutcome outcome = outcome_of(body->status);
            finish_station(body->request_seq_id, outcome);
            if (outcome == CommandOutcome::Ok && channel) {
                play_unless_playing();
                arm_timer();
            }
            return true;
        }
        case Opcode::RaiseWindowEvent: {
            if (!expect_no_body(payload)) {
                return false;
            }
            publish([](DaemonState& s) { ++s.raise_count; });
            return true;
        }
        case Opcode::QuitEvent: {
            if (!expect_no_body(payload)) {
                return false;
            }
            // Before the hello's answer, it's meant for the windows open until now.
            publish([](DaemonState& s) {
                if (s.status == LinkStatus::Connected) {
                    s.daemon_quits = true;
                }
            });
            return true;
        }
        case Opcode::CommandAck:
        case Opcode::CommandNak: {
            auto body = decode_body<CommandResultBody>(payload);
            if (!body) {
                return false;
            }
            // Match the answer to its request by seq_id. One we're not
            // waiting for (it already timed out) is ignored.
            auto it = std::ranges::find(pending, body->request_seq_id, &Pending::id);
            if (it != pending.end()) {
                const Pending done = *it;
                pending.erase(it);
                const CommandOutcome outcome = outcome_of(body->status);
                if (!done.silent) {
                    finish(done.id, done.command, outcome);
                }
                if (done.command == Command::GetQueue && outcome != CommandOutcome::Ok) {
                    queue_fetch.refused(); // no list is coming
                }
                if (done.command == Command::PlayStation && outcome == CommandOutcome::Ok) {
                    station = done.id; // a StationResultEvent follows
                    station_deadline = Clock::now() + options.station_timeout;
                }
                if (done.play_if_paused && outcome == CommandOutcome::Ok && channel) {
                    play_unless_playing();
                }
                arm_timer();
            }
            return true;
        }
        default:
            return true; // nothing the window needs yet (a Pong, say)
        }
    }

    // The link's own QueueGetReq, when queue_fetch says the queue it has is
    // behind. Its answer is waited for like a command's, without showing in
    // last_result; the list that follows lands in DaemonState::queue_list.
    void ask_for_queue() {
        const RequestId id = take_seq_id();
        if (!send_frame(encode_header(make_header(Opcode::QueueGetReq, id)))) {
            return; // send_frame() already hung up
        }
        pending.push_back({.id = id,
                           .command = Command::GetQueue,
                           .deadline = answer_deadline(),
                           .play_if_paused = false,
                           .silent = true});
        arm_timer();
    }

    // ---- Commands from the window ----

    // The wake callback: sends everything the window queued since last time.
    void send_queued() {
        std::vector<Request> requests;
        bool connected = false;
        PlaybackState playback = PlaybackState::Stopped;
        {
            std::lock_guard lock(mutex);
            requests.swap(queue);
            connected = state.status == LinkStatus::Connected;
            playback = state.playback;
        }
        for (const Request& r : requests) {
            if (!connected || !channel) {
                finish(r.id, r.command, CommandOutcome::NotConnected);
                continue;
            }
            const SendResult sent = send_request(r, playback);
            if (sent == SendResult::BadRequest) {
                finish(r.id, r.command, CommandOutcome::BadRequest);
                continue;
            }
            if (sent == SendResult::ConnectionLost) {
                finish(r.id, r.command, CommandOutcome::ConnectionLost);
                connected = false; // the rest get NotConnected
                continue;
            }
            pending.push_back({.id = r.id,
                               .command = r.command,
                               .deadline = answer_deadline(),
                               .play_if_paused = r.play_if_paused,
                               .silent = false});
        }
        arm_timer();
    }

    SendResult send_request(const Request& r, PlaybackState playback) {
        auto transmit = [this](std::span<const std::byte> frame) {
            return send_frame(frame) ? SendResult::Sent : SendResult::ConnectionLost;
        };
        const FrameHeader play = make_header(Opcode::PlayReq, r.id);
        const FrameHeader pause = make_header(Opcode::PauseReq, r.id);
        switch (r.command) {
        case Command::Play:
            return transmit(encode_header(play));
        case Command::Pause:
            return transmit(encode_header(pause));
        case Command::Stop:
            return transmit(encode_header(make_header(Opcode::StopReq, r.id)));
        case Command::Toggle:
            // The play/pause media key's rule: pause if playing, else play.
            return transmit(encode_header(playback == PlaybackState::Playing ? pause : play));
        case Command::Next:
            return transmit(encode_header(make_header(Opcode::NextTrackReq, r.id)));
        case Command::Previous:
            return transmit(encode_header(make_header(Opcode::PreviousTrackReq, r.id)));
        case Command::GetQueue:
            return transmit(encode_header(make_header(Opcode::QueueGetReq, r.id)));
        case Command::SetVolume:
            return transmit(encode_message(make_header(Opcode::SetVolumeReq, r.id),
                                           SetVolumeBody{.volume_percent = r.volume_percent}));
        case Command::SetRepeatMode:
            return transmit(encode_message(make_header(Opcode::SetRepeatModeReq, r.id),
                                           SetRepeatModeBody{.mode = r.repeat_mode}));
        case Command::SetShuffle:
            return transmit(
                encode_message(make_header(Opcode::QueueShuffleReq, r.id),
                               QueueShuffleBody{.on = std::uint8_t{r.shuffle}, .reserved = {}}));
        case Command::SetAutoplay:
            return transmit(encode_message(make_header(Opcode::SetAutoplayReq, r.id),
                                           SetAutoplayBody{.on = std::uint8_t{r.autoplay}}));
        case Command::PlayStation:
            if (!is_valid(r.station)) {
                return SendResult::BadRequest;
            }
            return transmit(encode_message(make_header(Opcode::PlayStationReq, r.id), r.station));
        case Command::SetEqualizer:
            return transmit(
                encode_message(make_header(Opcode::SetEqualizerReq, r.id), r.equalizer));
        case Command::LoadTrack:
            return transmit(encode_message(
                make_header(Opcode::LoadTrackReq, r.id),
                LoadTrackBody{.catalog_id = r.catalog_id, .source = r.source, .reserved = {}}));
        case Command::ReplaceQueue: {
            const auto frame = encode_queue_message(make_header(Opcode::QueueReplaceReq, r.id),
                                                    r.queue_index, r.queue_items);
            if (!frame) {
                return SendResult::BadRequest;
            }
            return transmit(*frame);
        }
        case Command::AppendQueue:
        case Command::PlayNext: {
            const Opcode opcode =
                r.command == Command::PlayNext ? Opcode::QueuePlayNextReq : Opcode::QueueAppendReq;
            const auto frame = encode_queue_message(make_header(opcode, r.id), 0, r.queue_items);
            if (!frame) {
                return SendResult::BadRequest;
            }
            return transmit(*frame);
        }
        // The window's positions come from a queue list, so they always fit.
        case Command::RemoveFromQueue:
            return transmit(
                encode_message(make_header(Opcode::QueueRemoveReq, r.id),
                               QueueRemoveBody{.index = static_cast<std::uint32_t>(r.queue_index),
                                               .revision = r.queue_revision,
                                               .reserved = {}}));
        case Command::Quit:
            return transmit(encode_header(make_header(Opcode::QuitReq, r.id)));
        case Command::WindowClosing:
            return transmit(encode_header(make_header(Opcode::WindowClosingReq, r.id)));
        case Command::ClearQueue:
            return transmit(encode_header(make_header(Opcode::QueueClearReq, r.id)));
        case Command::MoveInQueue:
            return transmit(
                encode_message(make_header(Opcode::QueueMoveReq, r.id),
                               QueueMoveBody{.from = static_cast<std::uint32_t>(r.queue_index),
                                             .to = static_cast<std::uint32_t>(r.queue_to),
                                             .revision = r.queue_revision,
                                             .reserved = {}}));
        case Command::PlayFromQueue:
            return transmit(
                encode_message(make_header(Opcode::QueuePlayItemReq, r.id),
                               QueuePlayItemBody{.index = static_cast<std::uint32_t>(r.queue_index),
                                                 .revision = r.queue_revision,
                                                 .reserved = {}}));
        case Command::Seek:
            return transmit(encode_message(make_header(Opcode::SeekReq, r.id),
                                           SeekBody{.position_micros = r.position_micros}));
        case Command::SignIn:
        case Command::SignOut:
        case Command::CheckSignIn:
            return transmit(encode_message(
                make_header(Opcode::AuthEscalationReq, r.id),
                AuthEscalationBody{.action = r.command == Command::SignIn    ? AuthAction::SignIn
                                             : r.command == Command::SignOut ? AuthAction::SignOut
                                                                             : AuthAction::Query,
                                   .reserved = {}}));
        }
        return SendResult::ConnectionLost;
    }

    RequestId enqueue(Request request) {
        RequestId id = 0;
        {
            std::lock_guard lock(mutex);
            id = next_seq_id++;
            request.id = id;
            if (request.command == Command::SignIn) {
                state.sign_in_page_due = true;
            }
            queue.push_back(std::move(request));
        }
        reactor.wake();
        return id;
    }
};

std::expected<std::unique_ptr<DaemonLink>, std::error_code>
DaemonLink::start(DaemonLinkOptions options, WakeCallback on_change) {
    auto reactor = pal::Reactor::create();
    if (!reactor) {
        return std::unexpected(reactor.error());
    }
    // The Impl lives on the heap and never moves, so the reactor stays put
    // for the channels that keep a reference to it.
    auto impl =
        std::make_unique<Impl>(std::move(options), std::move(on_change), std::move(*reactor));
    Impl* raw = impl.get();
    impl->thread = std::thread([raw] { raw->run(); });
    return std::unique_ptr<DaemonLink>(new DaemonLink(std::move(impl)));
}

DaemonLink::DaemonLink(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

DaemonLink::~DaemonLink() {
    impl_->reactor.stop();
    impl_->thread.join();
}

DaemonState DaemonLink::state() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->state;
}

RequestId DaemonLink::ask(Command command, std::uint8_t volume_percent, TrackSource source,
                          std::uint64_t position_micros, std::uint64_t catalog_id) {
    return impl_->enqueue({.id = 0,
                           .command = command,
                           .volume_percent = volume_percent,
                           .repeat_mode = RepeatMode::Off,
                           .source = source,
                           .position_micros = position_micros,
                           .catalog_id = catalog_id,
                           .queue_items = {},
                           .queue_index = 0,
                           .play_if_paused = false});
}

RequestId DaemonLink::play() { return ask(Command::Play, 0); }
RequestId DaemonLink::pause() { return ask(Command::Pause, 0); }
RequestId DaemonLink::stop() { return ask(Command::Stop, 0); }
RequestId DaemonLink::toggle() { return ask(Command::Toggle, 0); }
RequestId DaemonLink::next() { return ask(Command::Next, 0); }
RequestId DaemonLink::previous() { return ask(Command::Previous, 0); }
RequestId DaemonLink::set_volume(std::uint8_t percent) {
    if (percent != 0) {
        before_mute_ = kQuietVolume; // set by hand: the last mute is over
    }
    return ask(Command::SetVolume, percent);
}
RequestId DaemonLink::set_repeat_mode(common::RepeatMode mode) {
    return impl_->enqueue({.id = 0,
                           .command = Command::SetRepeatMode,
                           .volume_percent = 0,
                           .repeat_mode = mode,
                           .source = TrackSource::Tone,
                           .position_micros = 0,
                           .catalog_id = 0,
                           .queue_items = {},
                           .queue_index = 0,
                           .play_if_paused = false});
}
RequestId DaemonLink::set_shuffle(bool on) {
    Request request;
    request.command = Command::SetShuffle;
    request.shuffle = on;
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::set_autoplay(bool on) {
    Request request;
    request.command = Command::SetAutoplay;
    request.autoplay = on;
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::play_station(std::string_view station_id) {
    Request request;
    request.command = Command::PlayStation;
    // An id that isn't one stays empty, which send_request() refuses.
    request.station = common::make_play_station(station_id).value_or(PlayStationBody{});
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::set_equalizer(const EqualizerBody& wanted) {
    Request request;
    request.command = Command::SetEqualizer;
    request.equalizer = wanted;
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::load_track(TrackSource source) { return ask(Command::LoadTrack, 0, source); }
RequestId DaemonLink::load_song(std::uint64_t catalog_id) {
    return ask(Command::LoadTrack, 0, TrackSource::Catalog, 0, catalog_id);
}
RequestId DaemonLink::replace_queue(std::vector<QueueItem> items, std::size_t start_index,
                                    bool play_if_paused) {
    return impl_->enqueue({.id = 0,
                           .command = Command::ReplaceQueue,
                           .volume_percent = 0,
                           .repeat_mode = RepeatMode::Off,
                           .source = TrackSource::Catalog,
                           .position_micros = 0,
                           .catalog_id = 0,
                           .queue_items = std::move(items),
                           .queue_index = start_index,
                           .play_if_paused = play_if_paused});
}
RequestId DaemonLink::append_queue(std::vector<QueueItem> items) {
    return impl_->enqueue({.id = 0,
                           .command = Command::AppendQueue,
                           .volume_percent = 0,
                           .repeat_mode = RepeatMode::Off,
                           .source = TrackSource::Catalog,
                           .position_micros = 0,
                           .catalog_id = 0,
                           .queue_items = std::move(items),
                           .queue_index = 0,
                           .play_if_paused = false});
}
RequestId DaemonLink::play_next(std::vector<QueueItem> items) {
    Request request;
    request.command = Command::PlayNext;
    request.queue_items = std::move(items);
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::remove_from_queue(std::size_t index, std::uint32_t revision) {
    Request request;
    request.command = Command::RemoveFromQueue;
    request.queue_index = index;
    request.queue_revision = revision;
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::clear_queue() {
    Request request;
    request.command = Command::ClearQueue;
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::move_in_queue(std::size_t from, std::size_t to, std::uint32_t revision) {
    Request request;
    request.command = Command::MoveInQueue;
    request.queue_index = from;
    request.queue_to = to;
    request.queue_revision = revision;
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::play_from_queue(std::size_t index, std::uint32_t revision) {
    Request request;
    request.command = Command::PlayFromQueue;
    request.queue_index = index;
    request.queue_revision = revision;
    request.play_if_paused = true;
    return impl_->enqueue(std::move(request));
}
RequestId DaemonLink::sign_in() { return ask(Command::SignIn, 0); }
RequestId DaemonLink::sign_out() {
    ++sign_outs_;
    return ask(Command::SignOut, 0);
}
RequestId DaemonLink::check_sign_in() { return ask(Command::CheckSignIn, 0); }
RequestId DaemonLink::quit() { return ask(Command::Quit, 0); }
RequestId DaemonLink::window_closing() { return ask(Command::WindowClosing, 0); }
RequestId DaemonLink::seek(std::uint64_t position_micros) {
    // More than SeekBody takes would only come back as BadRequest.
    return ask(Command::Seek, 0, TrackSource::Tone,
               std::min(position_micros, common::kMaxSeekMicros));
}

} // namespace am::client
