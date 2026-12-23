#pragma once

// The search pane (issue #128): a search box, then the songs and albums the
// Apple Music catalog has for it. The library view draws it in its middle
// pane while "Search" is open in the side bar.
//
// The search itself runs off the window's thread (client/catalog_search.hpp);
// this only hands it the words and draws the newest state. Clicking a song
// sends LoadTrack with TrackSource::Catalog and the song's catalog id, the
// request `amctl load song ID` makes, and the daemon's answer shows under the
// search box (until a newer command's answer overtakes it): Ok once it starts
// the song, NotSupported from a daemon built without CEF, Failed when it
// couldn't start CEF. The page can still fail to play the song after the Ok;
// that stops playback, not this answer.
//
// With the search box empty it lists the last searches instead (#483): a click
// on one searches for it again, and each can be removed. main_client.cpp loads
// and saves them (client/recent_searches.hpp).

#include "client/catalog_search.hpp"
#include "client/daemon_link.hpp"
#include "client/recent_searches.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace am::client {

class CoverArt;

class SearchView {
  public:
    // `search`, and `covers` when there are some, must outlive the view.
    // Without covers every row gets the gradient stand-in.
    explicit SearchView(CatalogSearch& search, CoverArt* covers = nullptr)
        : search_(search), covers_(covers) {}

    // Draws into the current ImGui window, from the cursor down. Call between
    // ImGui::NewFrame() and ImGui::Render().
    void draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link);

    // Puts the keyboard in the search box at the next draw(): the library
    // view calls it when Search is opened.
    void focus_box() { focus_box_ = true; }

    // The last searches: as saved, and as they are now.
    void set_recent(RecentSearches recent) { recent_ = std::move(recent); }
    [[nodiscard]] const RecentSearches& recent() const { return recent_; }

    // Clears them when nobody is signed in any more, also when that's so from
    // the start: whoever made them may have signed out with the window closed.
    // The ones made while signed out stay until then. Call with every new
    // state, drawn or not.
    void follow_sign_in(const DaemonState& state);

    // Clears them now: Sign out was pressed, and the window may be closed
    // before the daemon has done it.
    void clear_recent() { recent_.clear(); }

    // The catalog id of the song clicked last, for the tests. Empty again
    // when a newer command's answer came before the song's was seen.
    [[nodiscard]] std::optional<std::uint64_t> asked_for() const { return asked_song_; }

  private:
    void search_for(std::string_view term);
    void draw_recent(const Fonts& fonts);
    void draw_songs(const SearchPage& page, DaemonLink& link);
    void draw_albums(const SearchPage& page);

    CatalogSearch& search_;
    CoverArt* covers_ = nullptr;
    std::array<char, 256> box_{}; // the search box's words, as ImGui wants them
    bool focus_box_ = false;
    RecentSearches recent_;
    bool signed_out_ = false; // and cleared for it

    // The song clicked last: its row in the page of search number
    // `asked_search_` (lit while that page is shown), its title and catalog
    // id, and the daemon's answer.
    std::uint64_t asked_search_ = 0;
    std::optional<std::size_t> asked_row_;
    std::string asked_title_;
    std::optional<std::uint64_t> asked_song_;
    RequestId asked_request_ = 0;
    std::optional<CommandOutcome> asked_outcome_;
};

} // namespace am::client
