#pragma once

// What the queue view (views/queue_view.cpp, #359) says, kept apart from the
// drawing so tests can check it without a window (tests/test_queue_text.cpp).
//
// The daemon's queue holds catalog ids, not names (a QueueItem is a
// LoadTrackBody). The names come from what the window has already seen:
// the playlist songs the library opened, the songs a search found, and the
// song the daemon says plays now. KnownSongs keeps a copy of each by catalog
// id; a song it hasn't seen shows its id instead. No lookups of its own.

#include "client/catalog_search.hpp"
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
        }
    }

    // The open playlist's songs. Each page is read once: the library hands out
    // the same shared page until it changes, so this is cheap once a frame.
    void learn(const LibraryState& library) {
        if (library.tracks && library.tracks != tracks_seen_) {
            tracks_seen_ = library.tracks;
            remember(library.tracks->tracks);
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
    }

    [[nodiscard]] const KnownSong* find(std::uint64_t catalog_id) const {
        const auto found = songs_.find(catalog_id);
        return found == songs_.end() ? nullptr : &found->second;
    }

    [[nodiscard]] std::size_t size() const { return songs_.size(); }

  private:
    std::unordered_map<std::uint64_t, KnownSong> songs_;
    // The pages read last. Held, not just compared by address, so a new page
    // made where a freed one was can't be mistaken for it.
    std::shared_ptr<const PlaylistTracksPage> tracks_seen_;
    std::shared_ptr<const SearchPage> search_seen_;
};

// One row of the queue: a name to show, and whether it's a real one.
struct QueueRowText {
    std::string title;
    std::string artist;                // may be empty
    std::uint64_t duration_micros = 0; // 0 when not known
    bool known = false;                // false: `title` is the id, shown dimmed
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
    return {.title = "Apple Music song " + std::to_string(item.catalog_id),
            .artist = {},
            .duration_micros = 0,
            .known = false};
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

// "12 songs", or "Song 3 of 12" with the row that plays.
[[nodiscard]] inline std::string queue_summary(std::size_t count,
                                               std::optional<std::size_t> current) {
    if (count == 0) {
        return "Nothing in the queue";
    }
    if (current) {
        return "Song " + std::to_string(*current + 1) + " of " + std::to_string(count);
    }
    return std::to_string(count) + (count == 1 ? " song" : " songs");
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
