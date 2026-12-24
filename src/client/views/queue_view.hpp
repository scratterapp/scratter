#pragma once

// The queue panel (#359): the songs in the daemon's play queue, the one that
// plays lit up, and what comes after it. The library view draws it down the
// right of the window, beside the playlist or search in the middle, while the
// player bar's queue button is on (#376).
//
// The daemon link fetches the queue by itself (client/queue_fetch.hpp) into
// DaemonState::queue_list; this only draws it. The queue holds catalog ids,
// so the names come from the songs the window has seen in the library and
// the search, and from what the daemon says plays (client/queue_text.hpp). A
// song none of those named is looked up in the catalog, off the UI thread
// (CatalogSearch::lookup_songs, #379): the rows on screen first, then the rest
// of the queue, each id once. Until the answer it shows "…", never the id.
//
// Only the rows on screen are laid out (ImGuiListClipper), so a full queue of
// 4095 costs the same per frame as one of ten. When the song that plays moves
// out of sight (Next, Previous, a song ending), the list scrolls to it.
// Reordering and removing songs come later.

#include "client/catalog_search.hpp"
#include "client/queue_text.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"

#include <cstddef>
#include <memory>
#include <optional>

namespace am::client {

class QueueView {
  public:
    // `library` and `search`, when there are some, must outlive the view:
    // the songs they've loaded give the queue its names.
    explicit QueueView(const UserLibrary* library = nullptr, CatalogSearch* search = nullptr)
        : library_(library), search_(search) {}

    // Takes note of the names the library, the search and the daemon have now.
    // Call once a frame, whichever view is shown, so a playlist opened and
    // left before the queue is looked at still names its songs. draw() calls
    // it too.
    void follow(const DaemonState& state);

    // Draws into the current ImGui window, from the cursor down. Call between
    // ImGui::NewFrame() and ImGui::Render(), while connected. Returns the row
    // that was clicked to play now, for the caller to send (the library view
    // sends ReplaceQueue with the same items, #376). Nothing for a click on the
    // song that plays already, nor while the list shown is a revision behind
    // the daemon's queue: it's not the queue the daemon has now.
    [[nodiscard]] std::optional<std::size_t> draw(const Fonts& fonts, const DaemonState& state);

    // Scrolls to the song that plays at the next draw(): the library view
    // calls it when the pane is opened.
    void scroll_to_current() { scroll_to_current_ = true; }

    // For the tests: the names known so far, and the row lit at the last draw().
    [[nodiscard]] const KnownSongs& known() const { return known_; }
    [[nodiscard]] std::optional<std::size_t> current_row() const { return shown_current_; }

  private:
    const UserLibrary* library_ = nullptr;
    CatalogSearch* search_ = nullptr;
    std::shared_ptr<const common::QueueList> asked_list_; // the list whose names were all asked for
    KnownSongs known_;
    std::uint64_t store_changes_ = 0;          // the search's, when known_ last followed it
    std::optional<std::size_t> shown_current_; // the row that played at the last draw()
    bool scroll_to_current_ = true;
};

} // namespace am::client
