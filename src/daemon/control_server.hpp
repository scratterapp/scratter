#pragma once

// The daemon's side of the control IPC: accepts clients (am-ui, amctl, the
// tests), answers their requests, and tells all of them when the play state,
// volume, repeat mode or shuffle changes. It also tells the windows among them
// to come to the front when the desktop asks (raise_windows()).
//
//   Client sends          Daemon answers
//   HelloReq              HelloAck with its name, then a PlaybackStateEvent, a
//                         TrackChangedEvent, a QueueChangedEvent (the queue's
//                         length and revision, not its items) and an
//                         AuthStatusEvent
//   Ping                  Pong with the Ping's seq_id
//   PlayReq/PauseReq/     CommandAck, then a PlaybackStateEvent to every
//   StopReq/SetVolumeReq/ client (this one too) if something changed; the
//   SetRepeatModeReq      repeat mode can be set with nothing loaded too
//   LoadTrackReq          CommandAck once the switch has started, then a
//                         QueueChangedEvent (the queue is now this one item),
//                         and a TrackChangedEvent to every client once the new
//                         source is in place (main's broadcast_track()); a
//                         CommandNak if the daemon can't play that source
//   QueueReplaceReq       the same, for the item at the list's current_index
//   QueueAppendReq        CommandAck and a QueueChangedEvent to every client;
//                         a CommandNak with Failed if the queue would grow past
//                         kMaxQueueItems
//   QueuePlayNextReq      the same
//   QueueRemoveReq/       CommandAck, then a QueueChangedEvent to every client
//   QueueMoveReq          if the queue changed; a CommandNak with Failed if it
//                         had changed since the client's revision. Removing
//                         what plays switches, as NextTrackReq does, or stops
//   QueuePlayItemReq      as NextTrackReq, but to the item it names; refused as
//                         the two above
//   QueueShuffleReq       CommandAck, then if that changed it a
//                         PlaybackStateEvent and a QueueChangedEvent to every
//                         client
//   NextTrackReq/         CommandAck once the switch to the next item (or the
//   PreviousTrackReq      one before) has started, then a TrackChangedEvent as
//                         for LoadTrackReq; a Previous that restarts what plays
//                         is a seek to 0 instead. Next on the last item stops,
//                         as StopReq does (#290). Both are a CommandNak with
//                         Failed while nothing is loaded
//   QueueGetReq           CommandAck, then a QueueListEvent with the whole
//                         queue, to this client only
//   SeekReq               CommandAck once the seek has started, and a
//                         PlaybackStateEvent with the new position to every
//                         client once it's done; a CommandNak with
//                         NotSupported if what plays has no length (the tone)
//   AuthEscalationReq     Query: CommandAck, then an AuthStatusEvent. SignOut:
//                         CommandAck once it's started, and an AuthStatusEvent
//                         to every client when it's done (main's
//                         broadcast_auth()), with a problem if the keyring
//                         refused. SignIn: the same once it has opened
//                         Apple's sign-in, and CommandNak / NotSupported from
//                         a daemon built without CEF (#127); the asker alone
//                         then gets a SignInPageEvent once the page is ready
//                         (main's send_sign_in_page()). The answers in each
//                         state are in ipc_messages.hpp.
//   a bad body            CommandNak with BadRequest
//   any other request     CommandNak with NotSupported
//   a broken frame        nothing; the client is disconnected
//
// RaiseWindowEvent and SignInPageEvent aren't answers or broadcasts. main()
// calls raise_windows() when the desktop asks to see the player, and it goes
// only to clients that said hello as a window; send_sign_in_page() sends
// the sign-in page's address only to the client that asked to sign in.
//
// When a request changes the play state, volume, repeat mode or shuffle, the
// server calls `on_change` before it sends the CommandAck. main() uses it to
// republish the telemetry page, so a client that reads the page as soon as its
// ack arrives (`amctl pause` then `amctl status`) already sees the new state.
//
// Everything runs on the reactor thread. Requests are handled in the order
// they arrive, one at a time, so there's nothing to lock.
//
// A client that stops reading its messages is disconnected rather than
// queued for: the socket holds hundreds of these small frames, so a full one
// means the client is stuck.

#include "common/ipc_messages.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "ipc_channel.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::daemon {

// The play queue as the server sends it: the item that plays (or that a
// switch under way is going to), and all of them.
struct QueueView {
    std::size_t current_index = 0;
    std::span<const common::QueueItem> items;
    std::uint32_t revision = 0;
};

// What the server asks main() about tracks: loading one, the play queue
// (#129), and what plays now. Every hook that returns a CommandStatus changes
// nothing unless it returns Ok.
struct TrackHooks {
    // PlayReq, PauseReq and StopReq: the play state what plays should be in,
    // or a switch or a seek under way should end in (Playback::set_state()).
    // True if that's a change, which the server then publishes.
    std::function<bool(common::PlaybackState)> set_state;
    // The play state every PlaybackStateEvent shows: the one set_state()
    // changes, not the audio path's, which a switch or a seek holds at
    // Stopped or Paused until it's done (Playback::state()).
    std::function<common::PlaybackState()> state;
    // LoadTrackReq: the source, and for a song its catalog id. Ok means the
    // switch has started; NotSupported or Failed means nothing changed.
    std::function<common::CommandStatus(const common::LoadTrackBody&)> load;
    // What plays now, for the TrackChangedEvent after each HelloAck.
    std::function<common::TrackChangedBody()> current;
    // SeekReq. Ok means the seek has started; NotSupported means what plays
    // can't seek.
    std::function<common::CommandStatus(std::chrono::microseconds)> seek;
    // QueueReplaceReq: a new queue, and a switch to its current item, as for
    // `load`.
    std::function<common::CommandStatus(const common::QueueList&)> replace;
    // QueueAppendReq. Failed if the queue would grow too long.
    std::function<common::CommandStatus(std::span<const common::QueueItem>)> append;
    // QueuePlayNextReq, QueueRemoveReq, QueueMoveReq and QueuePlayItemReq
    // (Playback::play_next(), remove(), move_item() and play_from_queue()).
    // `remove` can change the play state too: removing the last item stops.
    std::function<common::CommandStatus(std::span<const common::QueueItem>)> play_next;
    std::function<common::CommandStatus(const common::QueueRemoveBody&)> remove;
    std::function<common::CommandStatus(const common::QueueMoveBody&)> move;
    std::function<common::CommandStatus(const common::QueuePlayItemBody&)> play_item;
    // NextTrackReq (Playback::press_next()): the status, whether it was the
    // last item and so a Stop, and whether that Stop changed the play state,
    // which the server then publishes like a StopReq's. An asker whose Stop
    // changed nothing still gets the state, as it would after a switch.
    struct NextAnswer {
        common::CommandStatus status = common::CommandStatus::Ok;
        bool at_end = false;
        bool stopped = false;
    };
    std::function<NextAnswer()> next;
    // PreviousTrackReq.
    std::function<common::CommandStatus()> previous;
    // SetRepeatModeReq (Playback::set_repeat()): true if the mode changed,
    // which the server then publishes like a volume change.
    std::function<bool(common::RepeatMode)> set_repeat;
    // The repeat mode, for every PlaybackStateEvent.
    std::function<common::RepeatMode()> repeat;
    // QueueShuffleReq (Playback::set_shuffle()), and shuffle, the same way.
    std::function<bool(bool)> set_shuffle;
    std::function<bool()> shuffled;
    // The queue, for the QueueChangedEvent after each HelloAck and change,
    // and the QueueListEvent a QueueGetReq asks for.
    std::function<QueueView()> queue;
};

// main()'s answer to an AuthEscalationReq.
struct AuthAnswer {
    common::CommandStatus status = common::CommandStatus::Ok;
    // With Ok: true when nothing was started (a Query, a SignIn while signed
    // in already, a SignOut while nobody is), so the asker gets the state
    // right after the ack. False when something has started and every client
    // hears once it's done (broadcast_auth()). Only main() knows which, so
    // the server doesn't guess from the action or the state.
    bool answer_now = false;
};

// Which client sent a request, for an answer that comes later
// (send_sign_in_page()). Never 0, and never used again while the daemon runs.
using ClientId = std::uint64_t;

// What the server asks main() about the Apple ID sign-in (user_token.hpp).
struct AuthHooks {
    // AuthEscalationReq, from `asker`. For SignIn and SignOut, Ok means it
    // has started or there was nothing to do (answer_now says which); for
    // Query it's always Ok and answer_now.
    std::function<AuthAnswer(common::AuthAction, ClientId asker)> request;
    // Where sign-in stands, and the last problem, for each AuthStatusEvent.
    std::function<common::AuthStatusBody()> current;
};

class ControlServer {
  public:
    // Takes over a listener that's already open. main() opens it first,
    // because a listener that fails with address_in_use is how the daemon
    // finds out another copy is already running.
    ControlServer(pal::IpcListener listener, audio::AudioPath& audio,
                  std::function<void()> on_change, TrackHooks tracks, AuthHooks auth);

    // Its callbacks point back at this object, so it can't be copied or moved.
    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;
    ~ControlServer() = default;

    // Sends every client a PlaybackStateEvent with the current state, volume,
    // repeat mode and shuffle. The server does this itself after its own commands;
    // main() calls it when something else (a media key) changed them.
    void broadcast_state();

    // Sends every client a TrackChangedEvent with what plays now. main()
    // calls it when a switch is done.
    void broadcast_track();

    // The queue changed: every client gets a QueueChangedEvent with its
    // length and its revision (PlayQueue::revision()). The server
    // does this itself after the requests that change it. The items only go
    // to a client that asks (QueueGetReq): a whole queue is up to 64 KiB, and
    // sending that to every client on every change could fill a slow one's
    // socket or pipe, which send() treats as a stuck client.
    void broadcast_queue();

    // Sends every client an AuthStatusEvent with where sign-in stands.
    // main() calls it when a vault call is done.
    void broadcast_auth();

    // How the equalizer is set (#422). Setting it is heard at once, and tells
    // no one: main() does it before any client connects, with last time's.
    void set_equalizer(const common::EqualizerBody& wanted);
    [[nodiscard]] const common::EqualizerBody& equalizer() const { return equalizer_; }

    // Sends a RaiseWindowEvent to every connected window (a client whose
    // hello said common::kWindowPeerName), so it comes to the front. Returns
    // how many got it; 0 means no window is open, and main() starts one
    // instead. For MPRIS Raise, issue #41.
    int raise_windows();

    // Sends the client `asker` a SignInPageEvent with `url`, the sign-in
    // page's address. False if that client has gone, or `url` isn't one
    // SignInPageBody takes (nothing is sent then).
    bool send_sign_in_page(ClientId asker, std::string_view url);

    // How many windows (clients whose hello said common::kWindowPeerName)
    // are connected. main() only works out the spectrum while there's one.
    [[nodiscard]] int window_count() const;

  private:
    struct Client {
        pal::IpcChannel channel;
        ClientId id = 0;
        std::string name = "a client (no hello yet)";
        bool closed = false; // set on errors; removed once the current callback is done
    };

    void accept_clients();
    void read_from(Client& client);
    void handle(Client& client, const common::FrameHeader& header,
                std::span<const std::byte> payload);
    // Runs a request that edits the queue, answers it, and tells everyone
    // what it changed.
    void edit_queue(Client& client, const common::FrameHeader& request,
                    const std::function<common::CommandStatus()>& edit);

    void reply(Client& client, const common::FrameHeader& request, common::CommandStatus status);
    void send_state(Client& client);
    void send_track(Client& client);
    void send_queue_status(Client& client);
    void send_queue_list(Client& client);
    void send_auth(Client& client);
    void send_equalizer(Client& client);
    void send(Client& client, std::span<const std::byte> frame);
    void remove_closed_clients();

    // A header for the next frame this daemon sends.
    common::FrameHeader next_header(common::Opcode opcode);

    pal::IpcListener listener_;
    audio::AudioPath& audio_;
    common::EqualizerBody equalizer_{}; // what audio_ plays with; it can't be asked
    std::function<void()> on_change_;
    TrackHooks tracks_;
    AuthHooks auth_;
    // unique_ptr so each Client stays at one address: its readable callback
    // holds a pointer to it.
    std::vector<std::unique_ptr<Client>> clients_;
    std::vector<std::byte> receive_buffer_;
    std::uint64_t next_seq_id_ = 1;
    ClientId next_client_id_ = 1;
};

} // namespace am::daemon
