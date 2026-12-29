#pragma once

#include "client/item_player.hpp"
#include "client/theme.hpp"
#include "client/user_library.hpp"
#include "client/views/song_menu.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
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
    void draw_status(const HomeState& home, std::string_view problem);
    // The Sleeve layout's page (#839): the newest thing large, then rows to page through.
    void draw_sleeve(const Fonts& fonts, const HomeState& home, std::string_view problem,
                     SongMenu& menu);
    void draw_hero(const Fonts& fonts, const net::HomeItem& item, SongMenu& menu);
    void draw_shelf(const Fonts& fonts, std::string_view title,
                    std::span<const net::HomeItem* const> items, std::size_t first_tile,
                    SongMenu& menu);
    void ask(const net::HomeItem& item);

    UserLibrary& library_;
    ItemPlayer player_;
    CoverArt* covers_ = nullptr;
    std::chrono::milliseconds refresh_after_play_;
    std::optional<std::chrono::steady_clock::time_point> refresh_at_;
    std::map<std::string, std::size_t, std::less<>> shelf_at_; // the first one shown, by title
};

} // namespace am::client
