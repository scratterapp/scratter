#pragma once

// The menu a right-click opens on a song, in a playlist and in the search, and
// on an album or a playlist, in the search and on the Home page (#466), and the
// short note that says how it went. It has one item for now, Add to queue:
// playing a song next needs a message the daemon doesn't have.
//
// The library view owns it and hands it to the search and the Home page, so
// there's one note wherever the click was.

#include "client/daemon_link.hpp"
#include "client/library.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace am::client {

class SongMenu {
  public:
    // Reads the daemon's answer to the song added last. Call once a frame.
    void follow(const DaemonState& state);

    // The menu for `song`, on the ImGui item just made. A song without a
    // catalog id has none: it can't be played. Returns true while it's open for
    // that song, so the row can stay lit. The menu stays about the song it was
    // opened on, even if the list under it changes.
    bool draw(const net::Song& song, DaemonLink& link);

    // The same menu for an album or a playlist: `href` is its address from
    // Apple, `name` what the note calls it. Signed out, it only says to sign
    // in. Returns true while it's open for that one.
    bool draw_item(std::string_view href, std::string_view name, bool signed_in,
                   UserLibrary& library);

    // Fetches the songs of what was picked, one album or playlist after the
    // other, and adds them to the queue in the order they were picked. Signed
    // out, everything still waiting is dropped. Call every time round the
    // window's loop.
    void send_ready(const DaemonState& state, UserLibrary& library, DaemonLink& link);

    // Whether the mouse is in the second click of a double-click that began on
    // the menu. The first one closed it, so this one would land on what was
    // under it: nothing else should take it.
    [[nodiscard]] bool eats_click() const { return eats_click_; }

    // The note, in a small box whose middle is `center_x` and whose lower edge
    // is `bottom`, at most `max_width` wide. Gone after a few seconds.
    void draw_note(float center_x, float bottom, float max_width);

    // The request Add to queue sent in draw() or send_ready(), once: the library
    // view keeps naming the playlist that plays when something is added to it.
    [[nodiscard]] std::optional<RequestId> take_added();

    // The catalog ids of the newest append sent, in order, for the tests.
    [[nodiscard]] const std::vector<std::uint64_t>& last_sent() const { return last_sent_; }

    // What the note says now, or empty.
    [[nodiscard]] const std::string& note() const { return note_; }

  private:
    // Picked and not sent yet: a song, or an album or playlist whose songs
    // still have to be fetched.
    struct Waiting {
        std::uint64_t song = 0; // 0: an album or a playlist, at `href`
        std::string href;
        std::string name;
    };

    // Whether one item's menu is up, with Add to queue picked or not.
    struct Menu {
        bool open = false;
        bool picked = false;
    };
    [[nodiscard]] Menu menu();
    // Says how the request sent last went, once the daemon answered it.
    void read_answer(const DaemonState& state);
    void add_song(std::uint64_t catalog_id, std::string name, DaemonLink& link);
    void append(std::vector<common::QueueItem> items, std::string name, DaemonLink& link);
    void say(std::string text, bool failed, double seconds);
    // Drops what's waiting; an answer for what was already sent still counts.
    void call_off();

    std::vector<std::uint64_t> last_sent_;
    std::deque<Waiting> waiting_;
    std::uint64_t fetching_ = 0;  // UserLibrary's id for the front of waiting_
    bool asked_item_ = false;     // asked_request_ added an album or a playlist
    std::string opened_href_;     // the album or playlist the menu was opened on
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
    double note_until_ = 0.0; // ImGui::GetTime()
};

} // namespace am::client
