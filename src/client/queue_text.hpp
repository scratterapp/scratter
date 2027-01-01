#pragma once

#include "client/catalog_search.hpp"
#include "client/library.hpp"
#include "client/now_playing_text.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"
#include "common/ipc_messages.hpp"
#include "net/catalog_parser.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace am::client {

struct KnownSong {
    std::string title;
    std::string artist;
    std::uint64_t duration_micros = 0;
};

class KnownSongs {
  public:
    void remember(std::span<const net::Song> songs) {
        for (const net::Song& song : songs) {
            if (song.catalog_id == 0 || song.title.empty()) {
                continue;
            }
            songs_.insert_or_assign(song.catalog_id,
                                    KnownSong{.title = std::string{song.title},
                                              .artist = std::string{song.artist},
                                              .duration_micros = song.duration_micros});
            ++changes_;
        }
    }

    void learn(const LibraryState& library) {
        if (library.tracks && library.tracks != tracks_seen_) {
            tracks_seen_ = library.tracks;
            remember(library.tracks->tracks);
        }
        if (library.item_songs.songs && library.item_songs.songs != item_songs_seen_) {
            item_songs_seen_ = library.item_songs.songs;
            remember(library.item_songs.songs->tracks);
        }
        // And the album whose page is open.
        if (library.shown_songs.songs && library.shown_songs.songs != shown_songs_seen_) {
            shown_songs_seen_ = library.shown_songs.songs;
            remember(library.shown_songs.songs->tracks);
        }
    }

    void learn(const SearchState& search) {
        if (search.page && search.page != search_seen_) {
            search_seen_ = search.page;
            remember(search.page->results.songs);
        }
    }

    void learn(const DaemonState& state) {
        if (!state.has_track || state.track_source != common::TrackSource::Catalog ||
            state.track_catalog_id == 0 || state.track_title.empty()) {
            return;
        }
        const auto found = songs_.find(state.track_catalog_id);
        // name_unloaded_song() gives a state the name without the length.
        const std::uint64_t duration = state.track_duration_micros == 0 && found != songs_.end()
                                           ? found->second.duration_micros
                                           : state.track_duration_micros;
        if (found != songs_.end() && found->second.title == state.track_title &&
            found->second.artist == state.track_artist &&
            found->second.duration_micros == duration) {
            return;
        }
        songs_.insert_or_assign(state.track_catalog_id, KnownSong{.title = state.track_title,
                                                                  .artist = state.track_artist,
                                                                  .duration_micros = duration});
        ++changes_;
    }

    void learn(std::span<const LookedUpSong> looked_up) {
        for (const LookedUpSong& song : looked_up) {
            if (song.found && !song.title.empty()) {
                songs_.insert_or_assign(song.catalog_id,
                                        KnownSong{.title = song.title,
                                                  .artist = song.artist,
                                                  .duration_micros = song.duration_micros});
                ++changes_;
            } else if (song.catalog_id != 0) {
                unknown_.insert(song.catalog_id);
            }
        }
    }

    void forget_unknown() { unknown_.clear(); }

    [[nodiscard]] bool is_unknown(std::uint64_t catalog_id) const {
        return unknown_.contains(catalog_id) && !songs_.contains(catalog_id);
    }

    [[nodiscard]] const KnownSong* find(std::uint64_t catalog_id) const {
        const auto found = songs_.find(catalog_id);
        return found == songs_.end() ? nullptr : &found->second;
    }

    [[nodiscard]] std::size_t size() const { return songs_.size(); }
    // Goes up whenever a song is remembered, new or again.
    [[nodiscard]] std::uint64_t changes() const { return changes_; }

  private:
    std::uint64_t changes_ = 0;
    std::unordered_map<std::uint64_t, KnownSong> songs_;
    std::unordered_set<std::uint64_t> unknown_;
    // Held, not just compared by address, so a new page at a freed one's address can't be mistaken
    // for it.
    std::shared_ptr<const PlaylistTracksPage> tracks_seen_;
    std::shared_ptr<const PlaylistTracksPage> item_songs_seen_;
    std::shared_ptr<const PlaylistTracksPage> shown_songs_seen_;
    std::shared_ptr<const SearchPage> search_seen_;
};

// The daemon only has a song's name once its page has loaded it, and a queue
// that's stopped doesn't load one until Play (#632). Until then `state` gets the
// name the queue shows. Not the length: there's nothing to seek in yet.
inline void name_unloaded_song(DaemonState& state, const KnownSongs& known) {
    if (!state.has_track || state.track_source != common::TrackSource::Catalog ||
        !state.track_title.empty()) {
        return;
    }
    if (const KnownSong* song = known.find(state.track_catalog_id)) {
        state.track_title = song->title;
        state.track_artist = song->artist;
    }
}

struct QueueRowText {
    std::string title;
    std::string artist;
    std::uint64_t duration_micros = 0;
    bool known = false;
};

[[nodiscard]] inline QueueRowText queue_row_text(const common::QueueItem& item,
                                                 const KnownSongs& known) {
    if (item.source != common::TrackSource::Catalog) {
        return {.title = source_label(item.source),
                .artist = "Test source",
                .duration_micros = 0,
                .known = true};
    }
    if (const KnownSong* song = known.find(item.catalog_id)) {
        return {.title = song->title,
                .artist = song->artist,
                .duration_micros = song->duration_micros,
                .known = true};
    }
    const bool unknown = item.catalog_id == 0 || known.is_unknown(item.catalog_id);
    return {.title = unknown ? "Unknown song" : "\xE2\x80\xA6",
            .artist = {},
            .duration_micros = 0,
            .known = false};
}

[[nodiscard]] inline bool needs_name_lookup(const common::QueueItem& item,
                                            const KnownSongs& known) {
    return item.source == common::TrackSource::Catalog && item.catalog_id != 0 &&
           known.find(item.catalog_id) == nullptr && !known.is_unknown(item.catalog_id);
}

// track_queue_index only counts in the list of revision track_queue_revision; otherwise use the
// list's own current_index.
[[nodiscard]] inline std::optional<std::size_t> current_queue_row(const common::QueueList& list,
                                                                  const DaemonState& state) {
    const bool list_is_newest = state.has_queue && list.revision == state.queue_revision &&
                                list.revision == state.track_queue_revision;
    if (list_is_newest && state.has_track && state.track_queue_index != common::kNoQueueIndex &&
        state.track_queue_index < list.items.size()) {
        return state.track_queue_index;
    }
    if (list.current_index < list.items.size()) {
        return list.current_index;
    }
    return std::nullopt;
}

// The song after the one that plays, or null at the end, or while the list isn't the queue the
// daemon has.
[[nodiscard]] inline const common::QueueItem* next_in_queue(const DaemonState& state) {
    if (!state.queue_list || !state.has_queue ||
        state.queue_list->revision != state.queue_revision) {
        return nullptr;
    }
    const auto& items = state.queue_list->items;
    const std::optional<std::size_t> current = current_queue_row(*state.queue_list, state);
    return current && *current + 1 < items.size() ? &items[*current + 1] : nullptr;
}

// How long all of `list` plays, or nothing while the length of any song in it
// isn't known (#639).
[[nodiscard]] inline std::optional<std::uint64_t> queue_length(const common::QueueList& list,
                                                               const KnownSongs& known) {
    std::uint64_t micros = 0;
    for (const common::QueueItem& item : list.items) {
        const KnownSong* song =
            item.source == common::TrackSource::Catalog ? known.find(item.catalog_id) : nullptr;
        if (song == nullptr || song->duration_micros == 0) {
            return std::nullopt;
        }
        micros += song->duration_micros;
    }
    return micros;
}

// The headings between the queue's rows (#469): one over the songs autoplay or a station added at
// the end, and one over what the user added after those. Such songs further up get none: the user
// played or moved something in behind them, so they're part of the queue like any other.
//
// A heading is as tall as a row, so the pane counts in lines: rows and headings together.
struct QueueHeadings {
    std::optional<std::size_t> added; // the row right under it
    std::optional<std::size_t> yours;
    bool station = false; // `added` is a station's, not autoplay's

    bool operator==(const QueueHeadings&) const = default;

    [[nodiscard]] std::size_t line_of(std::size_t row) const {
        return row + std::size_t{added && *added <= row} + std::size_t{yours && *yours <= row};
    }
    [[nodiscard]] std::size_t count() const {
        return std::size_t{added.has_value()} + std::size_t{yours.has_value()};
    }
    // The row on a line, or the one under it if it's a heading.
    [[nodiscard]] std::size_t row_at(std::size_t line) const {
        std::size_t row = line;
        if (added && line > *added) {
            --row;
        }
        if (yours && row > *yours) {
            --row;
        }
        return row;
    }
    [[nodiscard]] bool heading_at(std::size_t line) const { return line_of(row_at(line)) != line; }
};

[[nodiscard]] inline QueueHeadings queue_headings(const common::QueueList& list) {
    using common::AddedBy;
    std::size_t end = list.items.size();
    while (end > 0 && list.items[end - 1].added_by == AddedBy::User) {
        --end;
    }
    if (end == 0) {
        return {};
    }
    const AddedBy who = list.items[end - 1].added_by;
    std::size_t first = end - 1;
    while (first > 0 && list.items[first - 1].added_by == who) {
        --first;
    }
    QueueHeadings headings{.added = first, .yours = {}, .station = who == AddedBy::Station};
    if (end < list.items.size()) {
        headings.yours = end;
    }
    return headings;
}

[[nodiscard]] inline std::string queue_summary(std::size_t count,
                                               std::optional<std::size_t> current,
                                               std::optional<std::uint64_t> length = {}) {
    if (count == 0) {
        return "Nothing in the queue";
    }
    std::string text = current
                           ? "Song " + std::to_string(*current + 1) + " of " + std::to_string(count)
                           : std::to_string(count) + (count == 1 ? " song" : " songs");
    if (length) {
        text += " \xC2\xB7 " + total_length_text(*length); // ·
    }
    return text;
}

[[nodiscard]] inline std::string queue_cut_note(std::size_t count) {
    if (count < common::kMaxQueueItems) {
        return {};
    }
    return "The queue holds " + std::to_string(common::kMaxQueueItems) +
           " songs at most, so a longer playlist plays only that many around the song it "
           "started from.";
}

} // namespace am::client
