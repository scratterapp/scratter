#include "daemon/playback.hpp"

#include "daemon/song_info.hpp"
#include "daemon/test_sources.hpp"

#include <algorithm>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace am::daemon {

using std::chrono::microseconds;

namespace {

template <typename... Params, typename... Args>
void call(const std::function<void(Params...)>& hook, Args&&... args) {
    if (hook) {
        hook(std::forward<Args>(args)...);
    }
}

CommandStatus status_of(QueueEditError error) noexcept {
    return error == QueueEditError::Stale ? CommandStatus::Failed : CommandStatus::BadRequest;
}

// What a client adds is the user's, whatever it says.
std::vector<common::QueueItem> users(std::span<const common::QueueItem> items) {
    std::vector<common::QueueItem> own(items.begin(), items.end());
    for (common::QueueItem& item : own) {
        item.added_by = common::AddedBy::User;
    }
    return own;
}

// MusicKit takes every part of a song for exactly 10 seconds long, but they aren't quite. Asked to
// start just past a multiple of 10, it can fetch the part after the right one and wait for good. A
// song whose next part didn't arrive stops right there (#810).
microseconds resume_from(microseconds spot) noexcept {
    constexpr std::chrono::seconds kPart{10};
    const microseconds past = spot % kPart;
    return spot >= kPart && past < std::chrono::milliseconds{100}
               ? spot - past - std::chrono::milliseconds{10}
               : spot;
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
        audio_.top_up(sine_);
    }
}

microseconds Playback::length_of(TrackSource of) const noexcept {
    if (of == TrackSource::None) {
        return microseconds{0};
    }
    if (of == TrackSource::Catalog) {
        // During an outage every try has a new load number, but it's still the song we know.
        const bool known = song_known() || (outage_ && song_.catalog_id == song_id_);
        return known ? song_length(song_) : microseconds{0};
    }
    return tone_length_;
}

microseconds Playback::length() const noexcept { return length_of(source_); }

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

// The old source fades out before the ring changes producer, so tick() finishes the switch once
// quiet(). Only the start can fail; callers check ready_for(), change the queue, then switch, so
// every hook sees the new queue.
CommandStatus Playback::ready_for(TrackSource to) const {
    if (uses_page(to) && hooks_.prepare_page) {
        return hooks_.prepare_page();
    }
    return CommandStatus::Ok;
}

void Playback::start_switch(const common::QueueItem& item, std::size_t index) {
    const TrackSource to = item.source;
    // A second load during a switch or seek keeps the first one's play state.
    PlaybackState resume = state();
    // Read before the audio path stops.
    const bool page_was_sending = (switching_ && switching_->page_was_sending) ||
                                  (uses_page(source_) && audio_.state() == PlaybackState::Playing);
    // If nobody asked for the Stop (song ended, sign-out, quiet start), whatever comes next plays.
    const bool switch_stopped_itself = switching_ && switching_->stopped_itself;
    if ((song_stopped_itself_ || switch_stopped_itself || started_quiet_) &&
        resume == PlaybackState::Stopped) {
        resume = PlaybackState::Playing;
    }
    song_stopped_itself_ = false;
    song_needs_reload_ = false;
    page_lacks_song_ = false;
    song_retried_ = false;
    settling_ = false;
    started_quiet_ = false;
    set_problem(PlaybackProblem::None);
    // An am:ended or am:error still waiting must not stop the new source.
    call(hooks_.drop_page_events);
    seeking_.reset();
    end_outage();
    switching_ = Switch{.to = to,
                        .catalog_id = item.catalog_id,
                        .queue_index = index,
                        .resume = resume,
                        .page_was_sending = page_was_sending,
                        .settle = settle_next_};
    audio_.let_page_write(false); // From here the page can't touch the ring.
    audio_.set_state(PlaybackState::Stopped);
    audio_.discard();
    call(hooks_.sync_outputs);
    // The tick finishes it, so the ack goes out before the TrackChangedEvent.
    call(hooks_.tick_soon);
}

CommandStatus Playback::load(const common::LoadTrackBody& item) {
    if (const CommandStatus ready = ready_for(item.source); ready != CommandStatus::Ok) {
        return ready;
    }
    end_station();
    queue_.replace(users(std::span(&item, 1)), 0);
    playing_index_.reset();
    start_switch(item, 0);
    return CommandStatus::Ok;
}

CommandStatus Playback::replace(const common::QueueList& list) {
    const common::QueueItem& item = list.items[list.current_index];
    if (const CommandStatus ready = ready_for(item.source); ready != CommandStatus::Ok) {
        return ready;
    }
    end_station();
    queue_.replace(users(list.items), list.current_index, shuffle_rng_);
    playing_index_.reset();
    start_switch(queue_.current(), queue_.index());
    return CommandStatus::Ok;
}

CommandStatus Playback::append(std::span<const common::QueueItem> items) {
    if (queue_.empty()) {
        if (items.empty() || items.size() > common::kMaxQueueItems) {
            return CommandStatus::Failed;
        }
        if (const CommandStatus ready = ready_for(items[0].source); ready != CommandStatus::Ok) {
            return ready;
        }
        if (!queue_.append(users(items))) {
            return CommandStatus::Failed;
        }
        call_off_station();
        playing_index_.reset();
        start_switch(items[0], 0);
        return CommandStatus::Ok;
    }
    if (!queue_.append(users(items))) {
        return CommandStatus::Failed;
    }
    call_off_station();
    refresh_next_song();
    return CommandStatus::Ok;
}

CommandStatus Playback::play_next(std::span<const common::QueueItem> items) {
    if (queue_.empty()) {
        return append(items);
    }
    if (!queue_.insert_next(users(items))) {
        return CommandStatus::Failed;
    }
    call_off_station();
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
        stop_station();
        start_switch({.catalog_id = 0, .source = TrackSource::None, .reserved = {}}, 0);
        switching_->resume = PlaybackState::Stopped;
        started_quiet_ = true; // so what's loaded next plays, as at start
        return CommandStatus::Ok;
    }
    // Unlike Next, this doesn't ask for a song: what's stopped stays stopped.
    // If nobody had asked for that Stop, what's loaded next still plays.
    const bool stopped = state() == PlaybackState::Stopped;
    const bool stopped_itself = stopped && (song_stopped_itself_ || started_quiet_ ||
                                            (switching_ && switching_->stopped_itself));
    settle_next_ = note_press(); // removing one song after another skips like Next does
    start_switch(queue_.current(), queue_.index());
    settle_next_ = false;
    if (stopped || *removal == QueueRemoval::Stop) {
        switching_->resume = PlaybackState::Stopped;
    }
    switching_->stopped_itself = stopped_itself;
    started_quiet_ = !stopped && *removal == QueueRemoval::Stop; // as after Emptied
    return CommandStatus::Ok;
}

void Playback::clear_queue() {
    stop_station();
    if (queue_.keep_only_current()) {
        queue_edited();
    }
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
    call_off_station();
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
    if (!queue_.empty()) {
        call_off_station();
    }
    if (!queue_.empty() && !queue_.has_next()) {
        if (repeat_ != common::RepeatMode::Off) {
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
    return {.status = status, .at_end = false, .stopped = false};
}

CommandStatus Playback::press_previous() {
    if (!queue_.empty()) {
        call_off_station();
    }
    settle_next_ = note_press();
    const CommandStatus status = previous();
    settle_next_ = false;
    return status;
}

// A restart is a seek to 0, or a reload where there's no length. The position is meaningless during
// a switch or when stopped, so it counts as 0; during a seek it's the target. A stopped item loads
// again, since a seek would leave it paused.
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
        // Failed when the browser can't start, as for every other item (#664).
        const CommandStatus ready = ready_for(source_);
        return ready == CommandStatus::Ok ? seek(microseconds{0}) : ready;
    }
    return play_item(to);
}

// Pause, wait for the fade-out, then move, or the ring's 85 ms from before the jump would play
// first. While a song's load waits to settle it has no length, so seeks are refused (#382).
CommandStatus Playback::seek(microseconds to) {
    const microseconds whole = length();
    if (whole == microseconds::zero()) {
        return CommandStatus::NotSupported;
    }
    if (switching_) {
        return CommandStatus::Failed;
    }
    to = std::clamp(to, microseconds::zero(), whole);
    PlaybackState resume = state();
    if (resume == PlaybackState::Stopped) {
        resume = PlaybackState::Paused;
    }
    end_outage();
    start_seek(to, resume);
    return CommandStatus::Ok;
}

void Playback::start_seek(microseconds to, PlaybackState resume) {
    seeking_ = Seek{.to = to, .resume = resume};
    audio_.set_state(PlaybackState::Paused);
    audio_.discard();
    call(hooks_.sync_outputs);
    if (uses_page(source_)) {
        call(hooks_.seek_page, to);
    }
    call(hooks_.tick_soon);
}

// Play asks the page for a song it doesn't have, or clients would see Playing with silence. One
// that stopped by itself starts from 0, one whose page has gone goes on where it was. The flags
// only clear once it plays. A pending seek is dropped (#192).
void Playback::after_state_change() {
    const bool playing = state() == PlaybackState::Playing;
    const bool replay = (song_needs_reload_ || page_lacks_song_) &&
                        source_ == TrackSource::Catalog && !switching_ && playing;
    const microseconds from = song_needs_reload_ ? microseconds{0} : spot();
    if (state() != PlaybackState::Stopped) {
        started_quiet_ = false;
    }
    if (playing) {
        song_needs_reload_ = false;
    }
    if (replay) {
        if (page_lacks_song_ && ready_for(source_) != CommandStatus::Ok) {
            stop_song();
            return;
        }
        song_retried_ = false;
        audio_.set_position_frames(frames_in(from, audio_.sample_rate_hz()));
        if (seeking_) {
            seeking_.reset();
            audio_.set_state(PlaybackState::Playing);
        }
        retried_load_ = song_load_ + 1; // request_song()'s
        request_song(true);
    }
}

PlaybackState Playback::state() const noexcept {
    return switching_ ? switching_->resume : seeking_ ? seeking_->resume : audio_.state();
}

// A play, pause or stop during a switch or seek is the state it ends in.
bool Playback::set_state(PlaybackState wanted) noexcept {
    if (heading_to() == TrackSource::None) {
        return false;
    }
    end_outage(); // also for a Stop while it's stopped
    if (state() == wanted) {
        return false;
    }
    song_stopped_itself_ = false;
    if (switching_) {
        switching_->resume = wanted;
        switching_->stopped_itself = false;
    } else if (seeking_) {
        seeking_->resume = wanted;
    } else {
        audio_.set_state(wanted);
        if (wanted == PlaybackState::Stopped) {
            // render() rewinds too, but not if Play comes before it has faded out.
            audio_.set_position_frames(0);
        }
    }
    return true;
}

void Playback::tick() {
    // Without a sound card nothing runs render(), so there's nothing to wait for.
    const bool faded = !has_output_ || audio_.quiet();
    if (switching_ && faded) {
        finish_switch();
    } else if (seeking_ && faded) {
        finish_seek();
    }
    if (settling_ && !switching_ && last_press_ && hooks_.now &&
        hooks_.now() - *last_press_ >= kSettleTime) {
        settling_ = false;
        audio_.let_page_write(true);
        song_may_play_on_ = page_may_play_on_;
        page_next_ = next_song_id();
        call(hooks_.request_song, song_id_, song_load_, false);
        call(hooks_.sync_outputs);
    }
    end_song_if_stuck();
    check_connection(); // first, so a try that ran out of time isn't taken for a hung page
    reload_page_if_silent();
    find_similar_if_last();
    top_up_station();
}

// Early, as the page needs the next song well before this one ends to play on into it (#652). Once
// for each load, so songs the user takes out again stay out. A preview means nobody has signed in.
void Playback::find_similar_if_last() {
    if (queue_.has_next() && similar_added_ != song_load_) {
        similar_asked_ = 0; // an answer now is dropped, so ask again if that song goes
    }
    if (!autoplay_ || !station_.empty() || repeat_ != common::RepeatMode::Off ||
        source_ != TrackSource::Catalog || queue_.has_next() || similar_asked_ == song_load_ ||
        switching_ || seeking_ || settling_ || song_needs_reload_ || !song_known() ||
        song_.preview || audio_.state() != PlaybackState::Playing) {
        return;
    }
    similar_asked_ = song_load_;
    call(hooks_.find_similar, song_load_);
}

bool Playback::set_autoplay(bool on) noexcept {
    if (on == autoplay_) {
        return false;
    }
    autoplay_ = on;
    similar_asked_ = 0;
    return true;
}

std::size_t Playback::add_similar(std::span<const std::uint64_t> songs) {
    similar_added_ = song_load_;
    const auto queued = [this](std::uint64_t id) {
        return std::ranges::contains(queue_.items(), id, &common::QueueItem::catalog_id);
    };
    const bool all_queued = std::ranges::all_of(songs, queued);
    std::vector<common::QueueItem> items;
    items.reserve(songs.size());
    for (const std::uint64_t id : songs) {
        if (all_queued ? id != song_id_ : !queued(id)) {
            items.push_back({.catalog_id = id,
                             .source = TrackSource::Catalog,
                             .added_by = common::AddedBy::Autoplay,
                             .reserved = {}});
        }
    }
    if (items.empty() || !queue_.append(items)) {
        return 0;
    }
    refresh_next_song();
    return items.size();
}

CommandStatus Playback::play_station(std::string_view id) {
    if (const CommandStatus ready = ready_for(TrackSource::Catalog); ready != CommandStatus::Ok) {
        return ready;
    }
    call_off_station();
    ask_station(id, std::string{id});
    return CommandStatus::Ok;
}

void Playback::ask_station(std::string_view id, std::optional<std::string> wanted) {
    station_ask_ =
        StationAsk{.number = ++station_number_, .wanted = std::move(wanted), .at = now()};
    call(hooks_.ask_station, id, station_number_);
}

std::size_t Playback::take_station(std::span<const std::uint64_t> songs) {
    if (!station_ask_) {
        return 0;
    }
    std::optional<std::string> wanted = std::move(station_ask_->wanted);
    station_ask_.reset();
    const auto to_come = wanted ? std::span<const common::QueueItem>{}
                                : queue_.items().subspan(std::min(queue_.index(), queue_.size()));
    std::vector<common::QueueItem> items;
    items.reserve(songs.size());
    for (const std::uint64_t id : songs) {
        if (!std::ranges::contains(to_come, id, &common::QueueItem::catalog_id)) {
            items.push_back({.catalog_id = id,
                             .source = TrackSource::Catalog,
                             .added_by = common::AddedBy::Station,
                             .reserved = {}});
        }
    }
    if (!wanted) {
        if (items.empty() || !queue_.append(items)) {
            station_dry_ = song_load_;
            return 0;
        }
        refresh_next_song();
        return items.size();
    }
    if (items.empty() || ready_for(TrackSource::Catalog) != CommandStatus::Ok) {
        call(hooks_.station_done, CommandStatus::Failed);
        return 0;
    }
    station_ = std::move(*wanted);
    station_dry_ = 0;
    queue_.replace(items, 0, shuffle_rng_);
    playing_index_.reset();
    start_switch(queue_.current(), queue_.index());
    call(hooks_.station_done, CommandStatus::Ok);
    return items.size();
}

// One question at a time, and only while it plays, as for autoplay. After an empty answer, not
// before another song loads.
void Playback::top_up_station() {
    if (station_ask_) {
        if (now() - station_ask_->at >= kStationWait) {
            call(hooks_.drop_station, station_ask_->number);
            (void)take_station({});
        }
        return;
    }
    if (station_.empty() || queue_.empty() || switching_ || song_needs_reload_ ||
        station_dry_ == song_load_ || queue_.size() - queue_.index() > kStationAhead ||
        audio_.state() != PlaybackState::Playing) {
        return;
    }
    ask_station(station_, std::nullopt);
}

// The queue goes on without more of the station's songs. One still being asked for isn't affected.
void Playback::stop_station() {
    station_.clear();
    if (station_ask_ && !station_ask_->wanted) {
        drop_station_ask();
    }
}

void Playback::drop_station_ask() {
    const std::uint64_t number = station_ask_->number;
    station_ask_.reset();
    call(hooks_.drop_station, number);
}

// A later press wins over a station still being asked for (#899). That's no failure, so its asker
// hears Ok. A station that plays already goes on.
void Playback::call_off_station() {
    if (station_ask_ && station_ask_->wanted) {
        drop_station_ask();
        call(hooks_.station_done, CommandStatus::Ok);
    }
}

void Playback::end_station() {
    stop_station();
    call_off_station();
}

std::chrono::steady_clock::time_point Playback::now() const {
    return hooks_.now ? hooks_.now() : std::chrono::steady_clock::now();
}

std::chrono::system_clock::time_point Playback::wall_now() const {
    return hooks_.wall_now ? hooks_.wall_now() : std::chrono::system_clock::now();
}

microseconds Playback::spot() const noexcept {
    return seeking_ ? seeking_->to
                    : microseconds{static_cast<std::int64_t>(audio_.position_micros())};
}

void Playback::page_asked() {
    if (!trying_again()) { // or the reason would come and go with every try
        set_problem(PlaybackProblem::None);
    }
    if (!silent_since_) {
        silent_since_ = now();
    }
    if (std::exchange(retried_load_, 0) != song_load_ || !uses_page(source_)) {
        return;
    }
    const microseconds at = resume_from(spot());
    if (at > microseconds::zero()) {
        call(hooks_.seek_page, at);
    }
}

void Playback::page_heard() {
    if (silent_since_) {
        silent_since_ = now();
    }
}

void Playback::set_problem(PlaybackProblem problem) {
    if (problem_ != problem) {
        problem_ = problem;
        call(hooks_.problem_changed);
    }
}

void Playback::song_waits_for_token() {
    if (!trying_again()) {
        set_problem(PlaybackProblem::GettingAccess);
    }
}

void Playback::token_is_fine(bool keyring_opened) {
    switch (problem_) {
    case PlaybackProblem::KeyringLocked:
    case PlaybackProblem::NoKeyring:
        if (keyring_opened) {
            set_problem(PlaybackProblem::None);
        }
        return;
    case PlaybackProblem::NoConnection:
    case PlaybackProblem::ServiceFailed:
    case PlaybackProblem::ClockWrong:
    case PlaybackProblem::AccessRefused:
    case PlaybackProblem::NoToken:
        set_problem(PlaybackProblem::None);
        return;
    case PlaybackProblem::None:
    case PlaybackProblem::GettingAccess:
    case PlaybackProblem::SongFailed:
    case PlaybackProblem::SignInRefused:
        return;
    }
}

// A pending switch or settling presses would make the reload load the song being left.
void Playback::reload_page_if_silent() {
    if (!silent_since_ || switching_ || settling_ || now() - *silent_since_ < kPageSilence) {
        return;
    }
    call(hooks_.page_silent);
    if (song_retried_) {
        wait_for_connection();
    } else {
        retry_song();
    }
}

// A song stuck at its end without am:ended would sit Playing forever (#179). One that waits there
// for sound stops a little short of its length (#810).
void Playback::end_song_if_stuck() {
    const std::uint64_t length = audio_.length_frames();
    const std::uint64_t position = audio_.position_frames();
    const bool at_end = source_ == TrackSource::Catalog && !switching_ && !seeking_ &&
                        !song_needs_reload_ && song_known() && length != 0 && position != 0 &&
                        audio_.state() == PlaybackState::Playing &&
                        position + frames_in(kEndOfSongMargin, audio_.sample_rate_hz()) >= length;
    if (!at_end) {
        at_end_since_.reset();
        return;
    }
    // While the position moves, the song still plays.
    if (!at_end_since_ || position != at_end_position_) {
        at_end_since_ = now();
        at_end_position_ = position;
        return;
    }
    if (now() - *at_end_since_ >= kEndOfSongGrace) {
        at_end_since_.reset();
        move_on(false);
    }
}

void Playback::finish_switch() {
    const Switch done = *switching_;
    switching_.reset();
    source_ = done.to;
    playing_index_ = done.to == TrackSource::None ? std::nullopt : std::optional{done.queue_index};
    song_stopped_itself_ = done.stopped_itself;
    if (done.to == TrackSource::Catalog) {
        song_id_ = done.catalog_id;
        song_ = {};
        song_track_load_ = 0;
        call(hooks_.show_page);
        if (done.stopped_itself) {
            song_needs_reload_ = true;
            silent_since_.reset();
        } else if (done.settle) {
            // The number moves on now, so the old song's events are ignored.
            ++song_load_;
            set_audio_length();
            settling_ = true;
        } else {
            request_song(false);
        }
        if (!settling_) {
            let_page_back_in(done);
        }
    } else if (done.to == TrackSource::Tone) {
        audio_.top_up(sine_);
    }
    if (done.to != TrackSource::Catalog) {
        silent_since_.reset();
    }
    audio_.set_position_frames(0);
    set_audio_length();
    audio_.set_state(done.resume);
    call(hooks_.switched);
}

// Chromium still delivers the old source for about 80 ms, which pops (#329), so let the page back
// in from its first silent packet.
void Playback::let_page_back_in(const Switch& done) noexcept {
    if (done.page_was_sending) {
        audio_.let_page_write_after_silence();
    } else {
        audio_.let_page_write(true);
    }
}

void Playback::finish_seek() {
    const Seek done = *seeking_;
    seeking_.reset();
    if (done.resume == PlaybackState::Stopped) {
        audio_.set_position_frames(0); // as in set_state()
    } else {
        audio_.set_position_frames(frames_in(done.to, audio_.sample_rate_hz()));
        if (source_ == TrackSource::Tone) {
            audio_.top_up(sine_);
        }
    }
    audio_.set_state(done.resume);
    call(hooks_.seeked);
}

void Playback::let_page_play_on(bool on) {
    page_may_play_on_ = on;
    if (on && !song_may_play_on_) {
        song_may_play_on_ = true;
        refresh_next_song();
    }
}

std::uint64_t Playback::next_song_id() const noexcept {
    // With Repeat One this song comes again, and a song queued in the page would play first.
    if (!song_may_play_on_ || !queue_.has_next() || repeat_ == common::RepeatMode::One) {
        return 0;
    }
    const common::QueueItem& next = queue_.at(queue_.index() + 1);
    return next.source == TrackSource::Catalog ? next.catalog_id : 0;
}

void Playback::request_song(bool again) {
    page_lacks_song_ = false;
    ++song_load_;
    if (!trying_again()) {
        set_problem(PlaybackProblem::None);
    }
    set_audio_length();
    song_may_play_on_ = page_may_play_on_;
    page_next_ = next_song_id();
    call(hooks_.request_song, song_id_, song_load_, again);
}

// The reloaded page starts the song at 0 but the audio position didn't move (#382), so seek it
// there too, after the load. That's in page_asked(): the keyring may have to be read before it.
void Playback::retry_song() {
    song_retried_ = true;
    call(hooks_.reload_page);
    silent_since_.reset();
    retried_load_ = song_load_ + 1; // request_song()'s
    request_song(false);
}

void Playback::page_gone() {
    page_lacks_song_ = true;
    silent_since_.reset(); // or the new page is taken for a hung one
}

void Playback::wait_for_connection() {
    if (switching_) {
        return;
    }
    if (!trying_again()) {
        if (state() != PlaybackState::Playing) {
            stop_song(PlaybackProblem::NoConnection);
            return;
        }
        Outage outage = outage_.value_or(Outage{.since = now(), .wall_since = wall_now()});
        outage.at = resume_from(spot());
        stop_song(PlaybackProblem::NoConnection);
        outage_ = outage;
        set_audio_length();
    }
    set_problem(PlaybackProblem::NoConnection); // a good token can have ended it (token_is_fine())
    outage_->trying = false;
    outage_->next_try = now() + kReconnectEvery;
    silent_since_.reset();
}

void Playback::end_outage() noexcept {
    if (outage_ && outage_->trying) {
        silent_since_.reset(); // the page's answer doesn't count any more
    }
    outage_.reset();
}

bool Playback::outage_too_long() const {
    return outage_ && (now() - outage_->since >= kReconnectLimit ||
                       wall_now() - outage_->wall_since >= kReconnectLimit);
}

bool Playback::trying_again() const { return outage_ && outage_->trying && !outage_too_long(); }

// The page is loaded again for each try, as MusicKit may not have loaded either. It's told to stop
// meanwhile, so nothing is heard and clients go on seeing Stopped.
void Playback::check_connection() {
    if (!outage_ || switching_) {
        return;
    }
    if (!song_needs_reload_) { // it plays again
        if (!seeking_ && spot() >= outage_->at + kReconnectedAfter) {
            end_outage();
        }
        return;
    }
    if (outage_too_long()) {
        end_outage();
        return;
    }
    if (!outage_->trying && now() >= outage_->next_try) {
        outage_->trying = true;
        call(hooks_.reload_page);
        request_song(false);
    }
}

void Playback::play_on_after_outage() {
    set_problem(PlaybackProblem::None);
    outage_->trying = false;
    song_needs_reload_ = false;
    song_stopped_itself_ = false;
    refresh_next_song(); // the queue may have changed since the page was asked
    const microseconds whole = length();
    start_seek(whole > microseconds::zero() ? std::min(outage_->at, whole) : outage_->at,
               PlaybackState::Playing);
}

void Playback::stop_song(PlaybackProblem why) {
    if (switching_) {
        return;
    }
    end_outage();
    set_problem(why);
    // The page has no song now, so Play asks again rather than showing Playing at 0:00 (#425).
    song_needs_reload_ = true;
    silent_since_.reset();
    if (state() == PlaybackState::Stopped) {
        return;
    }
    // Drop the seek, so clients hear Stopped once (#175).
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

void Playback::song_ended() { move_on(true); }

// `page_said_so`: the page is well, so it may have gone on to the next song already.
void Playback::move_on(bool page_said_so) {
    std::optional<std::size_t> to;
    if (repeat_ == common::RepeatMode::One && !queue_.empty()) {
        to = queue_.index();
    } else if (queue_.has_next()) {
        to = queue_.index() + 1;
    } else if (repeat_ == common::RepeatMode::All && !queue_.empty()) {
        to = 0;
    }
    if (to && page_said_so && page_plays_on_into(*to) &&
        ready_for(TrackSource::Catalog) == CommandStatus::Ok) {
        play_on_into(*to);
    } else if (!to) {
        stop_song(PlaybackProblem::None);
    } else if (play_item(*to) != CommandStatus::Ok) {
        stop_song();
    }
}

// Whether the page has that song lined up after this one, so MusicKit goes on to it by itself.
bool Playback::page_plays_on_into(std::size_t index) const noexcept {
    return index == queue_.index() + 1 && next_song_id() != 0 && next_song_id() == page_next_ &&
           !switching_ && !seeking_ && !settling_ && audio_.state() == PlaybackState::Playing;
}

// Unlike a switch, the audio isn't stopped: that would cut off the end of the old song, still in
// the ring, and the start of the new one (#652). The page finds the song already playing.
void Playback::play_on_into(std::size_t index) {
    queue_.move_to(index);
    playing_index_ = index;
    song_id_ = queue_.current().catalog_id;
    song_ = {};
    song_track_load_ = 0;
    song_retried_ = false;
    end_outage();
    at_end_since_.reset();
    song_plays_on_ = true;
    request_song(false);
    song_plays_on_ = false;
    audio_.set_position_frames(0);
    call(hooks_.switched);
}

bool Playback::set_repeat(common::RepeatMode mode) {
    const bool changed = repeat_ != mode;
    repeat_ = mode;
    if (changed && similar_added_ != song_load_) {
        similar_asked_ = 0; // an answer that came while repeat was on was dropped
    }
    refresh_next_song();
    return changed;
}

CommandStatus Playback::on_signed_in() {
    sign_in_changed();
    // During a switch the song is asked for at its end, after the page has the new sign-in (#163).
    if (source_ != TrackSource::Catalog || switching_ || song_needs_reload_) {
        return CommandStatus::Ok;
    }
    if (song_known() && !song_.preview) {
        return CommandStatus::Ok;
    }
    // Not something the user asked for, so a quiet stop lasts.
    const bool quiet = std::exchange(started_quiet_, false);
    const CommandStatus status = play_item(queue_.index());
    started_quiet_ = quiet;
    return status;
}

// Whatever Apple had against the sign-in before is over.
void Playback::sign_in_changed() {
    if (problem_ == PlaybackProblem::SignInRefused) {
        set_problem(PlaybackProblem::None);
    }
}

bool Playback::on_signed_out() {
    end_station();
    sign_in_changed();
    if (switching_) {
        if (switching_->to == TrackSource::Catalog &&
            switching_->resume != PlaybackState::Stopped) {
            switching_->resume = PlaybackState::Stopped;
            switching_->stopped_itself = true;
            return true;
        }
        return false;
    }
    if (source_ != TrackSource::Catalog) {
        return false;
    }
    if (song_known() && song_.preview) {
        return false;
    }
    if (settling_) {
        // Play asks for it now, so tick() mustn't too.
        settling_ = false;
        audio_.let_page_write(true);
    }
    if (state() != PlaybackState::Stopped) {
        stop_song(PlaybackProblem::None);
        return true;
    }
    end_outage();
    // MusicKit still holds the full song, so Play must reload it as a preview. song_stopped_itself_
    // stays false so a manual Stop carries over to the next switch.
    song_needs_reload_ = true;
    silent_since_.reset();
    if (seeking_) {
        // So finish_seek() doesn't jump to the full-song target after sign-out.
        seeking_.reset();
        audio_.set_state(PlaybackState::Stopped);
        call(hooks_.stopped_itself);
        return true;
    }
    return false;
}

PageVerdict Playback::judge(const PageEvent& event) const {
    // About no song, so also during a switch.
    if (event.kind == PageEventKind::Station) {
        return asks_station(event.load) ? PageVerdict::TakeStation : PageVerdict::Ignore;
    }
    // During a switch the page still speaks for the old source; after a load is invalidated, its
    // late events must not advance the queue.
    const bool trying = trying_again();
    if (switching_ || (song_needs_reload_ && !trying)) {
        return PageVerdict::Ignore;
    }
    const bool song_plays = source_ == TrackSource::Catalog;
    switch (event.kind) {
    case PageEventKind::Ready:
    case PageEventKind::State:
    case PageEventKind::SignIn:
    case PageEventKind::SignInPage:
    case PageEventKind::UserToken:
    case PageEventKind::Station: // above
        return PageVerdict::Ignore;
    case PageEventKind::Similar:
        // The queue may have changed since they were asked for.
        return song_plays && event.load == song_load_ && autoplay_ &&
                       repeat_ == common::RepeatMode::Off && !queue_.has_next()
                   ? PageVerdict::AddSimilar
                   : PageVerdict::Ignore;
    case PageEventKind::Track:
        // An am:track for an earlier load, even of the same song, is stale (#204).
        return song_plays && event.load != 0 && event.load == song_load_ &&
                       event.track.catalog_id == song_id_
                   ? PageVerdict::TakeTrack
                   : PageVerdict::Ignore;
    case PageEventKind::Ended:
    case PageEventKind::Error:
        // Events for an earlier load are stale (#139). An error about none (0) is followed by the
        // amLoad's own.
        if (!song_plays || event.load == 0 || event.load != song_load_) {
            return PageVerdict::Ignore;
        }
        if (event.kind == PageEventKind::Ended) {
            return trying ? PageVerdict::Ignore : PageVerdict::PlayNext;
        }
        // Skip an unplayable song. Other errors would fail every song, except that one network
        // error may be MusicKit wedged (#373), and the keyring may have a newer token (#765).
        if ((event.error == PageError::Network || event.error == PageError::Token) &&
            !song_retried_) {
            return PageVerdict::Retry;
        }
        if (event.error == PageError::Network) {
            return PageVerdict::WaitForConnection;
        }
        if (trying) {
            return PageVerdict::Stop; // the connection is back, and something else is wrong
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
    if (trying_again()) {
        play_on_after_outage();
    }
}

} // namespace am::daemon
