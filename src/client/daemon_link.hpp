#pragma once

// am-ui's connection to the daemon (issue #36, design doc section 3.1).
//
// DaemonLink runs its own thread with its own Reactor and IpcChannel, the same
// pieces amctl uses, but it keeps going instead of exiting after one command:
//
//   auto link = DaemonLink::start({}, [] { /* SDL_PushEvent(wake) */ });
//   link->pause();                        // returns at once, never blocks
//   DaemonState s = link->state();        // once per frame: a copy
//
// The window thread never touches the socket, so it can't freeze waiting on
// the daemon. The two threads share two things, both behind one mutex:
//
//   - commands, window -> connection: play() and friends push one onto a
//     queue and wake the reactor (Reactor::wake() is safe from any thread).
//   - state, connection -> window: a DaemonState. After every change the
//     connection thread calls the wake callback, so a pause from the media
//     keys shows up at once, even while the window sleeps waiting for events.
//     A RaiseWindowEvent (the player clicked in the media widget) arrives
//     the same way, as DaemonState::raise_count going up, and so does where
//     the Apple ID sign-in stands (an AuthStatusEvent, DaemonState::auth)
//     and, after this window asked to sign in, the address of the sign-in
//     page (a SignInPageEvent, DaemonState::sign_in_page_count).
//
// A mutex is fine here: the "no locks" rule is for the audio callback, and
// neither thread is that. The lock is held only to copy a small struct.
//
// The daemon not being there is normal, not an error. The link reports
// NotRunning and tries again every retry_interval, forever. It also drops the
// connection, and starts over, when:
//
//   - the daemon hangs up (it quit or crashed),
//   - the daemon sends a frame that fails validate_frame(), or a body that
//     doesn't decode (status Failed, error bad_message). Never trust what
//     arrives, the same rule the daemon follows for its clients,
//   - the daemon doesn't answer the hello or a command within reply_timeout
//     (status Failed, error timed_out), which means it's stuck. A command
//     sent soon after connecting is given longer (first_reply_timeout): the
//     daemon starts the hidden browser then and answers nothing until it's
//     up (#530). Nothing is ever sent twice.

#include "client/ui_state.hpp"
#include "ipc_channel.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::client {

struct DaemonLinkOptions {
    // The endpoint to connect to. Tests start a daemon with --name and pass
    // the same name here.
    std::string name{pal::kDaemonEndpoint};
    std::chrono::milliseconds retry_interval{1000};
    std::chrono::milliseconds reply_timeout{2000};
    // A command sent after the HelloAck isn't given up on before this long
    // has passed since the HelloAck. After that, reply_timeout alone.
    std::chrono::milliseconds first_reply_timeout{10000};
    // How long a station's songs may take. The daemon gives up after 60 seconds and says so, so
    // this only ends the wait for one that never does.
    std::chrono::milliseconds station_timeout{75000};
};

class DaemonLink {
  public:
    // Called on the connection thread after the state changed. Keep it short
    // and don't call back into the link from it; posting an event to the
    // window's own loop is the idea.
    using WakeCallback = std::function<void()>;

    // Starts the connection thread. It connects right away and keeps trying
    // until the daemon is there. Fails only if the reactor can't be created.
    [[nodiscard]] static std::expected<std::unique_ptr<DaemonLink>, std::error_code>
    start(DaemonLinkOptions options, WakeCallback on_change);

    // Stops the thread and closes the connection. The daemon carries on.
    ~DaemonLink();

    DaemonLink(const DaemonLink&) = delete;
    DaemonLink& operator=(const DaemonLink&) = delete;

    // A copy of what the connection thread knows right now.
    [[nodiscard]] DaemonState state() const;

    // Commands. Each returns at once with the id its answer will carry in
    // DaemonState::last_result. Not connected means a NotConnected result
    // straight away, never a command saved up for later: a pause pressed while
    // the daemon was down shouldn't suddenly happen a minute after it's back.
    RequestId play();
    RequestId pause();
    RequestId stop();
    RequestId toggle();
    // The next item in the play queue, and the item before (or this one from
    // the start, once it's more than 3 s in or when it's the first). Next on
    // the last item stops playback and answers Ok. The daemon answers Failed
    // on an empty queue, and like load_song when the item it goes to needs
    // the browser: NotSupported without one, Failed if it won't start.
    RequestId next();
    RequestId previous();
    RequestId set_volume(std::uint8_t percent); // 0 to 100; more gets BadRequest
    // The volume to ask for to mute at `volume`, or, at 0, to go back to the one
    // from before (#612). Only this window knows that one, so after a restart, or
    // once the volume was turned down to 0 instead, it's a quiet one. For the window's thread, like
    // sign_outs() below; here because both views share the link.
    [[nodiscard]] std::uint8_t mute_or_unmute(std::uint8_t volume) {
        if (volume == 0) {
            return before_mute_;
        }
        before_mute_ = volume;
        return 0;
    }
    // What the play queue does at its end (#318): Off, All or One. Ok once the
    // daemon has it; DaemonState::repeat_mode follows. A daemon from before
    // repeat answers NotSupported.
    RequestId set_repeat_mode(common::RepeatMode mode);
    // Shuffles what comes after the item playing, or goes back to the original
    // order (#468). Ok once the daemon has it; DaemonState::shuffle follows.
    RequestId set_shuffle(bool on);
    // Whether the daemon adds similar songs before the queue runs out (#469). Ok once the daemon
    // has it; DaemonState::autoplay follows. Not while that's Unsupported: a daemon from before it
    // drops the connection.
    RequestId set_autoplay(bool on);
    // Plays an Apple Music station, "ra.1441164595" (#484). Ok once the daemon is asking for its
    // songs; DaemonState::station_result says how that ended: Ok once it plays, or once something
    // pressed later called it off. Until then the queue stays. Not while DaemonState::autoplay is
    // Unsupported, as for set_autoplay().
    RequestId play_station(std::string_view station_id);
    // Sets all of the equalizer (#422). Ok once the daemon has it;
    // DaemonState::equalizer follows. Only when has_equalizer: a daemon from
    // before it drops the connection.
    RequestId set_equalizer(const common::EqualizerBody& wanted);
    // Switches to the tone. Ok once the switch has started; DaemonState's
    // track_* fields change when it's done.
    RequestId load_track(common::TrackSource source);
    // The same for an Apple Music song (TrackSource::Catalog), by its catalog
    // id: the request `amctl load song ID` makes. A daemon built without a
    // web view answers NotSupported; one built with it answers Failed if it
    // won't start, and Ok otherwise. A song the player page can't play shows up
    // after the Ok, and stops playback. Catalog id 0 isn't a song, and gets
    // BadRequest.
    RequestId load_song(std::uint64_t catalog_id);
    // Replaces the daemon's play queue with `items` (1 to kMaxQueueItems) and
    // starts at `start_index` (QueueReplaceReq, #258). An empty list, one past
    // kMaxQueueItems, an out-of-range start_index, or an invalid item gets
    // BadRequest locally without dropping the connection. When `play_if_paused`
    // is true and the daemon answers Ok while not already Playing/Buffering,
    // the connection thread follows up with PlayReq automatically (surviving
    // view switches and volume adjustments without unpausing on failure).
    RequestId replace_queue(std::vector<common::QueueItem> items, std::size_t start_index = 0,
                            bool play_if_paused = false);
    // Adds `items` (1 to kMaxQueueItems) at the end of the daemon's queue
    // (QueueAppendReq, #466). What plays goes on; an empty queue starts with
    // the first of them. Failed when the queue would grow past kMaxQueueItems,
    // and, on an empty queue, when the first can't be started.
    RequestId append_queue(std::vector<common::QueueItem> items);
    // The same, but right after the item playing (QueuePlayNextReq, #466).
    RequestId play_next(std::vector<common::QueueItem> items);
    // Change or play one item of the queue, by its position in the list
    // (DaemonState::queue_list) whose revision is `revision` (#466). Failed,
    // with nothing changed, when the queue has changed since. Removing the item
    // that plays goes on to the next one; moving it leaves it playing.
    RequestId remove_from_queue(std::size_t index, std::uint32_t revision);
    RequestId move_in_queue(std::size_t from, std::size_t to, std::uint32_t revision);
    // Takes out every item but the one playing, which goes on (#677). A daemon from before autoplay
    // (AutoplayState::Unsupported) drops the connection.
    RequestId clear_queue();
    // Plays it, like next(): the queue and its order stay as they are. When the
    // daemon answers Ok while not playing, the link asks it to play, as for
    // replace_queue() with `play_if_paused`.
    RequestId play_from_queue(std::size_t index, std::uint32_t revision);
    // Jumps to `position_micros` from the start of what plays. Ok once the
    // seek has started; the new position arrives in DaemonState (and the
    // telemetry page) when it's done. NotSupported when what plays has no
    // length (the tone). Past the end, the daemon stops at the end.
    RequestId seek(std::uint64_t position_micros);
    // The Apple ID sign-in (#127). Ok once it has started; DaemonState::auth
    // changes when it's done. A daemon built without a web view
    // answers NotSupported: it can't serve the sign-in page.
    RequestId sign_in();
    RequestId sign_out();
    // How many times sign_out() was called. For the window's thread, which
    // makes the calls.
    [[nodiscard]] std::uint64_t sign_outs() const { return sign_outs_; }
    // Asks where sign-in stands. When the keyring wouldn't hand the sign-in
    // over (Unavailable with VaultRefused), the daemon reads it again:
    // DaemonState::auth goes to Checking, then to what it found.
    RequestId check_sign_in();
    // Ends the daemon. DaemonState::daemon_quits says when it's on its way.
    RequestId quit();
    // The user closed this window. The daemon decides whether to quit with it.
    RequestId window_closing();

  private:
    std::uint64_t sign_outs_ = 0;
    static constexpr std::uint8_t kQuietVolume = 25;
    std::uint8_t before_mute_ = kQuietVolume;
    struct Impl;
    explicit DaemonLink(std::unique_ptr<Impl> impl);
    RequestId ask(Command command, std::uint8_t volume_percent,
                  common::TrackSource source = common::TrackSource::Tone,
                  std::uint64_t position_micros = 0, std::uint64_t catalog_id = 0);
    std::unique_ptr<Impl> impl_;
};

} // namespace am::client
