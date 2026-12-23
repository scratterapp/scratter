#pragma once

// The Home page (#484): what Apple puts together for the user, in its own
// groups ("Playlists Made for You"), as covers in rows. A click plays that
// playlist or album. The library view draws it in its middle pane while "Home"
// is open in the side bar.
//
// Stations are left out: they have no list of songs, and nothing here can play
// one yet.

#include "client/library.hpp"
#include "client/theme.hpp"
#include "client/user_library.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace am::client {

class CoverArt;

class HomeView {
  public:
    // `library`, and `covers` when there are some, must outlive the view.
    explicit HomeView(UserLibrary& library, CoverArt* covers = nullptr)
        : library_(library), covers_(covers) {}

    // What was clicked, once its songs are here.
    struct Play {
        std::string id;
        std::string name;
        PlaylistQueue queue;
    };

    // Draws into the current ImGui window, from the cursor down, and starts
    // loading the page the first time. Only while someone is signed in.
    // `problem` is why the last thing played here didn't start, or empty.
    void draw(const Fonts& fonts, std::string_view problem);

    // Call once a frame, also while the page isn't shown: songs can come in
    // after the user has moved on. Each click comes out once.
    [[nodiscard]] std::optional<Play> take_play();

    // Something else was played: a click still waiting for its songs is off.
    void forget_play() { asked_ = 0; }

  private:
    void draw_item(const net::HomeItem& item, std::size_t which, float side);

    UserLibrary& library_;
    CoverArt* covers_ = nullptr;
    std::uint64_t asked_ = 0; // UserLibrary::fetch_item_songs()'s id; 0: nothing to wait for
    std::string asked_id_;
    std::string asked_name_;
    std::string problem_; // why its songs didn't come
};

} // namespace am::client
