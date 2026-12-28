#pragma once

#include "client/catalog_search.hpp"
#include "client/queue_text.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace am::client {

// What the user asked of the queue: play, remove or move the item at `index` of
// the list at `revision`, or clear it, which needs neither.
struct QueueEdit {
    enum class Kind : std::uint8_t { Play, Remove, Move, Clear };
    Kind kind = Kind::Play;
    std::size_t index = 0;
    std::size_t to = 0; // Move only: where it ends up
    std::uint32_t revision = 0;
    bool from_menu = false;
};

class QueueView {
  public:
    // `library` and `search` must outlive the view.
    explicit QueueView(const UserLibrary* library = nullptr, CatalogSearch* search = nullptr)
        : library_(library), search_(search) {}

    void follow(const DaemonState& state);

    [[nodiscard]] std::optional<QueueEdit> draw(const Fonts& fonts, const DaemonState& state);

    // The song Copy link was picked for, once.
    struct Linked {
        std::uint64_t catalog_id = 0;
        std::string title; // empty while it isn't known
    };
    [[nodiscard]] std::optional<Linked> take_linked() {
        return std::exchange(linked_, std::nullopt);
    }

    void scroll_to_current() { scroll_to_current_ = true; }

    // True once after asking ImGui to scroll, which only takes effect on the next frame.
    [[nodiscard]] bool take_scrolled() { return std::exchange(scrolled_, false); }

    // While true the window has to keep drawing, though the mouse doesn't move.
    [[nodiscard]] bool scrolling() const { return scrolling_; }

    [[nodiscard]] const KnownSongs& known() const { return known_; }
    [[nodiscard]] std::optional<std::size_t> current_row() const { return shown_current_; }

  private:
    // The right-click menu of row `index`, on the ImGui item just made. True
    // while it's open.
    bool draw_menu(std::size_t index, std::optional<std::size_t> current,
                   std::optional<QueueEdit>& edit);
    // While a row is dragged: the line where it would go, scrolling near the
    // panel's edges, and the move once it's let go. `top` is where the first line is.
    void draw_drag(float left, float right, float top, float row_height,
                   std::optional<QueueEdit>& edit);

    const UserLibrary* library_ = nullptr;
    CatalogSearch* search_ = nullptr;
    std::shared_ptr<const common::QueueList> asked_list_;
    KnownSongs known_;
    // How long the list is, and what that was worked out from.
    std::optional<std::uint64_t> length_;
    std::shared_ptr<const common::QueueList> length_of_;
    std::uint64_t length_changes_ = 0;
    QueueHeadings headings_; // of shown_list_
    std::uint64_t store_changes_ = 0;
    std::optional<std::size_t> shown_current_;
    bool scroll_to_current_ = true;
    std::shared_ptr<const common::QueueList> shown_list_; // at the last draw()
    // The list a press, a menu or a drag is about: once another one is here, the
    // row under the mouse is another song's, so they're dropped.
    std::shared_ptr<const common::QueueList> edited_list_;
    std::optional<std::size_t> dragged_;
    std::optional<Linked> linked_;
    bool scrolling_ = false;
    bool scrolled_ = false;
    float grabbed_at_ = 0.0f; // how far below the row's top the mouse took it
    bool moved_ = false;      // this press became a drag, so letting go isn't a click
};

} // namespace am::client
