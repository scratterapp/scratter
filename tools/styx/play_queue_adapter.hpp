#pragma once

// Drives the daemon's Playback with the actions PlayQueue.lean makes up, and reports what a client
// and the player page would see. Playback rather than PlayQueue alone, as the repeat mode, Next and
// Previous live there.

#include "play_queue_contract.hpp"

#include "common/ipc_messages.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/sine_generator.hpp"
#include "daemon/cef_host/page_events.hpp"
#include "daemon/playback.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <ranges>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace am::styx_check {

namespace spec = styx::play_queue;

class PlaybackAdapter {
  public:
    [[nodiscard]] static std::expected<PlaybackAdapter, std::monostate>
    create(const spec::Config& config) {
        return PlaybackAdapter{config.settlesAtOnce};
    }

    [[nodiscard]] std::optional<spec::Picked> step(const spec::Op& op) { return daemon_->step(op); }

    [[nodiscard]] spec::Observable observe() const { return daemon_->observe(); }

    [[nodiscard]] bool check_invariants() const { return daemon_->nothing_left_over(); }

  private:
    using Status = common::CommandStatus;
    using PlayState = common::PlaybackState;

    static constexpr std::uint32_t kRate = 48000;
    static constexpr std::size_t kFramesPerMs = kRate / 1000;

    template <typename... Ts> struct Overloaded : Ts... {
        using Ts::operator()...;
    };

    // Playback's hooks point back in here, so it stays where it was made.
    class Daemon {
      public:
        explicit Daemon(bool settles_at_once)
            : settles_at_once_(settles_at_once), settled_(settles_at_once),
              playback_(*audio_, sine_, {.first = common::TrackSource::None}, hooks()) {
            settle();
        }

        std::optional<spec::Picked> step(const spec::Op& op) {
            bool picks = false;
            const PlayState before = playback_.state();
            bool settle_now = settles_at_once_;
            const Overloaded run{
                [&](const spec::OpNext&) { return playback_.press_next().status; },
                [&](const spec::OpPrevious&) { return playback_.press_previous(); },
                [&](const spec::OpPlay&) { return set_state(PlayState::Playing); },
                [&](const spec::OpPause&) { return set_state(PlayState::Paused); },
                [&](const spec::OpStop&) { return set_state(PlayState::Stopped); },
                [&](const spec::OpLoad& load) {
                    picks = true;
                    return playback_.load(item(load.song));
                },
                [&](const spec::OpAppend& append) { return playback_.append(items(append.songs)); },
                [&](const spec::OpPlayNext& next) {
                    return playback_.play_next(items(next.songs));
                },
                [&](const spec::OpReplace& replace) {
                    picks = true;
                    common::QueueList list{.items = items(replace.songs)};
                    list.current_index =
                        static_cast<std::uint32_t>(replace.current % list.items.size());
                    return playback_.replace(list);
                },
                [&](const spec::OpEdit& edit) {
                    return this->edit(edit.e, playback_.queue().revision());
                },
                [&](const spec::OpStaleEdit& edit) {
                    return this->edit(edit.e, playback_.queue().revision() - 1);
                },
                [&](const spec::OpSetShuffle& shuffle) {
                    picks = true;
                    std::ignore = playback_.set_shuffle(shuffle.on);
                    return Status::Ok;
                },
                [&](const spec::OpSetRepeat& repeat) {
                    std::ignore = playback_.set_repeat(repeat_mode(repeat.mode));
                    return Status::Ok;
                },
                [&](const spec::OpEnded&) {
                    settle();
                    song_ended();
                    return Status::Ok;
                },
                [&](const spec::OpElapse& elapse) {
                    settle();
                    if (playback_.state() == PlayState::Playing) {
                        audio_->set_position_frames(audio_->position_frames() +
                                                    elapse.ms * kFramesPerMs);
                        page_ms_ += elapse.ms;
                    }
                    return Status::Ok;
                },
                [&](const spec::OpBrowser& browser) {
                    browser_works_ = browser.works;
                    return Status::Ok;
                },
                [&](const spec::OpSettle&) {
                    settle_now = true;
                    return Status::Ok;
                },
                [&](const spec::OpFill& fill) { return this->fill(fill.room); },
            };
            status_ = std::visit(run, op);
            fade_out();
            if (settle_now) {
                settle();
            }
            settled_ = settle_now;
            // The docs don't say if Previous fails while the browser won't start, but neither
            // answer plays, pauses or stops anything.
            if (std::holds_alternative<spec::OpPrevious>(op) && !browser_works_ &&
                playback_.state() != before) {
                sound_ = false;
            }
            if (playback_.state() == PlayState::Stopped) {
                page_ms_ = 0; // a stopped page starts its song over
            }
            if (!picks) {
                return std::nullopt;
            }
            return spec::Picked{.order = order(), .revision = playback_.queue().revision()};
        }

        [[nodiscard]] spec::Observable observe() const {
            spec::Observable seen{};
            seen.status = std::bit_cast<spec::Status>(status_);
            seen.play = play();
            seen.index = index();
            seen.revision = playback_.queue().revision();
            seen.shuffle = playback_.shuffled();
            seen.repeatMode = std::bit_cast<spec::Repeat>(playback_.repeat());
            seen.nextSong = song(playback_.next_song_id());
            seen.items = order();
            if (settled_) {
                seen.track = track();
            }
            return seen;
        }

        // Whatever the spec allows, a settled daemon has no switch left over.
        [[nodiscard]] bool nothing_left_over() const {
            return sound_ && (!settled_ ||
                              (!playback_.switching() && !playback_.seeking() && page_follows()));
        }

      private:
        // The page plays from where the daemon says the song is, so a restart has to reach it.
        [[nodiscard]] bool page_follows() const {
            return playback_.state() != PlayState::Playing || page_song_ == 0 ||
                   page_ms_ == static_cast<std::int64_t>(audio_->position_frames() / kFramesPerMs);
        }

        daemon::PlaybackHooks hooks() {
            daemon::PlaybackHooks hooks;
            hooks.prepare_page = [this](common::TrackSource) {
                return browser_works_ ? Status::Ok : Status::Failed;
            };
            hooks.request_song = [this](std::uint64_t id, std::uint64_t, bool) {
                page_song_ = id;
                page_next_ = playback_.next_song_id();
                page_answers_ = true;
                page_ms_ = 0;
            };
            hooks.seek_page = [this](std::chrono::microseconds to) {
                page_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(to).count();
            };
            hooks.next_song_changed = [this](std::uint64_t id) { page_next_ = id; };
            return hooks;
        }

        // QueueItem::reserved is zero on the wire and Playback only copies it, so it can carry the
        // number the spec tells two items of the same song apart by.
        [[nodiscard]] common::QueueItem item(spec::Song song) {
            common::QueueItem item{.catalog_id = static_cast<std::uint64_t>(song) + 1,
                                   .source = common::TrackSource::Catalog,
                                   .reserved = {}};
            const auto number = std::bit_cast<std::array<std::uint8_t, 4>>(next_number_++);
            std::ranges::copy(number, item.reserved.begin());
            return item;
        }

        [[nodiscard]] std::vector<common::QueueItem> items(const spec::Songs& songs) {
            std::vector<common::QueueItem> made;
            made.reserve(songs.list.size());
            for (const spec::Song song : songs.list) {
                made.push_back(item(song));
            }
            return made;
        }

        [[nodiscard]] std::vector<spec::Item> order() const {
            std::vector<spec::Item> seen;
            seen.reserve(playback_.queue().size());
            for (const common::QueueItem& queued : playback_.queue().items()) {
                std::array<std::uint8_t, 4> number{};
                std::ranges::copy(queued.reserved | std::views::take(4), number.begin());
                seen.push_back({.number = std::bit_cast<std::uint32_t>(number),
                                .song = static_cast<spec::Song>(queued.catalog_id - 1)});
            }
            return seen;
        }

        [[nodiscard]] std::uint32_t index() const {
            return static_cast<std::uint32_t>(playback_.queue().index());
        }

        [[nodiscard]] static std::uint8_t song(std::uint64_t id) {
            return static_cast<std::uint8_t>(id);
        }

        [[nodiscard]] spec::Play play() const {
            switch (playback_.state()) {
            case PlayState::Playing:
                return spec::Play::playing;
            case PlayState::Paused:
                return spec::Play::paused;
            default:
                return spec::Play::stopped;
            }
        }

        [[nodiscard]] static common::RepeatMode repeat_mode(spec::Repeat mode) {
            return std::bit_cast<common::RepeatMode>(mode);
        }

        [[nodiscard]] spec::Track track() const {
            const auto announced = playback_.current_track();
            spec::Track track{};
            track.song = song(announced.catalog_id);
            track.index = announced.queue_index;
            if (play() != spec::Play::stopped) {
                track.position = static_cast<std::uint32_t>(audio_->position_micros() / 1000);
            }
            if (play() == spec::Play::playing) {
                track.pageSong = song(page_song_);
                track.pageNext = song(page_next_);
            }
            return track;
        }

        [[nodiscard]] std::size_t place(const spec::Place& place) const {
            const std::size_t size = playback_.queue().size();
            const Overloaded find{
                [](const spec::PlaceFront& front) { return std::size_t{front.n}; },
                [&](const spec::PlaceCurrent&) {
                    return size == 0 ? 0 : playback_.queue().index();
                },
                [&](const spec::PlaceBack& back) { return size > back.n ? size - 1 - back.n : 0; },
                [&](const spec::PlacePast& past) { return size + past.n; },
            };
            return std::visit(find, place);
        }

        [[nodiscard]] Status edit(const spec::Edit& edit, std::uint32_t revision) {
            const Overloaded run{
                [&](const spec::EditRemove& remove) {
                    return playback_.remove(place(remove.place), revision);
                },
                [&](const spec::EditJump& jump) {
                    return playback_.play_from_queue(place(jump.place), revision);
                },
                [&](const spec::EditMove& move) {
                    return playback_.move_item(place(move.source), place(move.target), revision);
                },
            };
            return std::visit(run, edit);
        }

        [[nodiscard]] Status fill(std::size_t room) {
            const std::size_t taken = playback_.queue().size() + room;
            if (taken >= common::kMaxQueueItems) {
                return Status::Ok;
            }
            std::vector<common::QueueItem> made;
            made.reserve(common::kMaxQueueItems - taken);
            while (made.size() < common::kMaxQueueItems - taken) {
                made.push_back(item(spec::Song::a));
            }
            return playback_.append(made);
        }

        [[nodiscard]] Status set_state(PlayState state) {
            if (playback_.set_state(state)) {
                playback_.after_state_change();
            }
            return Status::Ok;
        }

        // As main_daemon.cpp does with an am:ended.
        void song_ended() {
            if (playback_.state() != PlayState::Playing) {
                return;
            }
            daemon::PageEvent event;
            event.kind = daemon::PageEventKind::Ended;
            // One from the song before comes too late to count (#139).
            event.load = playback_.song_load() - 1;
            if (playback_.judge(event) != daemon::PageVerdict::Ignore) {
                sound_ = false;
            }
            event.load = playback_.song_load();
            if (playback_.judge(event) == daemon::PageVerdict::PlayNext) {
                playback_.song_ended();
            }
        }

        // The sound card goes on asking for sound, which is what ends a fade-out.
        void fade_out() {
            std::array<float, std::size_t{16} * audio::AudioPath::kChannels> out{};
            audio_->render(out);
        }

        void settle() {
            fade_out();
            playback_.tick();
            if (page_answers_) {
                page_answers_ = false;
                daemon::PageTrack track;
                track.catalog_id = page_song_;
                track.duration = std::chrono::hours{1};
                playback_.take_song(std::move(track));
            }
            fade_out();
        }

        bool settles_at_once_;
        bool settled_;
        bool browser_works_ = true;
        bool sound_ = true;
        Status status_ = Status::Ok;
        std::uint32_t next_number_ = 1;
        std::uint64_t page_song_ = 0;
        std::uint64_t page_next_ = 0;
        std::int64_t page_ms_ = 0;
        bool page_answers_ = false;
        std::unique_ptr<audio::AudioPath> audio_ = std::make_unique<audio::AudioPath>(kRate);
        audio::SineGenerator sine_{kRate};
        daemon::Playback playback_;
    };

    explicit PlaybackAdapter(bool settles_at_once)
        : daemon_(std::make_unique<Daemon>(settles_at_once)) {}

    std::unique_ptr<Daemon> daemon_;
};

} // namespace am::styx_check
