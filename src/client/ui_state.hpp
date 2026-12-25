#pragma once

// What am-ui knows about the daemon (issue #36, design doc section 3).
//
// Two kinds of information reach the window, by two roads:
//
//   DaemonState         the connection thread (daemon_link.hpp) keeps it up to
//                       date from IPC messages: connected or not, playing or
//                       paused, the volume, the answer to the last command.
//                       The window copies it with DaemonLink::state().
//
//   TelemetryReader     reads the telemetry page in shared memory once per
//                       frame: position, buffer fill, drift, later the
//                       spectrum. Only the newest value matters there.
//
// The rule from the design doc: if missing it would be a bug, it's a message.
// If only the newest value matters, it goes in the page.
//
// Nothing here draws anything, so tests can use all of it without a window.

#include "common/ipc_messages.hpp"
#include "common/telemetry_shm.hpp"
#include "shm_mapping.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <system_error>

namespace am::client {

// Where the connection to the daemon stands.
enum class LinkStatus : std::uint8_t {
    NotRunning, // nothing is listening: scratterd isn't running (yet). Retrying.
    Connecting, // connected, waiting for the daemon's HelloAck
    Connected,  // said hello; commands go through and the state is live
    Failed,     // something else went wrong; DaemonState::error says what. Retrying.
};

// The commands the window can send. Toggle is play/pause, decided on the
// connection thread from the newest state, like the play/pause media key.
// LoadTrack switches sources (the tone, a test film or an Apple Music
// song), ReplaceQueue loads a playlist or album into the play queue (#258),
// and Seek jumps to a point in it. SignIn, SignOut and CheckSignIn are about
// the Apple ID (#127); CheckSignIn is the Query that reads a keyring that
// wouldn't open again. Next and Previous move through the play queue (#290);
// the daemon's Previous starts the item over instead once it's past 3 s.
// GetQueue is the link's own QueueGetReq (#359), never the window's: its
// answer doesn't show in DaemonState::last_result, the list does in
// DaemonState::queue_list.
enum class Command : std::uint8_t {
    Play,
    Pause,
    Stop,
    Toggle,
    SetVolume,
    LoadTrack,
    ReplaceQueue,
    AppendQueue,
    PlayNext,
    RemoveFromQueue,
    MoveInQueue,
    PlayFromQueue,
    Seek,
    SignIn,
    SignOut,
    CheckSignIn,
    Next,
    Previous,
    SetRepeatMode,
    SetShuffle,
    SetEqualizer,
    GetQueue,
};

// How a command ended. The first four are the daemon's own answer
// (CommandStatus); the rest are about the connection.
enum class CommandOutcome : std::uint8_t {
    Ok,             // CommandAck
    BadRequest,     // CommandNak: the daemon couldn't read the request
    NotSupported,   // CommandNak: the daemon can't do that yet
    Failed,         // CommandNak: the daemon tried and it went wrong
    NotConnected,   // never sent, there was no daemon to send it to
    ConnectionLost, // sent, but the connection dropped before the answer came
    TimedOut,       // sent, and no answer within the reply timeout
};

// Each command gets an id when it's asked for. It's also the seq_id the
// request goes out with, so it matches the daemon's answer.
using RequestId = std::uint64_t;

struct CommandResult {
    RequestId id = 0;
    Command command = Command::Play;
    CommandOutcome outcome = CommandOutcome::Ok;

    bool operator==(const CommandResult&) const = default;
};

// A copy of everything the connection thread knows. Plain data, cheap to copy.
struct DaemonState {
    LinkStatus status = LinkStatus::NotRunning;
    std::error_code error; // set while status is Failed, otherwise empty
    // True once the link has tried to connect. Until then NotRunning only
    // means it hasn't looked yet.
    bool looked = false;

    // Goes up by one at every HelloAck, so the window can tell "the daemon
    // came back" (a new page to map) from "still the same connection".
    std::uint64_t connection_count = 0;
    std::string daemon_name; // from the HelloAck

    // From the newest PlaybackStateEvent. Kept after the daemon goes away, so
    // the window can show the last state greyed out. has_playback is false
    // until the first event of the current connection arrives (a new HelloAck
    // clears it), so the window can wait for real numbers instead of showing
    // "stopped, volume 0" for a frame.
    bool has_playback = false;
    // When this connection's first PlaybackStateEvent arrived, on the
    // connection thread's clock: the hello answered and the daemon's state in.
    // am-ui --print-startup-time reports it (#89).
    std::chrono::steady_clock::time_point state_arrived_at{};
    common::PlaybackState playback = common::PlaybackState::Stopped;
    std::uint8_t volume_percent = 0;
    // From the same event; Off from a daemon that does not know repeat yet (#318).
    common::RepeatMode repeat_mode = common::RepeatMode::Off;
    // From the same event: whether the queue is shuffled (#468).
    bool shuffle = false;
    std::uint64_t position_micros = 0; // where playback was when the event was sent

    // From the newest TrackChangedEvent: what plays. has_track works like
    // has_playback: false until this connection's first event.
    bool has_track = false;
    common::TrackSource track_source = common::TrackSource::None;
    std::string track_title;
    std::string track_artist; // any of these three can be empty
    std::string track_album;
    std::string track_artwork_url;           // https:// link to the cover art
    std::uint64_t track_duration_micros = 0; // 0 when it has no end or isn't known
    std::uint64_t track_catalog_id = 0;      // for TrackSource::Catalog, else 0
    // Which item of the play queue plays (#359), or kNoQueueIndex when nothing
    // is loaded or a replace is still switching. It counts in the queue at
    // queue_revision, so check it against that list's length.
    std::uint32_t track_queue_index = common::kNoQueueIndex;
    // The queue_revision that was newest when that index arrived. A list of
    // another revision is not the queue the index counts in.
    std::uint32_t track_queue_revision = 0;

    // From the newest QueueChangedEvent: the daemon's monotonic queue revision
    // (wraps at 2^32). has_queue is false until this connection's first
    // QueueChangedEvent arrives.
    bool has_queue = false;
    std::uint32_t queue_revision = 0;
    // From the newest QueueListEvent: the items, the index playing when it
    // was sent, and its revision (#359). The connection thread asks for it
    // whenever queue_revision moves past it (client/queue_fetch.hpp), so it
    // can be a revision behind for a moment. Null until this connection's
    // first list. Shared and never changed once made, so copying the state
    // each frame doesn't copy up to 64 KiB of items, and comparing two states
    // compares the pointer.
    std::shared_ptr<const common::QueueList> queue_list;

    // From the newest EqualizerEvent (#422). has_equalizer works like
    // has_playback, and stays false with a daemon that has no equalizer.
    bool has_equalizer = false;
    common::EqualizerBody equalizer{};

    // From the newest AuthStatusEvent: whether an Apple ID is signed in, so
    // songs play in full (#127). has_auth works like has_playback.
    bool has_auth = false;
    common::AuthState auth = common::AuthState::Checking;
    // Why the last sign-in, sign-out or keyring read didn't do what was
    // asked (a sign-out the keyring refused leaves `auth` at SignedIn), or
    // None. It stays until the next attempt.
    common::AuthProblem auth_problem = common::AuthProblem::None;

    // The newest answer to a command, for "couldn't pause: ..." under the
    // controls. Empty until the first command finishes. Only the newest is
    // kept: when several finish together, the earlier ones are overwritten,
    // so don't count on seeing every id here.
    std::optional<CommandResult> last_result;

    // Goes up by one at every RaiseWindowEvent: the desktop asked to see the
    // player (clicked it in the media widget). The window compares it with
    // the last value it saw and comes to the front when it went up. A count,
    // not a flag, so two clicks between frames aren't lost and nothing has
    // to reset it.
    std::uint64_t raise_count = 0;

    // From the newest SignInPageEvent: where the Apple ID sign-in page is,
    // sent to this window alone after it asked to sign in. The window opens
    // it in the browser when sign_in_page_count goes up, a count for the
    // same reason as raise_count. The address works once, for this user only
    // (spec 3.3.3), so it isn't shown or logged.
    std::string sign_in_page_url;
    std::uint64_t sign_in_page_count = 0;

    // The connection thread only wakes the window when something changed.
    bool operator==(const DaemonState&) const = default;
};

// Reads the telemetry page, once per frame, from the window's thread.
//
// The page belongs to one run of the daemon. When the daemon quits, its page
// goes away; a restarted daemon makes a new one under the same name. So the
// reader maps the page after each HelloAck (a new connection_count) and drops
// it as soon as the connection is gone. Without that, the window would be
// reading a dead daemon's last numbers forever.
//
// One try_read() per update(), never a retry loop: a daemon that died in the
// middle of a write leaves the page looking busy forever (spec 3.2.2). When a
// read fails, the last good snapshot stays.
class TelemetryReader {
  public:
    // `daemon_name` is the endpoint name (kDaemonEndpoint unless the daemon
    // runs with --name); the page is called <daemon_name>_telemetry_v2.
    explicit TelemetryReader(std::string daemon_name);

    // Call once per frame with this frame's copy of the daemon state. Returns
    // the newest good snapshot, or the last one if this read didn't work.
    const common::TelemetrySnapshot& update(const DaemonState& state);

    // The snapshot update() returned last time.
    [[nodiscard]] const common::TelemetrySnapshot& snapshot() const { return last_; }

    // True while the page is mapped and a read worked within the last second.
    // The window greys the numbers out otherwise.
    [[nodiscard]] bool fresh() const;

    [[nodiscard]] bool mapped() const { return mapping_.size() != 0; }

    // How long the newest successful mapping of the page took, or nothing
    // before the first. For am-ui --print-startup-time (#89).
    [[nodiscard]] std::optional<std::chrono::steady_clock::duration> open_took() const {
        return open_took_;
    }

  private:
    using Clock = std::chrono::steady_clock;

    std::string shm_name_;
    pal::ShmMapping mapping_;
    std::uint64_t mapped_for_ = 0; // the connection_count the mapping belongs to
    std::optional<Clock::time_point> open_failed_at_;
    std::optional<Clock::time_point> last_good_at_;
    std::optional<Clock::duration> open_took_;
    common::TelemetrySnapshot last_{};
};

} // namespace am::client
