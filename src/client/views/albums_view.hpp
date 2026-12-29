#pragma once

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
    // library and covers must outlive this view.
    explicit AlbumsView(UserLibrary& library, CoverArt* covers = nullptr)
        : library_(library), covers_(covers) {}

    struct Play {
        std::string id;
        std::string name;
        std::string label;
        std::shared_ptr<const PlaylistTracksPage> songs;
        std::optional<std::size_t> row;
        bool shuffled = false;
    };

    // Lazy-loads albums on first draw; call only while signed in.
    [[nodiscard]] std::optional<Play> draw(const Fonts& fonts, const DaemonState& state,
                                           DaemonLink& link, SongMenu& menu,
                                           std::string_view active_id, std::string_view problem,
                                           std::string_view problem_label);

    void show_all();

    [[nodiscard]] ListSort sort() const { return sort_; }
    void set_sort(ListSort sort) { sort_ = sort; }
    void clear_find() { find_.clear(); }
    [[nodiscard]] const std::vector<std::size_t>& shown() const { return order_.last(); }

    void show(ShownItem item, const char* back);

    [[nodiscard]] bool page_open() const;

    // True once after restoring scroll (takes effect on the next frame).
    [[nodiscard]] bool take_scrolled() { return std::exchange(scrolled_, false); }

    [[nodiscard]] std::string_view open_id() const {
        return open_ ? std::string_view{open_->id} : std::string_view{};
    }

  private:
    static constexpr const char* kAllAlbums = "All albums";

    void draw_all(const Fonts& fonts, SongMenu& menu);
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
    std::size_t which_ = 0;
    const char* back_ = kAllAlbums;
    std::uint64_t asked_ = 0;
    std::optional<std::size_t> picked_;
    FindBox find_;
    ListSort sort_ = ListSort::Name;
    ListOrder order_;
    float covers_scroll_ = 0.0f;
    bool restore_scroll_ = false;
    bool scrolled_ = false;
    // Ignore clicks until next fresh press if the page swapped mid-double-click.
    bool swapped_ = false;
};

} // namespace am::client
