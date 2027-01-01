#pragma once

// Source, queue, switches and seeks (#143), with no I/O. AudioPath holds the play state but only
// Playback sets it; during a switch or seek it's held, and state() is what it's heading for (#174).

#include "common/ipc_messages.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/sine_generator.hpp"
#include "daemon/browser_host/page_events.hpp"
#include "daemon/play_queue.hpp"
#include "media_controls.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>

namespace am::daemon {

using common::CommandStatus;
using common::PlaybackProblem;
using common::PlaybackState;
using common::TrackSource;

[[nodiscard]] constexpr bool uses_page(TrackSource source) noexcept {
    return source == TrackSource::Catalog;
}

[[nodiscard]] constexpr std::uint64_t frames_in(std::chrono::microseconds time,
                                                std::uint32_t sample_rate) noexcept {
    return static_cast<std::uint64_t>(time.count()) * sample_rate / 1'000'000;
}

enum class PageVerdict : std::uint8_t {
    Ignore,
    TakeTrack,
    PlayNext,
    Skip,
    Stop,
    Retry,
    WaitForConnection,
    AddSimilar,
    TakeStation,
};

struct PlaybackHooks {
    std::function<CommandStatus()> prepare_page;
    std::function<void()> drop_page_events;
    std::function<void()> show_page;
    std::function<void(std::uint64_t catalog_id, std::uint64_t load, bool again)> request_song;
    // next_song_id() changed under a song the page already has.
    std::function<void(std::uint64_t catalog_id)> next_song_changed;
    // The queue ends with this load's song and autoplay is on (#469).
    std::function<void(std::uint64_t load)> find_similar;
    // Some songs of a station, for judge() to match by `number` (#484).
    std::function<void(std::string_view id, std::uint64_t number)> ask_station;
    // Nobody needs the answer to ask_station()'s `number` any more.
    std::function<void(std::uint64_t number)> drop_station;
    // How the last play_station() that returned Ok ended, once. Ok: the queue has its songs, or a
    // later press called it off. Failed: there were none to play.
    std::function<void(CommandStatus)> station_done;
    std::function<void(std::chrono::microseconds to)> seek_page;
    std::function<void()> sync_outputs;
    // So the request's ack goes out before what the switch or seek announces.
    std::function<void()> tick_soon;
    std::function<void()> switched;
    std::function<void()> seeked;
    std::function<void()> stopped_itself;
    std::function<void()> reload_page;
    std::function<void()> page_silent;
    std::function<void()> problem_changed;
    // Without it, nothing settles. Tests set it to move time by hand.
    std::function<std::chrono::steady_clock::time_point()> now;
    std::function<std::chrono::system_clock::time_point()> wall_now;
};

[[nodiscard]] constexpr PlaybackProblem problem_of(PageError error) noexcept {
    switch (error) {
    case PageError::Token:
        return PlaybackProblem::AccessRefused;
    case PageError::Network:
        return PlaybackProblem::NoConnection;
    case PageError::SignIn:
        return PlaybackProblem::SignInRefused;
    case PageError::TooManyRequests: // the one that says to try again in a few minutes
        return PlaybackProblem::ServiceFailed;
    case PageError::NotFound:
    case PageError::NotPlayable:
    case PageError::License:
    case PageError::Other:
        return PlaybackProblem::SongFailed;
    }
    return PlaybackProblem::SongFailed;
}

inline constexpr std::chrono::seconds kEndOfSongGrace{3};
// How close to its length a song that stands still counts as at its end.
inline constexpr std::chrono::milliseconds kEndOfSongMargin{500};

// A station is asked for more songs when fewer than this many are left to play.
inline constexpr std::size_t kStationAhead = 3;

// Longer than the page takes at most: MusicKit JS and configure(), then the station itself.
inline constexpr std::chrono::seconds kStationWait{60};

// How long a page may say nothing before it's taken as hung (#425). Longer than a cold start: 15 s
// for MusicKit JS, then configure().
inline constexpr std::chrono::seconds kPageSilence{30};

// A song the connection stopped goes on by itself if it's back within kReconnectLimit (#810).
inline constexpr std::chrono::minutes kReconnectLimit{5};
inline constexpr std::chrono::seconds kReconnectEvery{10};
// Until a resumed song has played this long, the limit still counts from the first stop. Otherwise
// a song that always fails at one spot would stop and start there for good.
inline constexpr std::chrono::seconds kReconnectedAfter{30};

struct PlaybackSetup {
    TrackSource first = TrackSource::Tone;
    std::chrono::microseconds tone_length{0};
    bool has_output = true;
    PlaybackState state = PlaybackState::Playing;
    std::uint64_t shuffle_seed = 0; // the daemon passes a random one
};

// Presses within this of each other only move the queue: a burst of loads wedges MusicKit (#373).
inline constexpr std::chrono::milliseconds kSettleTime{300};

class Playback {
  public:
    Playback(audio::AudioPath& audio, audio::SineGenerator& sine, const PlaybackSetup& setup,
             PlaybackHooks hooks);

    [[nodiscard]] TrackSource source() const noexcept { return source_; }
    [[nodiscard]] std::uint64_t song_id() const noexcept { return song_id_; }
    [[nodiscard]] std::uint64_t next_song_id() const noexcept;
    [[nodiscard]] std::uint64_t song_load() const noexcept { return song_load_; }
    // The song is on its one retry (retry_song()).
    [[nodiscard]] bool song_retried() const noexcept { return song_retried_; }
    // The page went on to the song by itself, so it's heard already (play_on_into()).
    [[nodiscard]] bool song_plays_on() const noexcept { return song_plays_on_; }
    // Off, for the songs asked for from now on: the page isn't told the next one, so that one loads
    // anew. A song the page already has ready can't be taken back without being heard.
    void let_page_play_on(bool on);
    [[nodiscard]] std::chrono::microseconds length() const noexcept;
    [[nodiscard]] bool switching() const noexcept { return switching_.has_value(); }
    [[nodiscard]] bool seeking() const noexcept { return seeking_.has_value(); }
    [[nodiscard]] bool settling() const noexcept { return settling_; }
    [[nodiscard]] TrackSource heading_to() const noexcept {
        return switching_ ? switching_->to : source_;
    }
    [[nodiscard]] const PlayQueue& queue() const noexcept { return queue_; }
    [[nodiscard]] PlaybackState state() const noexcept;

    [[nodiscard]] common::TrackChangedBody current_track() const;
    [[nodiscard]] pal::TrackInfo media_track() const;

    // replace() needs a valid queue list; the control server checks it.
    [[nodiscard]] CommandStatus load(const common::LoadTrackBody& item);
    [[nodiscard]] CommandStatus replace(const common::QueueList& list);
    [[nodiscard]] CommandStatus append(std::span<const common::QueueItem> items);
    // Editing the queue (#466). `revision` is the one the client saw: Failed if
    // the queue has changed since, BadRequest for an index past the end.
    [[nodiscard]] CommandStatus play_next(std::span<const common::QueueItem> items);
    // Removing the item that plays goes to the next one as press_next() does,
    // or stops on the new last item. Removing the only one leaves nothing
    // loaded (TrackSource::None), as at start. Nobody asked for either stop, so
    // what's loaded next plays (#663).
    [[nodiscard]] CommandStatus remove(std::size_t index, std::uint32_t revision);
    [[nodiscard]] CommandStatus move_item(std::size_t from, std::size_t to, std::uint32_t revision);
    // Clear (#677): the item that plays, or the one a switch is on its way to, goes on alone.
    void clear_queue();
    // Plays that item with the queue as it is, as press_next() does the next one.
    [[nodiscard]] CommandStatus play_from_queue(std::size_t index, std::uint32_t revision);
    // Shuffle (#468), the daemon's like the repeat mode. True if that changed it.
    [[nodiscard]] bool shuffled() const noexcept { return queue_.shuffled(); }
    [[nodiscard]] bool set_shuffle(bool on);
    [[nodiscard]] CommandStatus next();
    [[nodiscard]] CommandStatus previous();
    // Next on the last item is a Stop, or wraps with repeat All or One (#318).
    struct NextPress {
        CommandStatus status = CommandStatus::Ok;
        bool at_end = false;
        bool stopped = false;
    };
    [[nodiscard]] NextPress press_next();
    [[nodiscard]] CommandStatus press_previous();
    [[nodiscard]] CommandStatus seek(std::chrono::microseconds to);

    [[nodiscard]] bool set_state(PlaybackState wanted) noexcept;
    void after_state_change();
    // Also the safety net for a missing am:ended (#179) and a hung page (#425).
    void tick();

    // The daemon closed the page. The next Play of the song loads it again where it was.
    void page_gone();
    // Until then the song isn't in any page, also not in one that has started since.
    [[nodiscard]] bool page_lacks_song() const noexcept { return page_lacks_song_; }

    // A page that hasn't answered keeps its first time, so skipping doesn't restart the wait.
    void page_asked();
    void page_heard();

    void stop_song(PlaybackProblem why = PlaybackProblem::SongFailed);
    // Once per song, so a real outage can't loop.
    void retry_song();
    // Stops the song, then tries it out of sight until it loads or kReconnectLimit is up. Anything
    // the user does to what plays ends that.
    void wait_for_connection();
    [[nodiscard]] bool waiting_for_connection() const noexcept { return outage_.has_value(); }
    void next_or_stop();
    // Why the song asked for last isn't playing.
    [[nodiscard]] PlaybackProblem problem() const noexcept { return problem_; }
    void song_waits_for_token();
    // There's a token Apple takes, so what stopped the last song may be over. It stays stopped.
    void token_is_fine(bool keyring_opened);
    // A song that can't play goes to next_or_stop() instead, so an unplayable queue doesn't go
    // round forever.
    void song_ended();

    [[nodiscard]] common::RepeatMode repeat() const noexcept { return repeat_; }
    [[nodiscard]] bool set_repeat(common::RepeatMode mode);

    // Adds songs like the last one before the queue runs out (#469). Only signed in, and not with
    // repeat on. Turning it off keeps the songs it added.
    [[nodiscard]] bool autoplay() const noexcept { return autoplay_; }
    [[nodiscard]] bool set_autoplay(bool on) noexcept;
    // How many of `songs` went into the queue: not the ones already there, unless they all are.
    [[nodiscard]] std::size_t add_similar(std::span<const std::uint64_t> songs);

    // A station replaces the queue once its first songs are there, and goes on adding more until
    // something else replaces it (#484). Choosing or adding a song before then calls it off, as
    // what was pressed last wins (#899).
    [[nodiscard]] CommandStatus play_station(std::string_view id);
    [[nodiscard]] bool asking_station() const noexcept { return station_ask_.has_value(); }
    // How many of `songs` went into the queue. None means the station had none to give.
    [[nodiscard]] std::size_t take_station(std::span<const std::uint64_t> songs);
    // Whether ask_station()'s question `number` still needs an answer.
    [[nodiscard]] bool asks_station(std::uint64_t number) const noexcept {
        return station_ask_ && station_ask_->number == number;
    }

    // MusicKit keeps a loaded song as it was, so a preview reloads in full from 0 (#163).
    [[nodiscard]] CommandStatus on_signed_in();

    bool on_signed_out();

    [[nodiscard]] PageVerdict judge(const PageEvent& event) const;
    void take_song(PageTrack song);

  private:
    struct Switch {
        TrackSource to;
        std::uint64_t catalog_id;
        std::size_t queue_index;
        PlaybackState resume;
        // Nobody asked for the Stop it ends in. The page isn't asked for the song until Play.
        bool stopped_itself = false;
        bool page_was_sending = false;
        bool settle = false;
    };
    struct Seek {
        std::chrono::microseconds to;
        PlaybackState resume;
    };

    struct Outage {
        std::chrono::steady_clock::time_point since;
        // The steady clock stands still while a Linux machine sleeps.
        std::chrono::system_clock::time_point wall_since;
        std::chrono::microseconds at{0};
        std::chrono::steady_clock::time_point next_try{};
        bool trying = false;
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
    void move_on(bool page_said_so);
    [[nodiscard]] bool page_plays_on_into(std::size_t index) const noexcept;
    void play_on_into(std::size_t index);
    void finish_seek();
    void end_song_if_stuck();
    void reload_page_if_silent();
    void find_similar_if_last();
    void ask_station(std::string_view id, std::optional<std::string> wanted);
    void top_up_station();
    void stop_station();
    void drop_station_ask();
    void call_off_station();
    void end_station();
    void check_connection();
    void end_outage() noexcept;
    [[nodiscard]] bool outage_too_long() const;
    [[nodiscard]] bool trying_again() const;
    void play_on_after_outage();
    [[nodiscard]] std::chrono::microseconds spot() const noexcept;
    void start_seek(std::chrono::microseconds to, PlaybackState resume);
    void set_problem(PlaybackProblem problem);
    void sign_in_changed();
    [[nodiscard]] std::chrono::steady_clock::time_point now() const;
    [[nodiscard]] std::chrono::system_clock::time_point wall_now() const;
    void request_song(bool again);
    [[nodiscard]] bool note_press();

    audio::AudioPath& audio_;
    audio::SineGenerator& sine_;
    std::chrono::microseconds tone_length_;
    bool has_output_;
    PlaybackHooks hooks_;

    TrackSource source_;
    // `playing_index_` is the item in place now; empty from a replace until its switch is done, as
    // the old index could be past the new queue's end.
    PlayQueue queue_;
    std::optional<std::size_t> playing_index_ = 0;
    std::mt19937_64 shuffle_rng_;
    std::uint64_t page_next_ = 0; // the next song the page was last told
    common::RepeatMode repeat_ = common::RepeatMode::Off;
    bool autoplay_ = false;
    std::uint64_t similar_asked_ = 0; // the load similar songs were last asked for
    std::uint64_t similar_added_ = 0; // the load they were last added after
    struct StationAsk {
        std::uint64_t number;
        std::optional<std::string> wanted; // to replace the queue; none: more songs for station_
        std::chrono::steady_clock::time_point at;
    };
    std::string station_; // the queue goes on with its songs; empty for none
    std::optional<StationAsk> station_ask_;
    std::uint64_t station_number_ = 0;
    std::uint64_t station_dry_ = 0; // the load during which it had no more songs
    // Until am:track arrives, `song_` is for another id or empty.
    std::uint64_t song_id_ = 0;
    std::uint64_t song_load_ = 0;
    std::uint64_t song_track_load_ = 0;
    PageTrack song_;
    bool page_lacks_song_ = false;
    // A song stopped without the user asking, so loading the next one plays it.
    bool song_stopped_itself_ = false;
    // Play reloads it from 0, and late events from that load are ignored.
    bool song_needs_reload_ = false;
    // Nobody asked for that Stop, so the first load plays (#166).
    bool started_quiet_ = false;
    // song_load_ is already the new number, so events for the old song are ignored.
    bool settling_ = false;
    bool settle_next_ = false;
    std::optional<std::chrono::steady_clock::time_point> last_press_;
    bool song_retried_ = false;
    PlaybackProblem problem_ = PlaybackProblem::None;
    bool song_plays_on_ = false;
    bool page_may_play_on_ = true;
    bool song_may_play_on_ = true; // page_may_play_on_ when the song was asked for
    // The load that goes on where the song was (retry_song(), or after its page had gone), until
    // the page has been asked; 0 for none.
    std::uint64_t retried_load_ = 0;
    std::optional<std::chrono::steady_clock::time_point> at_end_since_;
    std::uint64_t at_end_position_ = 0; // in frames, when at_end_since_ was set
    std::optional<std::chrono::steady_clock::time_point> silent_since_;
    std::optional<Switch> switching_;
    std::optional<Seek> seeking_;
    std::optional<Outage> outage_;
};

} // namespace am::daemon
