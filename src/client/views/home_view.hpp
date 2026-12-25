#pragma once

// The Home page (#484): what Apple puts together for the user, in its own
// groups ("Playlists Made for You"), as covers in rows. A click plays that
// playlist or album, and a right-click offers to add it to the queue (#466).
// The library view draws it in its middle pane while "Home"
// is open in the side bar.
//
// Stations are left out: they have no list of songs, and nothing here can play
// one yet.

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
    // Opening the page fetches it again when it's older than this.
    static constexpr std::chrono::minutes kOldAfter{5};
    // Playing something here changes what Apple lists as recently played, but
    // not at once, so the page is fetched again this much later.
    static constexpr std::chrono::milliseconds kRefreshAfterPlay{60'000};

    // `library`, and `covers` when there are some, must outlive the view.
    // `refresh_after_play` is for the tests, which don't wait a minute.
    explicit HomeView(UserLibrary& library, CoverArt* covers = nullptr,
                      std::chrono::milliseconds refresh_after_play = kRefreshAfterPlay)
        : library_(library), player_(library), covers_(covers),
          refresh_after_play_(refresh_after_play) {}

    // Call when the user opens the page.
    void opened() { library_.refresh_home_older_than(kOldAfter); }

    // Draws into the current ImGui window, from the cursor down, and starts
    // loading the page the first time. Only while someone is signed in.
    // `problem` is why the last thing played here didn't start, or empty.
    // `menu` is the one a right-click on a cover opens.
    void draw(const Fonts& fonts, std::string_view problem, SongMenu& menu);

    // Call often, also while the page isn't shown: songs can come in after the
    // user has moved on. Each click comes out once. `shuffle` as in ItemPlayer::take().
    [[nodiscard]] std::optional<ItemPlayer::Play> take_play(std::mt19937_64* shuffle);

    // Something else was played: a click still waiting for its songs is off.
    void forget_play() { player_.forget(); }

    // The id of what was clicked last, or empty.
    [[nodiscard]] std::string_view asked_id() const { return player_.id(); }

  private:
    void draw_item(const net::HomeItem& item, std::size_t which, float side, SongMenu& menu);

    UserLibrary& library_;
    ItemPlayer player_;
    CoverArt* covers_ = nullptr;
    std::chrono::milliseconds refresh_after_play_;
    std::optional<std::chrono::steady_clock::time_point> refresh_at_; // after a play
};

} // namespace am::client
