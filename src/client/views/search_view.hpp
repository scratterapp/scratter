#pragma once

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
    explicit SearchView(CatalogSearch& search, CoverArt* covers = nullptr)
        : search_(search), covers_(covers) {}

    void draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link, SongMenu& menu,
              std::string_view problem = {});

    // `library` must outlive the view.
    void set_library(UserLibrary& library) {
        library_ = &library;
        player_.emplace(library);
    }

    [[nodiscard]] std::optional<ItemPlayer::Play> take_play(std::mt19937_64* shuffle);

    [[nodiscard]] std::string_view asked_id() const {
        return player_ ? std::string_view{player_->id()} : std::string_view{};
    }

    void forget_play();

    // Search was opened: its box takes the keyboard, and an artist's page closes.
    void focus_box() {
        focus_box_ = true;
        artist_open_ = false;
    }

    // Opens an artist's page from elsewhere. Back from it scrolls the results to
    // `results_scroll`; none is for where they already were.
    void show_artist(std::uint64_t id, std::string_view name, std::optional<float> results_scroll);

    [[nodiscard]] CatalogSearch& catalog() { return search_; }

    // Whether an artist's page is up instead of the results.
    [[nodiscard]] bool artist_open() const { return artist_open_; }

    // A song clicked on an artist's page, once: their top songs, from that one.
    [[nodiscard]] std::optional<ItemPlayer::Play> take_artist_play() {
        return std::exchange(artist_play_, std::nullopt);
    }

    // Whether the last frame put the results back where they were, once: that
    // shows a frame later, and no event may come to draw it.
    [[nodiscard]] bool take_scrolled() { return std::exchange(scrolled_, false); }
    // The same for the keyboard going to the box.
    [[nodiscard]] bool take_focus_asked() { return std::exchange(focus_asked_, false); }

    void set_recent(RecentSearches recent) { recent_ = std::move(recent); }
    [[nodiscard]] const RecentSearches& recent() const { return recent_; }

    // Also clears when signed out from the start: someone may have signed out with the window
    // closed.
    void follow_sign_in(const DaemonState& state);

    // Sign out was pressed; the window may close before the daemon has done it.
    void clear_recent() { recent_.clear(); }

    [[nodiscard]] std::optional<std::uint64_t> asked_for() const { return asked_song_; }
    [[nodiscard]] RequestId asked_request() const { return asked_request_; }

  private:
    void search_for(std::string_view term);
    void draw_recent(const Fonts& fonts);
    struct PageHeads {
        const char* songs;
        const char* albums;
        const char* playlists;
    };
    void draw_page(const SearchPage& page, const PageHeads& heads, const Fonts& fonts,
                   bool signed_in, DaemonLink& link, SongMenu& menu);
    void draw_artists(const Fonts& fonts, const SearchPage& page);
    void draw_open_artist(const Fonts& fonts, const DaemonState& state, bool signed_in,
                          DaemonLink& link, SongMenu& menu, std::string_view problem);
    // The line that says why the item clicked last didn't play, or empty.
    [[nodiscard]] std::string item_problem(std::string_view refused) const;
    void draw_songs(const SearchPage& page, DaemonLink& link, SongMenu& menu);
    struct Item {
        net::HomeItemKind kind;
        std::string_view id;
        std::string_view href;
        std::string_view name;
        std::string_view by;
        std::string_view year;
        const net::Artwork& artwork;
    };
    void draw_item(const Item& item, std::size_t which, bool signed_in, SongMenu& menu);
    void ask_for_item(const Item& item, bool signed_in);

    CatalogSearch& search_;
    CoverArt* covers_ = nullptr;
    std::array<char, 256> box_{};
    bool focus_box_ = false;
    RecentSearches recent_;
    bool signed_out_ = false;

    std::uint64_t asked_search_ = 0;
    std::optional<std::size_t> asked_row_;
    std::string asked_title_;
    std::optional<std::uint64_t> asked_song_;
    RequestId asked_request_ = 0;
    std::optional<CommandOutcome> asked_outcome_;

    UserLibrary* library_ = nullptr;
    std::optional<ItemPlayer> player_;
    bool item_newest_ = false;

    bool artist_open_ = false;
    std::optional<ItemPlayer::Play> artist_play_;
    float results_scroll_ = 0.0f; // where the results were when it was opened
    bool restore_scroll_ = false;
    bool scrolled_ = false;
    bool focus_asked_ = false;
};

} // namespace am::client
