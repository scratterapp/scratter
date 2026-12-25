#pragma once

// What the queue view (views/queue_view.cpp, #359) says, kept apart from the
// drawing so tests can check it without a window (tests/test_queue_text.cpp).
//
// The daemon's queue holds catalog ids, not names (a QueueItem is a
// LoadTrackBody). The names come from what the window has already seen:
// the playlist songs the library opened, the songs a search found, and the
// song the daemon says plays now. KnownSongs keeps a copy of each by catalog
// id. A song it hasn't seen is looked up in the catalog (CatalogSearch::
// lookup_songs, #379) and shows "…" until the answer, then "Unknown song" if
// the catalog has none. The raw id is never shown.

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
    // Keeps the name of each song with a catalog id and a title. A song seen
    // again replaces what was kept, with the newer words.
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

    // The open playlist's songs. Each page is read once: the library hands out
    // the same shared page until it changes, so this is cheap once a frame.
    void learn(const LibraryState& library) {
        if (library.tracks && library.tracks != tracks_seen_) {
            tracks_seen_ = library.tracks;
            remember(library.tracks->tracks);
        }
        // And what was last played from the Home page.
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

    // The newest search's songs, the same way.
    void learn(const SearchState& search) {
        if (search.page && search.page != search_seen_) {
            search_seen_ = search.page;
            remember(search.page->results.songs);
        }
    }

    // The song that plays now, as the daemon named it, so a queue someone
    // else made (amctl, another window) fills in as it plays.
    void learn(const DaemonState& state) {
        if (!state.has_track || state.track_source != common::TrackSource::Catalog ||
            state.track_catalog_id == 0 || state.track_title.empty()) {
            return;
        }
        const auto found = songs_.find(state.track_catalog_id);
        if (found != songs_.end() && found->second.title == state.track_title &&
            found->second.artist == state.track_artist &&
            found->second.duration_micros == state.track_duration_micros) {
            return; // the usual case, every frame: nothing new
        }
        songs_.insert_or_assign(state.track_catalog_id,
                                KnownSong{.title = state.track_title,
                                          .artist = state.track_artist,
                                          .duration_micros = state.track_duration_micros});
        ++changes_;
    }

    // What the catalog lookups (CatalogSearch::lookup_songs) came to: a song
    // found is remembered; one not found is noted as unknown, so the queue
    // says "Unknown song" and nothing asks again.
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

    // Another store is asked from now on, which may have what the last hadn't.
    void forget_unknown() { unknown_.clear(); }

    // Whether a lookup came back without a name for this id.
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
    // The pages read last. Held, not just compared by address, so a new page
    // made where a freed one was can't be mistaken for it.
    std::shared_ptr<const PlaylistTracksPage> tracks_seen_;
    std::shared_ptr<const PlaylistTracksPage> item_songs_seen_;
    std::shared_ptr<const PlaylistTracksPage> shown_songs_seen_;
    std::shared_ptr<const SearchPage> search_seen_;
};

// One row of the queue: a name to show, and whether it's a real one.
struct QueueRowText {
    std::string title;
    std::string artist;                // may be empty
    std::uint64_t duration_micros = 0; // 0 when not known
    bool known = false;                // false: `title` is a placeholder, shown dimmed
};

[[nodiscard]] inline QueueRowText queue_row_text(const common::QueueItem& item,
                                                 const KnownSongs& known) {
    if (item.source != common::TrackSource::Catalog) {
        // The daemon's own test sources, which amctl and the tests queue.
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
    // Never the id: "…" while the name is on its way, "Unknown song" when the
    // catalog had none (or the id can't be looked up).
    const bool unknown = item.catalog_id == 0 || known.is_unknown(item.catalog_id);
    return {.title = unknown ? "Unknown song" : "\xE2\x80\xA6",
            .artist = {},
            .duration_micros = 0,
            .known = false};
}

// Whether the queue should ask the catalog for this row's name: a catalog
// song nothing has named yet, and no lookup has answered for.
[[nodiscard]] inline bool needs_name_lookup(const common::QueueItem& item,
                                            const KnownSongs& known) {
    return item.source == common::TrackSource::Catalog && item.catalog_id != 0 &&
           known.find(item.catalog_id) == nullptr && !known.is_unknown(item.catalog_id);
}

// The row of `list` that plays now. The track's queue_index (TrackChangedEvent)
// is the live one, moved by Next, Previous and songs ending, but it counts in
// the queue at the revision it arrived with (track_queue_revision): on a list
// of another revision (still behind, or just replaced and ahead of the new
// TrackChangedEvent), or while a switch is under way (kNoQueueIndex), the
// list's own current_index stands in. Nothing for an empty queue.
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

// "12 songs", or "Song 3 of 12" with the row that plays, and then how long they
// all are when that's known: "Song 3 of 12 · 44 minutes".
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

// The queue holds at most kMaxQueueItems, all one QueueListEvent can carry; a
// longer playlist is cut to that many around the song it starts from
// (build_playlist_queue() in library.hpp). A full queue says so. Empty
// otherwise.
[[nodiscard]] inline std::string queue_cut_note(std::size_t count) {
    if (count < common::kMaxQueueItems) {
        return {};
    }
    return "The queue holds " + std::to_string(common::kMaxQueueItems) +
           " songs at most, so a longer playlist plays only that many around the song it "
           "started from.";
}

} // namespace am::client
