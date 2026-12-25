#pragma once

// What plays, and the changes on their way (#143): the source and the play
// queue, a switch to another item or a seek under way, and whether the song
// stopped by itself. run_daemon() (main_daemon.cpp) owns one and wires it to
// the event loop, the control server, CEF and the telemetry page through
// PlaybackHooks; this file has no CEF, no platform code and no I/O, so the
// tests drive it directly (tests/test_playback.cpp).
//
// A switch (LoadTrackReq, the queue's requests, Next, Previous) and a seek
// both wait for the old audio to fade out before they're done:
//
//   load() ... start a switch: stop the audio path, throw its audio away
//   tick() ... (every tick) once the audio path is quiet(), finish it: the new
//              source in place at 0, in the play state from before
//
// A play, pause or stop that arrives in between (set_state()) is what the new
// source starts in. A seek works the same way with a pause.
//
//   Playback playback(audio, sine, {.first = TrackSource::Tone}, hooks);
//   playback.load(item);   // CommandStatus::Ok, or why it can't
//   playback.tick();       // from the daemon's tick, finishes it once quiet
//
// The play state itself stays in AudioPath, which the sink's thread reads,
// but only Playback sets it: during a switch or a seek the audio path is held
// at Stopped or Paused, and state() is the one it's heading for (#174).

#include "common/ipc_messages.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/sine_generator.hpp"
#include "daemon/cef_host/page_events.hpp"
#include "daemon/play_queue.hpp"
#include "media_controls.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <random>
#include <span>

namespace am::daemon {

using common::CommandStatus;
using common::PlaybackState;
using common::TrackSource;

[[nodiscard]] constexpr bool is_film(TrackSource source) noexcept {
    return source == TrackSource::ClearFilm || source == TrackSource::WidevineFilm;
}

// Whether CEF's page plays `source` (a film or a song), rather than the
// daemon's tick (the tone) or nothing (None).
[[nodiscard]] constexpr bool uses_page(TrackSource source) noexcept {
    return source == TrackSource::Catalog || is_film(source);
}

[[nodiscard]] constexpr std::uint64_t frames_in(std::chrono::microseconds time,
                                                std::uint32_t sample_rate) noexcept {
    return static_cast<std::uint64_t>(time.count()) * sample_rate / 1'000'000;
}

// What the daemon does with something the player page said (judge()). A
// sign-in isn't about what plays, so it's never asked about one.
enum class PageVerdict : std::uint8_t {
    Ignore,    // old news, or nothing for playback to do
    TakeTrack, // the song's details: take_song(), then tell everyone
    PlayNext,  // the song is over: song_ended()
    Skip,      // the song can't play here: next_or_stop(), as Apple Music does
    Stop,      // nothing after it could play either: stop_song()
    // The page couldn't reach Apple for this load, and hasn't been reloaded for
    // it yet: retry_song() reloads the page and asks for the song once more.
    Retry,
};

// What Playback asks of the daemon. Each is called on the reactor thread,
// from inside one of Playback's own calls; any of them may be left empty in
// a test that doesn't need it.
struct PlaybackHooks {
    // Gets CEF ready to play `to`, a film or a song: Ok, NotSupported in a
    // daemon built without CEF, or Failed if CEF wouldn't start.
    std::function<CommandStatus(TrackSource to)> prepare_page;
    // At the start of a switch: what the page said about the old source and
    // the daemon hasn't read yet is old news.
    std::function<void()> drop_page_events;
    // At the end of a switch to a film or a song: the browser goes to that
    // page (the player page, or the film's), if it isn't there.
    std::function<void(TrackSource to)> show_page;
    // Asks the player page for a song, as amLoad() number `load` (song_load()).
    // `again` when it's the same song once more, after it stopped by itself
    // (after_state_change()).
    std::function<void(std::uint64_t catalog_id, std::uint64_t load, bool again)> request_song;
    // The song after the one playing changed (next_song_id()): an edit or
    // shuffle moved the queue under a song the page already has.
    std::function<void(std::uint64_t catalog_id)> next_song_changed;
    // A seek in a film or a song: the page jumps there.
    std::function<void(std::chrono::microseconds to)> seek_page;
    // The page follows the audio path's state, the media widget and the
    // clients Playback::state().
    std::function<void()> sync_outputs;
    // Runs the daemon's tick as soon as the request being answered is done,
    // so its ack goes out before what the switch or seek announces.
    std::function<void()> tick_soon;
    // A switch or a seek is done: tell everyone.
    std::function<void()> switched;
    std::function<void()> seeked;
    // The song stopped by itself (stop_song()): tell everyone.
    std::function<void()> stopped_itself;
    // Loads the player page again, as when its renderer went (#373): a page
    // MusicKit has wedged. The song asked for next runs once it's loaded.
    std::function<void()> reload_page;
    // The page has been silent for kPageSilence with a song asked for
    // (page_asked()). Only for the log: what Playback does about it follows.
    std::function<void()> page_silent;
    // The time, for settling Next and Previous presses. Without it nothing
    // settles (every switch loads its song at once), and tick()'s deadlines
    // (the end of a song, a silent page) use steady_clock::now(). A test sets
    // it to move time by hand.
    std::function<std::chrono::steady_clock::time_point()> now;
};

// How long a song may sit at its end, playing, before the daemon moves on
// without the page's am:ended (#179). am:ended lands within a few ticks of
// the position reaching the end; this is far past that.
inline constexpr std::chrono::seconds kEndOfSongGrace{3};

// How long the player page may say nothing at all while a song it was asked for
// hasn't loaded, before the daemon takes it as hung (#425). The page reports a
// stuck MusicKit call itself, after 15 seconds (player_page.hpp); this is for a
// page that can't. Its longest healthy silence is a cold start: 15 seconds for
// MusicKit JS to load, then MusicKit.configure().
inline constexpr std::chrono::seconds kPageSilence{30};

struct PlaybackSetup {
    TrackSource first = TrackSource::Tone;    // what's loaded when the daemon starts
    std::chrono::microseconds tone_length{0}; // 0: the tone has no end (--tone-length)
    // Whether a sink runs render(). Without one nothing fades out, so a
    // switch or a seek is done on the next tick.
    bool has_output = true;
    // What `first` starts in. The daemon starts Stopped unless it was asked
    // to play something (--tone, --test-film, --clear-film; #166).
    PlaybackState state = PlaybackState::Playing;
    std::uint64_t shuffle_seed = 0; // the daemon passes a random one
};

// Next and Previous pressed again within this long of the last press only
// move the queue; the song's load goes to the page once presses have settled
// (#373). A burst of loads wedges MusicKit.
inline constexpr std::chrono::milliseconds kSettleTime{300};

class Playback {
  public:
    // Sets the audio path's length and play state for `setup.first`, and
    // fills the ring with the tone if that's what plays, before the sink
    // starts.
    Playback(audio::AudioPath& audio, audio::SineGenerator& sine, const PlaybackSetup& setup,
             PlaybackHooks hooks);

    // What plays now. During a switch it's still the old source.
    [[nodiscard]] TrackSource source() const noexcept { return source_; }
    // The song, when source() is Catalog.
    [[nodiscard]] std::uint64_t song_id() const noexcept { return song_id_; }
    // The song after the queue's current item, which the player page gets
    // ready while this one plays (#329); 0 if the next item isn't a song, or
    // there is none.
    [[nodiscard]] std::uint64_t next_song_id() const noexcept;
    // The number of the last amLoad() asked for (request_song), from 1; 0
    // before the first. Every request gets a new one, the same song's too, so
    // what the page says about an earlier load can't touch this one (#139).
    [[nodiscard]] std::uint64_t song_load() const noexcept { return song_load_; }
    // How long what plays is; 0 for the tone without a length and for a song
    // before the page has said (a preview's is no more than 30 seconds).
    [[nodiscard]] std::chrono::microseconds length() const noexcept;
    [[nodiscard]] bool switching() const noexcept { return switching_.has_value(); }
    [[nodiscard]] bool seeking() const noexcept { return seeking_.has_value(); }
    // A song's load is held back until Next and Previous presses settle
    // (kSettleTime); tick() sends it, unless a sign-out drops it first.
    [[nodiscard]] bool settling() const noexcept { return settling_; }
    // What a switch under way is going to, or else what plays.
    [[nodiscard]] TrackSource heading_to() const noexcept {
        return switching_ ? switching_->to : source_;
    }
    [[nodiscard]] const PlayQueue& queue() const noexcept { return queue_; }
    // The play state what plays is in, or for a switch or a seek under way,
    // the one it ends in. The audio path's own is held at Stopped for a
    // switch and at Paused for a seek until it's done.
    [[nodiscard]] PlaybackState state() const noexcept;

    // For the TrackChangedEvent, and for the media widget.
    [[nodiscard]] common::TrackChangedBody current_track() const;
    [[nodiscard]] pal::TrackInfo media_track() const;

    // The control server's requests. Each changes nothing unless it says Ok.
    // replace() needs a valid queue list (common::is_valid_queue_list()), as
    // PlayQueue::replace() does; the control server checks it.
    [[nodiscard]] CommandStatus load(const common::LoadTrackBody& item); // queue of one
    [[nodiscard]] CommandStatus replace(const common::QueueList& list);
    [[nodiscard]] CommandStatus append(std::span<const common::QueueItem> items);
    // Editing the queue (#466). `revision` is the one the client saw: Failed if
    // the queue has changed since, BadRequest for an index past the end.
    [[nodiscard]] CommandStatus play_next(std::span<const common::QueueItem> items);
    // Removing the item that plays goes to the next one as press_next() does,
    // or stops on the new last item. Removing the only one leaves nothing
    // loaded (TrackSource::None), as at start.
    [[nodiscard]] CommandStatus remove(std::size_t index, std::uint32_t revision);
    [[nodiscard]] CommandStatus move_item(std::size_t from, std::size_t to, std::uint32_t revision);
    // Plays that item with the queue as it is, as press_next() does the next one.
    [[nodiscard]] CommandStatus play_from_queue(std::size_t index, std::uint32_t revision);
    // Shuffle (#468), the daemon's like the repeat mode. True if that changed it.
    [[nodiscard]] bool shuffled() const noexcept { return queue_.shuffled(); }
    [[nodiscard]] bool set_shuffle(bool on);
    [[nodiscard]] CommandStatus next();
    [[nodiscard]] CommandStatus previous();
    // Next pressed, by a client's NextTrackReq or the media keys (#290): the
    // next item, or on the last item a Stop, as Apple Music, Spotify and
    // MPRIS do, keeping the queue. With repeat All or One the last item goes to
    // the first instead (#318): pressing Next means you want a song. Failed, as next(), with
    // nothing loaded. Both paths use this, so they can't drift.
    struct NextPress {
        CommandStatus status = CommandStatus::Ok; // next()'s, or Ok for the Stop
        bool at_end = false;                      // it was the last item, so a Stop
        bool stopped = false; // the Stop changed state(); the daemon publishes it
    };
    [[nodiscard]] NextPress press_next();
    // Previous pressed, by a client or the media keys: previous(), settled
    // like press_next().
    [[nodiscard]] CommandStatus press_previous();
    [[nodiscard]] CommandStatus seek(std::chrono::microseconds to);

    // A play, pause or stop from a client or a media key: what plays is in
    // `wanted` now, or a switch or a seek under way ends in it. True if that
    // changed state(); the daemon then publishes it. Does nothing (false) while
    // nothing is loaded (TrackSource::None with no switch under way).
    [[nodiscard]] bool set_state(PlaybackState wanted) noexcept;
    // After a play, pause, stop or volume change, before it's published.
    // Play after a song stopped by itself asks the page for it again, from
    // 0, and drops a seek under way (#192). It doesn't tick: the
    // daemon's timer does, after the request's ack (#191, #207).
    void after_state_change();
    // From every tick: finishes a switch or a seek once the audio is quiet.
    // Also the safety net for a song whose am:ended never comes (#179): one
    // that has sat at its end, playing, for kEndOfSongGrace moves on as
    // song_ended() does. A pause, seek, switch or stop in between starts the
    // wait over, and an am:ended inside it does the job first.
    // And for a page that has hung (kPageSilence, #425): it's reloaded as for
    // PageVerdict::Retry, and the second time for one song, the song stops.
    void tick();

    // The page has been sent the song request_song asked for. Not the same
    // moment: the first song waits for the developer token, and a locked
    // keyring for its password. A page that was asked before and still hasn't
    // answered keeps its first time, so skipping on doesn't start the wait over.
    void page_asked();
    // The page said something, whatever it was: it hasn't hung.
    void page_heard();

    // The song can't play on (the token is missing or refused, or the page
    // can't play it): stop, as if by itself. A seek under way is dropped.
    void stop_song();
    // judge() said Retry: the page is loaded again and the song asked for
    // once more, under a new load number, and seeked to where the audio is (#382). Once per song: a
    // second network error for it stops, so a real outage can't loop.
    void retry_song();
    // The song is over, or can't play: the next item plays in the same
    // state, or after the last one the daemon stops and keeps the queue.
    void next_or_stop();
    // The song ended by itself (am:ended): as next_or_stop(), except that
    // repeat One plays it again, and repeat All plays the first item after
    // the last (#318). A song that can't play (PageVerdict::Skip) goes to
    // next_or_stop() instead, so a queue nothing in can play doesn't go round
    // for ever.
    void song_ended();

    // The repeat mode (#318): Off, as at start, All or One. It's the
    // daemon's, not the queue's, so replacing or loading the queue keeps it.
    // main_daemon.cpp keeps it across restarts (settings.hpp). True if that changed it.
    [[nodiscard]] common::RepeatMode repeat() const noexcept { return repeat_; }
    [[nodiscard]] bool set_repeat(common::RepeatMode mode) noexcept;

    // The player page has just been handed a new Apple ID sign-in (#163).
    // MusicKit keeps playing a song as it was loaded, so a preview (or a song
    // whose am:track hasn't arrived yet) loads again in full, in the same play
    // state, from 0. A preview is a clip from somewhere in the song, so its
    // position means nothing in the whole song. A song that needs a reload on
    // Play anyway is left alone. Ok, or why the page couldn't get ready, as for
    // Next; then nothing changes.
    [[nodiscard]] CommandStatus on_signed_in();

    // The player page has just been signed out (#263). Stops active playback of
    // a full (or not-yet-known) catalog song instead of letting it play on, and
    // marks a stopped-by-hand catalog song so a later Play asks the page for it
    // again as a preview. A switch heading to a catalog song finishes Stopped
    // without requesting the song, and so does a song whose load waits for
    // presses to settle. An already-loaded preview and non-catalog sources
    // (Tone, ClearFilm, WidevineFilm) are left alone. True if active playback, a
    // pending seek, or an active catalog switch was stopped.
    bool on_signed_out();

    // What the page's event means for what plays. The daemon reads it and
    // acts (main_daemon.cpp, on_page_event).
    [[nodiscard]] PageVerdict judge(const PageEvent& event) const noexcept;
    // An am:track judge() said TakeTrack to.
    void take_song(PageTrack song);

  private:
    struct Switch {
        TrackSource to;
        std::uint64_t catalog_id; // for a song
        std::size_t queue_index;  // which item of the queue it is
        PlaybackState resume;
        // Nobody asked for the Stop it ends in: a sign-out did it, or the song it
        // left had stopped by itself. The page isn't asked for the song until Play.
        bool stopped_itself = false;
        // The page was playing when the switch began, so Chromium still
        // sends the old source for a while (#329).
        bool page_was_sending = false;
        // A press in a burst of them: the song's load waits for it to settle.
        bool settle = false;
    };
    struct Seek {
        std::chrono::microseconds to;
        PlaybackState resume;
    };

    [[nodiscard]] bool song_known() const noexcept {
        return song_.catalog_id == song_id_ && song_track_load_ == song_load_;
    }
    [[nodiscard]] std::chrono::microseconds length_of(TrackSource of) const noexcept;
    void let_page_back_in(const Switch& done) noexcept;
    void set_audio_length() noexcept;
    [[nodiscard]] CommandStatus ready_for(TrackSource to) const;
    void start_switch(const common::QueueItem& item, std::size_t index);
    [[nodiscard]] CommandStatus play_item(std::size_t index);
    void queue_edited();
    void refresh_next_song();
    void finish_switch();
    void finish_seek();
    void end_song_if_stuck();
    void reload_page_if_silent();
    [[nodiscard]] std::chrono::steady_clock::time_point now() const;
    void request_song(bool again);
    // A press's time; true if it came within kSettleTime of the one before.
    [[nodiscard]] bool note_press();

    audio::AudioPath& audio_;
    audio::SineGenerator& sine_;
    std::chrono::microseconds tone_length_;
    bool has_output_;
    PlaybackHooks hooks_;

    TrackSource source_;
    // The play queue (#129). queue_.index() is the item that plays, or that a
    // switch under way is going to; `playing_index_` is the one in place now,
    // for the TrackChangedEvent. It's empty from a replace (or a load) until
    // its switch is done: what still plays then isn't an item of the new
    // queue, and its old index could point past the new queue's end.
    PlayQueue queue_;
    std::optional<std::size_t> playing_index_ = 0;
    std::mt19937_64 shuffle_rng_;
    std::uint64_t page_next_ = 0; // the next song the page was last told
    common::RepeatMode repeat_ = common::RepeatMode::Off;
    // The song, when source_ is Catalog: its catalog id, and what the player
    // page said about it (am:track), once it has. Until then `song_` is for
    // another id, or empty (song_info.hpp).
    std::uint64_t song_id_ = 0;
    std::uint64_t song_load_ = 0;
    std::uint64_t song_track_load_ = 0; // song_load_ that populated `song_`
    PageTrack song_;
    // Set when a song stopped without the user asking (it ended, couldn't play,
    // or was stopped on sign-out). Loading the next song then plays it instead
    // of carrying over that Stopped. A Play, Pause or Stop that changes the
    // state clears it (set_state()), as does loading something else.
    bool song_stopped_itself_ = false;
    // Set whenever the page's current catalog load is gone or invalidated (the
    // song stopped by itself, or sign-out invalidated a stopped-by-hand full
    // song / mid-switch load): Play asks the page for it again from 0, and
    // judge() ignores late events from that load.
    bool song_needs_reload_ = false;
    // Set when the daemon started stopped (#166) and nothing has played
    // since: nobody asked for that Stop either, so the first load plays.
    bool started_quiet_ = false;
    // Set while a press's switch has finished but its song's load hasn't gone
    // to the page: song_load_ is already the new number, so what the page
    // says about the old song is ignored. last_press_ is when presses settle from.
    bool settling_ = false;
    bool settle_next_ = false; // the press being handled is one in a burst
    std::optional<std::chrono::steady_clock::time_point> last_press_;
    // The song's page was reloaded for its load already (retry_song()).
    bool song_retried_ = false;
    // When the song was first seen at its end, playing (end_song_if_stuck()).
    std::optional<std::chrono::steady_clock::time_point> at_end_since_;
    // Since when the page has been silent with a song asked for and not loaded
    // (reload_page_if_silent()). Empty when no song is waited for.
    std::optional<std::chrono::steady_clock::time_point> silent_since_;
    std::optional<Switch> switching_;
    std::optional<Seek> seeking_;
};

} // namespace am::daemon
