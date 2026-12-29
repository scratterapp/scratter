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

struct QueueEdit {
    enum class Kind : std::uint8_t { Play, Remove, Move, Clear };
    Kind kind = Kind::Play;
    std::size_t index = 0;
    std::size_t to = 0;
    std::uint32_t revision = 0;
    bool from_menu = false;
};

class QueueView {
  public:
    // library and search must outlive this view.
    explicit QueueView(const UserLibrary* library = nullptr, CatalogSearch* search = nullptr)
        : library_(library), search_(search) {}

    void follow(const DaemonState& state);

    [[nodiscard]] std::optional<QueueEdit> draw(const Fonts& fonts, const DaemonState& state);

    struct Linked {
        std::uint64_t catalog_id = 0;
        std::string title;
    };
    [[nodiscard]] std::optional<Linked> take_linked() {
        return std::exchange(linked_, std::nullopt);
    }

    void scroll_to_current() { scroll_to_current_ = true; }

    // True once; ImGui scrolls next frame.
    [[nodiscard]] bool take_scrolled() { return std::exchange(scrolled_, false); }

    // Keep redrawing while auto-scrolling.
    [[nodiscard]] bool scrolling() const { return scrolling_; }

    [[nodiscard]] const KnownSongs& known() const { return known_; }
    [[nodiscard]] std::optional<std::size_t> current_row() const { return shown_current_; }

  private:
    bool draw_menu(std::size_t index, std::optional<std::size_t> current,
                   std::optional<QueueEdit>& edit);
    void draw_drag(float left, float right, float top, float row_height,
                   std::optional<QueueEdit>& edit);

    const UserLibrary* library_ = nullptr;
    CatalogSearch* search_ = nullptr;
    std::shared_ptr<const common::QueueList> asked_list_;
    KnownSongs known_;
    std::optional<std::uint64_t> length_;
    std::shared_ptr<const common::QueueList> length_of_;
    std::uint64_t length_changes_ = 0;
    QueueHeadings headings_;
    std::uint64_t store_changes_ = 0;
    std::optional<std::size_t> shown_current_;
    bool scroll_to_current_ = true;
    std::shared_ptr<const common::QueueList> shown_list_;
    // Drops active press/menu/drag if the underlying queue list changes.
    std::shared_ptr<const common::QueueList> edited_list_;
    std::optional<std::size_t> dragged_;
    std::optional<Linked> linked_;
    bool scrolling_ = false;
    bool scrolled_ = false;
    float grabbed_at_ = 0.0f;
    bool moved_ = false; // suppresses click on drag release
};

} // namespace am::client
