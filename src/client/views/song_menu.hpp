#pragma once

// The menu a right-click on a song opens, in a playlist and in the search
// (#466), and the short note that says how it went. It has one item for now,
// Add to queue: playing a song next needs a message the daemon doesn't have.
//
// The library view owns it and hands it to the search, so there's one note
// wherever the song was.

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"
#include "net/catalog_parser.hpp"

#include <optional>
#include <string>

namespace am::client {

class SongMenu {
  public:
    // Reads the daemon's answer to the song added last. Call once a frame.
    void follow(const DaemonState& state);

    // The menu for `song`, on the ImGui item just made. A song without a
    // catalog id has none: it can't be played. Returns true while it's open,
    // so the row can stay lit.
    bool draw(const net::Song& song, DaemonLink& link);

    // The note, in a small box whose middle is `center_x` and whose lower edge
    // is `bottom`, at most `max_width` wide. Gone after a few seconds.
    void draw_note(float center_x, float bottom, float max_width);

    // The request Add to queue sent in this frame's draw(), once: the library
    // view keeps naming the playlist that plays when a song is added to it.
    [[nodiscard]] std::optional<RequestId> take_added();

    // What the note says now, or empty.
    [[nodiscard]] const std::string& note() const { return note_; }

  private:
    std::string asked_title_;
    RequestId asked_request_ = 0; // 0: no answer to wait for
    std::optional<RequestId> added_;
    std::uint64_t seen_connection_ = 0;
    std::string note_;
    bool note_failed_ = false;
    double note_until_ = 0.0; // ImGui::GetTime()
};

} // namespace am::client
