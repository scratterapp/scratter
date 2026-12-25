#pragma once

// The search pane (issue #128): a search box, then the songs, albums and
// playlists the Apple Music catalog has for it. The library view draws it in its middle
// pane while "Search" is open in the side bar.
//
// The search itself runs off the window's thread (client/catalog_search.hpp);
// this only hands it the words and draws the newest state. Clicking a song
// sends LoadTrack with TrackSource::Catalog and the song's catalog id, the
// request `amctl load song ID` makes, and the daemon's answer shows under the
// search box (until a newer command's answer overtakes it): Ok once it starts
// the song, NotSupported from a daemon built without CEF, Failed when it
// couldn't start CEF. The page can still fail to play the song after the Ok;
// that stops playback, not this answer. A right-click opens the song's menu
// (views/song_menu.hpp).
//
// With the search box empty it lists the last searches instead (#483): a click
// on one searches for it again, and each can be removed. main_client.cpp loads
// and saves them (client/recent_searches.hpp).

#include "client/catalog_search.hpp"
#include "client/daemon_link.hpp"
#include "client/item_player.hpp"
#include "client/recent_searches.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/song_menu.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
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
    // `menu` is the one a right-click on a song opens. `problem` is why the last
    // album or playlist played here didn't start, or empty.
    void draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link, SongMenu& menu,
              std::string_view problem = {});

    // Lets a click on an album or a playlist play it, with its songs from `library`, which
    // must outlive the view.
    void set_library(UserLibrary& library) {
        library_ = &library;
        player_.emplace(library);
    }

    // The album or playlist clicked, once its songs are here. Call often, also while
    // the search isn't shown. Each click comes out once. `shuffle` as in ItemPlayer::take().
    [[nodiscard]] std::optional<ItemPlayer::Play> take_play(std::mt19937_64* shuffle);

    // The id of the album or playlist clicked last, or empty.
    [[nodiscard]] std::string_view asked_id() const {
        return player_ ? std::string_view{player_->id()} : std::string_view{};
    }

    // Something else was played: a click still waiting for its songs is off.
    void forget_play();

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
    // The newest click's request; another one after a click on a song.
    [[nodiscard]] RequestId asked_request() const { return asked_request_; }

  private:
    void search_for(std::string_view term);
    void draw_recent(const Fonts& fonts);
    void draw_songs(const SearchPage& page, DaemonLink& link, SongMenu& menu);
    // An album or a playlist, as a row.
    struct Item {
        net::HomeItemKind kind;
        std::string_view id;
        std::string_view href;
        std::string_view name;
        std::string_view by;
        std::string_view year; // empty for a playlist
        const net::Artwork& artwork;
    };
    // `which` picks the stand-in for its cover, and tells the rows apart.
    void draw_item(const Item& item, std::size_t which, bool signed_in, SongMenu& menu);
    void ask_for_item(const Item& item, bool signed_in);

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

    UserLibrary* library_ = nullptr;
    std::optional<ItemPlayer> player_; // for albums and playlists
    bool item_newest_ = false;         // one of them was clicked after the last song
};

} // namespace am::client
