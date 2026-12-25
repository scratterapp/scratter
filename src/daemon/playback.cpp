#include "daemon/playback.hpp"

#include "daemon/cef_host/test_film_page.hpp"
#include "daemon/song_info.hpp"
#include "daemon/test_sources.hpp"

#include <algorithm>
#include <functional>
#include <optional>
#include <utility>

namespace am::daemon {

using std::chrono::microseconds;

namespace {

// Calls a hook, if the daemon (or the test) gave one.
template <typename... Params, typename... Args>
void call(const std::function<void(Params...)>& hook, Args&&... args) {
    if (hook) {
        hook(std::forward<Args>(args)...);
    }
}

CommandStatus status_of(QueueEditError error) noexcept {
    return error == QueueEditError::Stale ? CommandStatus::Failed : CommandStatus::BadRequest;
}

} // namespace

Playback::Playback(audio::AudioPath& audio, audio::SineGenerator& sine, const PlaybackSetup& setup,
                   PlaybackHooks hooks)
    : audio_(audio), sine_(sine), tone_length_(setup.tone_length), has_output_(setup.has_output),
      hooks_(std::move(hooks)), source_(setup.first),
      queue_(setup.first == TrackSource::None
                 ? PlayQueue{}
                 : PlayQueue(
                       common::QueueItem{.catalog_id = 0, .source = setup.first, .reserved = {}})),
      playing_index_(setup.first == TrackSource::None ? std::nullopt
                                                      : std::optional<std::size_t>{0}),
      shuffle_rng_(setup.shuffle_seed),
      started_quiet_(setup.first == TrackSource::None || setup.state == PlaybackState::Stopped) {
    set_audio_length();
    audio_.set_state(source_ == TrackSource::None ? PlaybackState::Stopped : setup.state);
    if (source_ == TrackSource::Tone) {
        audio_.top_up(sine_); // full before the first callback asks for anything
    }
}

// How long a source is. The films loop, and so does a tone with a length. A
// song's length is 0, "not known", until the page says, and a preview's is
// no more than 30 seconds (song_length()). Nothing loaded has no length.
microseconds Playback::length_of(TrackSource of) const noexcept {
    if (of == TrackSource::None) {
        return microseconds{0};
    }
    if (of == TrackSource::Catalog) {
        return song_known() ? song_length(song_) : microseconds{0};
    }
    return is_film(of) ? kTestFilmLength : tone_length_;
}

microseconds Playback::length() const noexcept { return length_of(source_); }

// The position bar's length for what plays now. A song doesn't loop: its
// position stays at the end until the page says it's over.
void Playback::set_audio_length() noexcept {
    audio_.set_length_frames(frames_in(length(), audio_.sample_rate_hz()),
                             source_ == TrackSource::Catalog ? audio::AtTheEnd::Hold
                                                             : audio::AtTheEnd::Loop);
}

common::TrackChangedBody Playback::current_track() const {
    auto track = source_ == TrackSource::Catalog ? song_changed(song_id_, song_)
                                                 : track_changed(source_, length());
    track.queue_index =
        playing_index_ ? static_cast<std::uint32_t>(*playing_index_) : common::kNoQueueIndex;
    return track;
}

pal::TrackInfo Playback::media_track() const {
    return source_ == TrackSource::Catalog ? song_info(song_id_, song_)
                                           : track_info(source_, length());
}

// Switching sources. The old source fades out and the audio path throws its
// audio away, as for a Stop. Then the ring buffer changes producer, and the
// new source starts in the play state the old one had. The fade-out takes a
// tick or two, so tick() finishes the switch once the audio path is quiet().
//
// A switch can only fail at the start, if the page can't get ready
// (ready_for()). The callers ask that first, then change the queue, then
// start the switch, so every hook it calls sees the new queue in place.
CommandStatus Playback::ready_for(TrackSource to) const {
    if (uses_page(to) && hooks_.prepare_page) {
        return hooks_.prepare_page(to);
    }
    return CommandStatus::Ok;
}

void Playback::start_switch(const common::QueueItem& item, std::size_t index) {
    const TrackSource to = item.source;
    // A second load during a switch keeps the first one's play state, and a
    // load during a seek the state from before the seek. The seek is
    // dropped: the new source starts at 0.
    PlaybackState resume = state();
    // Read before the audio path stops. A second switch keeps what the
    // first one found: the audio path is stopped by then.
    const bool page_was_sending = (switching_ && switching_->page_was_sending) ||
                                  (uses_page(source_) && audio_.state() == PlaybackState::Playing);
    // A song that stopped by itself (it ended, or the page couldn't play it)
    // wasn't stopped by anyone, and neither was a switch that a sign-out
    // stopped or a daemon that started quiet: whatever comes next plays.
    const bool switch_stopped_itself = switching_ && switching_->stopped_on_sign_out;
    if ((song_stopped_itself_ || switch_stopped_itself || started_quiet_) &&
        resume == PlaybackState::Stopped) {
        resume = PlaybackState::Playing;
    }
    song_stopped_itself_ = false;
    song_needs_reload_ = false;
    song_retried_ = false;
    settling_ = false; // this switch's load, or the settled one's, replaces it
    started_quiet_ = false;
    // What the page said about the old source is old news now: an am:ended
    // or am:error still waiting must not stop the new one.
    call(hooks_.drop_page_events);
    seeking_.reset();
    switching_ = Switch{.to = to,
                        .catalog_id = item.catalog_id,
                        .queue_index = index,
                        .resume = resume,
                        .page_was_sending = page_was_sending,
                        .settle = settle_next_};
    audio_.let_page_write(false); // from here the page can't touch the ring
    audio_.set_state(PlaybackState::Stopped);
    audio_.discard();          // also empties what the tone left in the ring while stopped
    call(hooks_.sync_outputs); // the page stops too
    // The tick takes it from here, right after the request is answered, so
    // its ack always goes out before the TrackChangedEvent.
    call(hooks_.tick_soon);
}

// LoadTrackReq: the queue becomes this one item.
CommandStatus Playback::load(const common::LoadTrackBody& item) {
    if (const CommandStatus ready = ready_for(item.source); ready != CommandStatus::Ok) {
        return ready;
    }
    queue_.replace(std::span(&item, 1), 0);
    playing_index_.reset(); // until the switch is done
    start_switch(item, 0);
    return CommandStatus::Ok;
}

CommandStatus Playback::replace(const common::QueueList& list) {
    const common::QueueItem& item = list.items[list.current_index];
    if (const CommandStatus ready = ready_for(item.source); ready != CommandStatus::Ok) {
        return ready;
    }
    queue_.replace(list.items, list.current_index, shuffle_rng_);
    playing_index_.reset(); // until the switch is done
    start_switch(queue_.current(), queue_.index());
    return CommandStatus::Ok;
}

// Adds at the end. What plays doesn't change when something is loaded; if the
// queue was empty (#181), switches to item 0 like replace() does.
CommandStatus Playback::append(std::span<const common::QueueItem> items) {
    if (queue_.empty()) {
        if (items.empty() || items.size() > common::kMaxQueueItems) {
            return CommandStatus::Failed;
        }
        if (const CommandStatus ready = ready_for(items[0].source); ready != CommandStatus::Ok) {
            return ready;
        }
        if (!queue_.append(items)) {
            return CommandStatus::Failed;
        }
        playing_index_.reset(); // until the switch is done
        start_switch(items[0], 0);
        return CommandStatus::Ok;
    }
    if (!queue_.append(items)) {
        return CommandStatus::Failed;
    }
    refresh_next_song();
    return CommandStatus::Ok;
}

CommandStatus Playback::play_next(std::span<const common::QueueItem> items) {
    if (queue_.empty()) {
        return append(items);
    }
    if (!queue_.insert_next(items)) {
        return CommandStatus::Failed;
    }
    queue_edited();
    return CommandStatus::Ok;
}

CommandStatus Playback::remove(std::size_t index, std::uint32_t revision) {
    // The item that plays instead has to be able to, before anything changes.
    if (revision == queue_.revision() && index == queue_.index() && queue_.size() > 1) {
        const auto& instead = queue_.at(queue_.has_next() ? index + 1 : index - 1);
        if (const CommandStatus ready = ready_for(instead.source); ready != CommandStatus::Ok) {
            return ready;
        }
    }
    const auto removal = queue_.remove(index, revision);
    if (!removal) {
        return status_of(removal.error());
    }
    if (*removal == QueueRemoval::KeepPlaying) {
        queue_edited();
        return CommandStatus::Ok;
    }
    playing_index_.reset(); // what still plays has left the queue
    if (*removal == QueueRemoval::Emptied) {
        start_switch({.catalog_id = 0, .source = TrackSource::None, .reserved = {}}, 0);
        switching_->resume = PlaybackState::Stopped;
        started_quiet_ = true; // so what's loaded next plays, as at start
        return CommandStatus::Ok;
    }
    // Unlike Next, this doesn't ask for a song: what's stopped stays stopped.
    // If nobody had asked for that Stop, what's loaded next still plays.
    const bool stopped = state() == PlaybackState::Stopped;
    const bool stopped_itself =
        song_stopped_itself_ || started_quiet_ || (switching_ && switching_->stopped_on_sign_out);
    settle_next_ = note_press(); // removing one song after another skips like Next does
    start_switch(queue_.current(), queue_.index());
    settle_next_ = false;
    if (stopped) {
        switching_->resume = PlaybackState::Stopped;
        song_stopped_itself_ = stopped_itself;
    } else if (*removal == QueueRemoval::Stop) {
        switching_->resume = PlaybackState::Stopped;
    }
    return CommandStatus::Ok;
}

CommandStatus Playback::move_item(std::size_t from, std::size_t to, std::uint32_t revision) {
    if (const auto moved = queue_.move_item(from, to, revision); !moved) {
        return status_of(moved.error());
    }
    queue_edited();
    return CommandStatus::Ok;
}

CommandStatus Playback::play_from_queue(std::size_t index, std::uint32_t revision) {
    if (revision != queue_.revision()) {
        return CommandStatus::Failed;
    }
    if (index >= queue_.size()) {
        return CommandStatus::BadRequest;
    }
    settle_next_ = note_press();
    const CommandStatus status = play_item(index);
    settle_next_ = false;
    return status;
}

bool Playback::set_shuffle(bool on) {
    if (!queue_.set_shuffle(on, shuffle_rng_)) {
        return false;
    }
    queue_edited();
    return true;
}

// The queue changed around the item that plays, or that a switch is going to.
void Playback::queue_edited() {
    if (switching_) {
        switching_->queue_index = queue_.index();
        playing_index_.reset(); // the item on its way out may have moved too
    } else if (!queue_.empty()) {
        playing_index_ = queue_.index();
    }
    refresh_next_song();
}

// Tells the page when the song it got ready (#329) isn't next any more. A song
// that's still to be asked for takes the next one along.
void Playback::refresh_next_song() {
    if (source_ != TrackSource::Catalog || switching_ || settling_ || song_needs_reload_ ||
        next_song_id() == page_next_) {
        return;
    }
    page_next_ = next_song_id();
    call(hooks_.next_song_changed, page_next_);
}

// Next, Previous, and the queue moving on by itself.
CommandStatus Playback::play_item(std::size_t index) {
    const common::QueueItem& item = queue_.at(index);
    if (const CommandStatus ready = ready_for(item.source); ready != CommandStatus::Ok) {
        return ready;
    }
    queue_.move_to(index);
    start_switch(item, index);
    return CommandStatus::Ok;
}

bool Playback::note_press() {
    if (!hooks_.now) {
        return false;
    }
    const auto now = hooks_.now();
    const bool burst = last_press_ && now - *last_press_ < kSettleTime;
    last_press_ = now;
    return burst;
}

CommandStatus Playback::next() {
    if (!queue_.has_next()) {
        return CommandStatus::Failed;
    }
    return play_item(queue_.index() + 1);
}

Playback::NextPress Playback::press_next() {
    const bool burst = note_press();
    if (!queue_.empty() && !queue_.has_next()) {
        if (repeat_ != common::RepeatMode::Off) { // All, and One: Next means the next song
            settle_next_ = burst;
            const CommandStatus status = play_item(0);
            settle_next_ = false;
            return {.status = status, .at_end = false, .stopped = false};
        }
        return {.status = CommandStatus::Ok,
                .at_end = true,
                .stopped = set_state(PlaybackState::Stopped)};
    }
    settle_next_ = burst;
    const CommandStatus status = next();
    settle_next_ = false;
    return {.status = status, .at_end = false, .stopped = false}; // Failed with nothing loaded
}

CommandStatus Playback::press_previous() {
    settle_next_ = note_press();
    const CommandStatus status = previous();
    settle_next_ = false;
    return status;
}

// The item before, or this one again from the start
// (PlayQueue::previous_index()). A restart is a seek to 0 where what plays
// has a length, and loading it again where it hasn't (the tone, or a song
// before its am:track). During a switch the position belongs to the old
// item, so it counts as 0, and so does a stopped item's: the audio path only
// rewinds it once the fade-out is done (with no sound card, never). During a
// seek it's where the seek goes, and the state is the one the seek resumes
// in. A stopped item loads again too: a seek would leave it paused, and one
// that stopped by itself plays.
CommandStatus Playback::previous() {
    if (queue_.empty()) {
        return CommandStatus::Failed;
    }
    const bool stopped = state() == PlaybackState::Stopped;
    const microseconds position =
        switching_ || stopped ? microseconds{0}
        : seeking_            ? seeking_->to
                              : microseconds{static_cast<std::int64_t>(audio_.position_micros())};
    const std::size_t to = queue_.previous_index(position, repeat_ == common::RepeatMode::All);
    if (to == queue_.index() && !switching_ && !song_needs_reload_ && !stopped &&
        length() > microseconds{0}) {
        return seek(microseconds{0});
    }
    return play_item(to);
}

// Seeking. Like a switch without the change of source: pause, wait for the
// audio path to fade out and throw away the old audio, then move the
// position and play on in the state from before. Without that wait, the ring
// buffer's 85 ms of audio from before the jump would play first. The page is
// paused first and jumps at once, so it has new audio ready when it plays
// again.
// A song whose load waits to settle has no length yet, so a seek in that
// window is refused below: the page still holds the old song, and the
// position stays at 0 for the song that lands (#382).
CommandStatus Playback::seek(microseconds to) {
    const microseconds whole = length();
    if (whole == microseconds::zero()) {
        return CommandStatus::NotSupported; // the tone has no length
    }
    if (switching_) {
        // The position belongs to a source that's on its way out.
        return CommandStatus::Failed;
    }
    // Past the end is the end. The test sources loop, so for them the end is
    // the start again.
    to = std::clamp(to, microseconds::zero(), whole);
    // A stopped player that's seeked stays paused at that point instead of
    // starting over from 0 on play. A second seek before the first is done
    // keeps the first one's play state.
    PlaybackState resume = state();
    if (resume == PlaybackState::Stopped) {
        resume = PlaybackState::Paused;
    }
    seeking_ = Seek{.to = to, .resume = resume};
    audio_.set_state(PlaybackState::Paused);
    audio_.discard();          // throw away the ring's audio even if already paused
    call(hooks_.sync_outputs); // pauses the page...
    if (uses_page(source_)) {
        call(hooks_.seek_page, to); // ...then moves it
    }
    // As for a switch: the ack goes out first, then the tick takes over.
    call(hooks_.tick_soon);
    return CommandStatus::Ok;
}

// Play after a song stopped by itself (it ended, the token was missing or
// refused, it couldn't play) asks the page for it again, and reads the
// keyring again if the token was the trouble. Play alone would only tell the
// page to play a song it no longer has, and clients would see Playing with
// nothing to hear.
//
// The flag only goes once the player plays: a volume change, a pause or a
// seek while stopped mustn't make the next Play forget the song is gone. The
// song starts again from 0, so the position does too, wherever a seek since
// the stop left it, and a seek still on its way there is dropped (#192): the
// page starts the song from 0, so finishing the seek would report a position
// the page isn't at. The ring needs no discard(): render() emptied it once
// the stop had faded out, the seek's discard() drops anything since, and the
// page wrote nothing while stopped.
void Playback::after_state_change() {
    const bool playing = state() == PlaybackState::Playing;
    const bool replay =
        song_needs_reload_ && source_ == TrackSource::Catalog && !switching_ && playing;
    if (state() != PlaybackState::Stopped) {
        started_quiet_ = false; // played or paused: a Stop from here on was asked for
    }
    if (playing) {
        song_needs_reload_ = false;
    }
    if (replay) {
        song_retried_ = false;
        audio_.set_position_frames(0); // before the seek's Paused is let go
        if (seeking_) {
            seeking_.reset();
            audio_.set_state(PlaybackState::Playing);
        }
        request_song(true);
    }
}

PlaybackState Playback::state() const noexcept {
    return switching_ ? switching_->resume : seeking_ ? seeking_->resume : audio_.state();
}

// A play, pause or stop during a switch or a seek is the state it ends in.
// The audio path stays held until then: the old source stopped, or the seek
// paused.
bool Playback::set_state(PlaybackState wanted) noexcept {
    if (heading_to() == TrackSource::None) {
        return false; // nothing loaded: Play, Pause and Stop are no-ops (#181)
    }
    if (state() == wanted) {
        return false;
    }
    song_stopped_itself_ = false; // someone asked for this state, a Stop too
    if (switching_) {
        switching_->resume = wanted;
        switching_->stopped_on_sign_out = false;
    } else if (seeking_) {
        seeking_->resume = wanted;
    } else {
        audio_.set_state(wanted);
    }
    return true;
}

void Playback::tick() {
    // Without a sound card nothing runs render(), so there's nothing to wait
    // for.
    const bool faded = !has_output_ || audio_.quiet();
    if (switching_ && faded) {
        finish_switch();
    } else if (seeking_ && faded) {
        finish_seek();
    }
    // The presses have settled: the page gets the song the last one landed on.
    if (settling_ && !switching_ && last_press_ && hooks_.now &&
        hooks_.now() - *last_press_ >= kSettleTime) {
        settling_ = false;
        audio_.let_page_write(true);
        page_next_ = next_song_id();
        call(hooks_.request_song, song_id_, song_load_, false);
        call(hooks_.sync_outputs); // the page plays the song, if it's to play
    }
    end_song_if_stuck();
    reload_page_if_silent();
}

std::chrono::steady_clock::time_point Playback::now() const {
    return hooks_.now ? hooks_.now() : std::chrono::steady_clock::now();
}

void Playback::page_asked() {
    if (!silent_since_) {
        silent_since_ = now();
    }
}

void Playback::page_heard() {
    if (silent_since_) {
        silent_since_ = now();
    }
}

// A switch or presses still settling are about to ask for another song, and the
// reload would load the one being left, so it waits for them.
void Playback::reload_page_if_silent() {
    if (!silent_since_ || switching_ || settling_ || now() - *silent_since_ < kPageSilence) {
        return;
    }
    call(hooks_.page_silent);
    if (song_retried_) {
        stop_song();
    } else {
        retry_song();
    }
}

// A song's position holds at its end until the page says am:ended. If that
// never comes, the song sits there Playing for good (#179), so after a grace
// the daemon takes it as ended. Anything that moves it off the end, or off
// Playing, starts the wait over.
void Playback::end_song_if_stuck() {
    const std::uint64_t length = audio_.length_frames();
    const bool at_end = source_ == TrackSource::Catalog && !switching_ && !seeking_ &&
                        !song_needs_reload_ && song_known() && length != 0 &&
                        audio_.state() == PlaybackState::Playing &&
                        audio_.position_frames() >= length;
    if (!at_end) {
        at_end_since_.reset();
        return;
    }
    if (!at_end_since_) {
        at_end_since_ = now();
        return;
    }
    if (now() - *at_end_since_ >= kEndOfSongGrace) {
        at_end_since_.reset();
        song_ended(); // a late am:ended is for an old load, which judge() ignores
    }
}

// Once the old source has faded out and render() has emptied the ring.
void Playback::finish_switch() {
    const Switch done = *switching_;
    switching_.reset();
    source_ = done.to;
    playing_index_ = done.to == TrackSource::None ? std::nullopt : std::optional{done.queue_index};
    if (done.to == TrackSource::Catalog) {
        song_id_ = done.catalog_id;
        song_ = {}; // until the page says what it is
        song_track_load_ = 0;
        // Off the film page now, before the play state is sent below:
        // otherwise the film would play on while the keyring is read.
        call(hooks_.show_page, done.to);
        if (done.stopped_on_sign_out) {
            song_stopped_itself_ = true;
            song_needs_reload_ = true;
            silent_since_.reset();
        } else if (done.settle) {
            // The page isn't asked yet: tick() does once presses settle. The
            // number moves on now, so the old song's events are old news.
            ++song_load_;
            set_audio_length();
            settling_ = true;
        } else {
            request_song(false);
        }
        if (!settling_) {
            let_page_back_in(done);
        }
    } else if (is_film(done.to)) {
        call(hooks_.show_page, done.to);
        let_page_back_in(done);
    } else if (done.to == TrackSource::Tone) {
        audio_.top_up(sine_); // full before render() asks, like at startup
    }
    if (done.to != TrackSource::Catalog) {
        silent_since_.reset(); // no song is waited for any more
    }
    // render() rewound when it saw the stop; without a sound card nothing
    // did. Either way the new source starts at 0.
    audio_.set_position_frames(0);
    set_audio_length();
    audio_.set_state(done.resume);
    call(hooks_.switched);
}

// Chromium doesn't stop the old source at once: for about 80 ms after the
// switch its stream still delivers it, cut off mid-sound when it does stop,
// a pop (#329). So after a page that was playing, the page's audio is let in
// from its first silent packet (AudioPath::let_page_write_after_silence()).
void Playback::let_page_back_in(const Switch& done) noexcept {
    if (done.page_was_sending) {
        audio_.let_page_write_after_silence();
    } else {
        audio_.let_page_write(true);
    }
}

// Once a seek's fade-out is over.
void Playback::finish_seek() {
    const Seek done = *seeking_;
    seeking_.reset();
    audio_.set_position_frames(frames_in(done.to, audio_.sample_rate_hz()));
    if (source_ == TrackSource::Tone) {
        audio_.top_up(sine_);
    }
    audio_.set_state(done.resume);
    call(hooks_.seeked);
}

std::uint64_t Playback::next_song_id() const noexcept {
    if (!queue_.has_next()) {
        return 0;
    }
    const common::QueueItem& next = queue_.at(queue_.index() + 1);
    return next.source == TrackSource::Catalog ? next.catalog_id : 0;
}

void Playback::request_song(bool again) {
    ++song_load_;
    set_audio_length();
    page_next_ = next_song_id();
    call(hooks_.request_song, song_id_, song_load_, again);
}

// The reloaded page starts the song at 0, but the audio position stays where it
// was (#382), so the page is asked to seek there too. The seek is sent after the
// load, so the page runs it once the song has loaded. During a seek the
// position is the seek's target.
void Playback::retry_song() {
    song_retried_ = true;
    const microseconds at =
        seeking_ ? seeking_->to : microseconds{static_cast<std::int64_t>(audio_.position_micros())};
    call(hooks_.reload_page);
    silent_since_.reset(); // the new page gets as long as the old one
    request_song(false);
    if (at > microseconds::zero() && uses_page(source_)) {
        call(hooks_.seek_page, at);
    }
}

void Playback::stop_song() {
    // During a switch the song is on its way out already.
    if (switching_) {
        return;
    }
    // Stopped by hand or not, the page has no song now, so Play asks for it
    // again rather than showing Playing at 0:00 (#425).
    song_needs_reload_ = true;
    silent_since_.reset();
    // A stop asked for during a seek is what the seek ends in.
    if (state() == PlaybackState::Stopped) {
        return;
    }
    // The stop wins at once: a seek under way is dropped, as a switch would
    // drop it, so clients hear Stopped once rather than Paused until the
    // seek is done (#175).
    seeking_.reset();
    audio_.set_state(PlaybackState::Stopped);
    song_stopped_itself_ = true;
    call(hooks_.stopped_itself);
}

void Playback::next_or_stop() {
    if (!queue_.has_next() || next() != CommandStatus::Ok) {
        stop_song();
    }
}

void Playback::song_ended() {
    std::optional<std::size_t> to; // nothing: stop
    if (repeat_ == common::RepeatMode::One && !queue_.empty()) {
        to = queue_.index();
    } else if (queue_.has_next()) {
        to = queue_.index() + 1;
    } else if (repeat_ == common::RepeatMode::All && !queue_.empty()) {
        to = 0;
    }
    if (!to || play_item(*to) != CommandStatus::Ok) {
        stop_song();
    }
}

bool Playback::set_repeat(common::RepeatMode mode) noexcept {
    const bool changed = repeat_ != mode;
    repeat_ = mode;
    return changed;
}

CommandStatus Playback::on_signed_in() {
    // During a switch, the song it's on its way to is asked for at its end,
    // after the page has the new sign-in (#163). A song that needs a reload on
    // Play anyway is left alone.
    if (source_ != TrackSource::Catalog || switching_ || song_needs_reload_) {
        return CommandStatus::Ok;
    }
    if (song_known() && !song_.preview) {
        return CommandStatus::Ok; // already playing in full
    }
    return play_item(queue_.index());
}

bool Playback::on_signed_out() {
    // A switch heading to a song finishes Stopped without asking the page for
    // it; a switch to a test source carries on (#263).
    if (switching_) {
        if (switching_->to == TrackSource::Catalog &&
            switching_->resume != PlaybackState::Stopped) {
            switching_->resume = PlaybackState::Stopped;
            switching_->stopped_on_sign_out = true;
            return true;
        }
        return false;
    }
    if (source_ != TrackSource::Catalog) {
        return false;
    }
    if (song_known() && song_.preview) {
        return false; // already a preview
    }
    if (settling_) {
        // The page hasn't been asked for this song yet. Play asks for it now,
        // so tick() mustn't too. The page is let in again for that load.
        settling_ = false;
        audio_.let_page_write(true);
    }
    if (state() != PlaybackState::Stopped) {
        stop_song();
        return true;
    }
    // Stopped by hand (or a seek ending in Stopped): MusicKit still holds the
    // full song, so Play must ask the page for it again once signed out rather
    // than resuming it. Keep song_stopped_itself_ false so a manual Stop still
    // carries over to the next switch.
    song_needs_reload_ = true;
    silent_since_.reset();
    if (seeking_) {
        // Drop a seek ending in Stopped so finish_seek() doesn't jump to the
        // full-song target and emit seeked after sign-out.
        seeking_.reset();
        audio_.set_state(PlaybackState::Stopped);
        call(hooks_.stopped_itself);
        return true;
    }
    return false;
}

PageVerdict Playback::judge(const PageEvent& event) const noexcept {
    // During a switch the page still speaks for the source on its way out;
    // start_switch() dropped what was waiting when it started. Once a song's
    // load is invalidated (ended, errored, or stopped on sign-out), late events
    // from that load must not advance the queue or overwrite metadata.
    if (switching_ || song_needs_reload_) {
        return PageVerdict::Ignore;
    }
    const bool song_plays = source_ == TrackSource::Catalog;
    switch (event.kind) {
    case PageEventKind::Ready:
    case PageEventKind::State:
    case PageEventKind::SignIn:
    case PageEventKind::SignInPage:
    case PageEventKind::UserToken:
        return PageVerdict::Ignore; // the daemon's own state is what clients see
    case PageEventKind::Track:
        // A late am:track for a song that's no longer playing is old news,
        // and so is one for an earlier load of the same song (#204): a
        // preview's second am:track, with its length, can land after the
        // song was loaded again in full.
        return song_plays && event.load != 0 && event.load == song_load_ &&
                       event.track.catalog_id == song_id_
                   ? PageVerdict::TakeTrack
                   : PageVerdict::Ignore;
    case PageEventKind::Ended:
    case PageEventKind::Error:
        // Each names the amLoad() it's about (#139). One for an earlier load,
        // even of the same song, is old news that landed after the switch
        // but before the page ran this amLoad(). An error about none (0:
        // amConfigure failed with no amLoad waiting) is followed by the
        // amLoad's own.
        if (!song_plays || event.load == 0 || event.load != song_load_) {
            return PageVerdict::Ignore;
        }
        if (event.kind == PageEventKind::Ended) {
            return PageVerdict::PlayNext;
        }
        // A song that isn't there or can't play here is skipped, as Apple
        // Music does. The other errors would stop every song after it too.
        // Except a network error once: MusicKit may be wedged, not the
        // network down (#373).
        if (event.error == PageError::Network && !song_retried_) {
            return PageVerdict::Retry;
        }
        return event.error == PageError::NotFound || event.error == PageError::NotPlayable
                   ? PageVerdict::Skip
                   : PageVerdict::Stop;
    }
    return PageVerdict::Ignore;
}

void Playback::take_song(PageTrack song) {
    song_ = std::move(song);
    song_track_load_ = song_load_;
    silent_since_.reset();
    set_audio_length();
}

} // namespace am::daemon
