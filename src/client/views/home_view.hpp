#pragma once

#include "client/item_player.hpp"
#include "client/theme.hpp"
#include "client/user_library.hpp"
#include "client/views/song_menu.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <random>
#include <string_view>

namespace am::client {

class CoverArt;

class HomeView {
  public:
    static constexpr std::chrono::minutes kOldAfter{5};
    // What's recently played changes a while after playing, so fetch again later.
    static constexpr std::chrono::milliseconds kRefreshAfterPlay{60'000};

    // `library` and `covers` must outlive the view.
    explicit HomeView(UserLibrary& library, CoverArt* covers = nullptr,
                      std::chrono::milliseconds refresh_after_play = kRefreshAfterPlay)
        : library_(library), player_(library), covers_(covers),
          refresh_after_play_(refresh_after_play) {}

    void opened() { library_.refresh_home_older_than(kOldAfter); }

    void draw(const Fonts& fonts, std::string_view problem, SongMenu& menu);

    [[nodiscard]] std::optional<ItemPlayer::Play> take_play(std::mt19937_64* shuffle);

    void forget_play() { player_.forget(); }

    [[nodiscard]] std::string_view asked_id() const { return player_.id(); }

  private:
    void draw_item(const net::HomeItem& item, std::size_t which, float side, SongMenu& menu);

    UserLibrary& library_;
    ItemPlayer player_;
    CoverArt* covers_ = nullptr;
    std::chrono::milliseconds refresh_after_play_;
    std::optional<std::chrono::steady_clock::time_point> refresh_at_;
};

} // namespace am::client
