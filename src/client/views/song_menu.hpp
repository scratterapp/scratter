#pragma once

// The menu a right-click on a song opens, in a playlist and in the search
// (#466), and the short note that says how it went: Add to queue, and Add to
// playlist (#467) with the user's playlists that can be edited. Playing a song
// next needs a message the daemon doesn't have.
//
// The library view owns it and hands it to the search, so there's one note
// wherever the song was.

#include "client/daemon_link.hpp"
#include "client/library.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace am::client {

class SongMenu {
  public:
    // `library` lists the playlists and adds to them; it must outlive the menu.
    explicit SongMenu(UserLibrary& library) : library_(library) {}

    // Reads the answers to the songs added last: the daemon's for the queue,
    // Apple's for a playlist. Call once a frame.
    void follow(const DaemonState& state);

    // The menu for `song`, on the ImGui item just made. A song without a
    // catalog id has none: it can't be played. Returns true while it's open for
    // that song, so the row can stay lit. The menu stays about the song it was
    // opened on, even if the list under it changes.
    bool draw(const net::Song& song, DaemonLink& link);

    // Whether the mouse is in the second click of a double-click that began on
    // the menu. The first one closed it, so this one would land on what was
    // under it: nothing else should take it.
    [[nodiscard]] bool eats_click() const { return eats_click_; }

    // The note, in a small box whose middle is `center_x` and whose lower edge
    // is `bottom`, at most `max_width` wide. Gone a few seconds after it was
    // first drawn: an answer that comes while another view is up waits there.
    void draw_note(float center_x, float bottom, float max_width);

    // The request Add to queue sent in this frame's draw(), once: the library
    // view keeps naming the playlist that plays when a song is added to it.
    [[nodiscard]] std::optional<RequestId> take_added();

    // What the note says now, or empty.
    [[nodiscard]] const std::string& note() const { return note_; }

  private:
    void draw_playlists();
    void say(std::string text, bool failed);

    UserLibrary& library_;
    std::string adding_title_;    // the song going into a playlist
    std::string adding_playlist_; // that playlist's name
    std::uint64_t adding_ = 0;    // UserLibrary::add_song()'s id; 0: none to wait for
    std::uint64_t opened_id_ = 0; // the song the menu was opened on
    std::string opened_title_;
    bool picked_ = false; // the last click was on the menu
    bool eats_click_ = false;
    std::string asked_title_;
    RequestId asked_request_ = 0; // 0: no answer to wait for
    std::optional<RequestId> added_;
    std::uint64_t seen_connection_ = 0;
    std::string note_;
    bool note_failed_ = false;
    double note_until_ = 0.0; // ImGui::GetTime(); 0: not drawn yet
};

} // namespace am::client
