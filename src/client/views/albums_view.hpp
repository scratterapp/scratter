#pragma once

// The albums in the user's library (#607): their covers, and, once one is
// clicked, that album's page with its songs. The library view draws it in its
// middle pane while "Albums" is open in the side bar, and plays what it's
// asked to.

#include "client/daemon_link.hpp"
#include "client/list_order.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"
#include "client/views/list_tools.hpp"
#include "client/views/song_menu.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace am::client {

class CoverArt;

class AlbumsView {
  public:
    // `library`, and `covers` when there are some, must outlive the view.
    explicit AlbumsView(UserLibrary& library, CoverArt* covers = nullptr)
        : library_(library), covers_(covers) {}

    // An album to play, from song `row` or from the first.
    struct Play {
        std::string id;
        std::string name;
        std::string label; // what was clicked: the album, or a song on it
        std::shared_ptr<const PlaylistTracksPage> songs;
        std::optional<std::size_t> row;
        bool shuffled = false; // Shuffle: turn it on, and start with any song
    };

    // Draws into the current ImGui window, from the cursor down, and starts
    // loading the albums the first time. Only while someone is signed in.
    // `active_id` is what the daemon plays from now. `problem` is why the open
    // album didn't start, and `problem_label` what was clicked; or empty.
    [[nodiscard]] std::optional<Play> draw(const Fonts& fonts, const DaemonState& state,
                                           DaemonLink& link, SongMenu& menu,
                                           std::string_view active_id, std::string_view problem,
                                           std::string_view problem_label);

    // Back to all the covers, where they were scrolled to.
    void show_all();

    // How the covers are sorted, and the box that narrows them (#666).
    [[nodiscard]] ListSort sort() const { return sort_; }
    void set_sort(ListSort sort) { sort_ = sort; }
    void clear_find() { find_.clear(); }
    // The albums shown, as indexes into the library's, in order.
    [[nodiscard]] const std::vector<std::size_t>& shown() const { return order_.last(); }

    // Opens the page of an album or a playlist from Home or Search (#638), and
    // starts fetching its songs. `back` is what its way back says.
    void show(ShownItem item, const char* back);

    // Whether a page is open, with its songs here or on their way: a sign-out
    // drops them.
    [[nodiscard]] bool page_open() const;

    // Whether the last frame put the covers back where they were, once: that
    // shows a frame later, and no event may come to draw it.
    [[nodiscard]] bool take_scrolled() { return std::exchange(scrolled_, false); }

    // The id of the album whose page is open, or empty.
    [[nodiscard]] std::string_view open_id() const {
        return open_ ? std::string_view{open_->id} : std::string_view{};
    }

  private:
    static constexpr const char* kAllAlbums = "All albums";

    void draw_all(const Fonts& fonts, SongMenu& menu);
    // The box and the sort menu, beside Refresh.
    void draw_list_tools();
    [[nodiscard]] const std::vector<std::size_t>&
    order_of(const std::shared_ptr<const AlbumListPage>& page);
    [[nodiscard]] std::optional<Play> draw_album(const Fonts& fonts, const ShownItem& album,
                                                 const ItemSongs& songs, const DaemonState& state,
                                                 DaemonLink& link, SongMenu& menu,
                                                 std::string_view active_id,
                                                 std::string_view problem,
                                                 std::string_view problem_label);
    void open(const net::HomeItem& item, std::size_t which);
    [[nodiscard]] bool click_was_for_other_page() const;

    UserLibrary& library_;
    CoverArt* covers_ = nullptr;
    std::optional<ShownItem> open_;
    std::size_t which_ = 0; // its place in the list, for the stand-in cover
    const char* back_ = kAllAlbums;
    std::uint64_t asked_ = 0;           // UserLibrary::fetch_item_songs()'s id for its songs
    std::optional<std::size_t> picked_; // the song clicked last
    FindBox find_;
    ListSort sort_ = ListSort::Name;
    ListOrder order_;
    float covers_scroll_ = 0.0f; // where the covers were when it was opened
    bool restore_scroll_ = false;
    bool scrolled_ = false;
    // The page was swapped by a click that may turn out to be a double-click's
    // first. Until the next click that starts afresh, clicks here don't count.
    bool swapped_ = false;
};

} // namespace am::client
