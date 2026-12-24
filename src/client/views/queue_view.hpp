#pragma once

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
    // `library` and `search` must outlive the view.
    explicit QueueView(const UserLibrary* library = nullptr, CatalogSearch* search = nullptr)
        : library_(library), search_(search) {}

    void follow(const DaemonState& state);

    [[nodiscard]] std::optional<std::size_t> draw(const Fonts& fonts, const DaemonState& state);

    void scroll_to_current() { scroll_to_current_ = true; }

    [[nodiscard]] const KnownSongs& known() const { return known_; }
    [[nodiscard]] std::optional<std::size_t> current_row() const { return shown_current_; }

  private:
    const UserLibrary* library_ = nullptr;
    CatalogSearch* search_ = nullptr;
    std::shared_ptr<const common::QueueList> asked_list_;
    KnownSongs known_;
    std::uint64_t store_changes_ = 0;
    std::optional<std::size_t> shown_current_;
    bool scroll_to_current_ = true;
};

} // namespace am::client
