#pragma once

// The menu a right-click opens on a song, in a playlist and in the search, and
// on an album or a playlist, in the search and on the Home page (#466), and the
// short note that says how it went: Add to queue, Play next, and for a song Add
// to playlist (#467) with the user's playlists that can be edited and, above
// them, New playlist..., which asks for its name in a dialog, and Copy link
// (#637), and Go to artist and Go to album (#726). An album and a playlist have
// Show songs (#638) and, in Apple's catalog, Copy link (#722). Signed in,
// what's in Apple's catalog also has Add to library and Favorite (#674).
//
// The library view owns it and hands it to the search and the Home page, so
// there's one note wherever the click was.

#include "client/catalog_search.hpp"
#include "client/daemon_link.hpp"
#include "client/library.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace am::client {

// The song's page at Apple. Without a country in it, it opens in the store of
// whoever follows it.
[[nodiscard]] std::string song_link(std::uint64_t catalog_id);

// The same for an album or a playlist, by its net::HomeItem::href. Empty for one
// nobody else can open: a library's, or a mix Apple made for this user.
[[nodiscard]] std::string item_link(std::string_view href);

// An album or a playlist whose songs are to be shown. Copies: the page it was
// on can be replaced meanwhile.
struct ShownItem {
    net::HomeItemKind kind = net::HomeItemKind::Album;
    std::string id;
    std::string name;
    std::string by;
    std::string href;
    std::string artwork_url;
    std::uint32_t artwork_width = 0;

    [[nodiscard]] static ShownItem of(const net::HomeItem& item, std::string_view name);
};

class SongMenu {
  public:
    // `library` lists the playlists and adds to them; it must outlive the menu.
    explicit SongMenu(UserLibrary& library) : library_(library) {}

    // Finds a song's artist and album; must outlive the menu. Without it there's no
    // Go to artist or Go to album.
    void set_catalog(CatalogSearch* catalog) { catalog_ = catalog; }

    // Reads the answers to the songs added last: the daemon's for the queue,
    // Apple's for a playlist. Call once a frame.
    void follow(const DaemonState& state);

    // The menu for `song`, on the ImGui item just made. A song without a
    // catalog id has none: it can't be played. Returns true while it's open for
    // that song, so the row can stay lit. The menu stays about the song it was
    // opened on, even if the list under it changes.
    bool draw(const net::Song& song, DaemonLink& link);

    // Shows its songs, as Show songs in the menu does.
    void show_songs(const net::HomeItem& item, std::string_view name) {
        stay_here();
        shown_ = ShownItem::of(item, name);
    }

    // The same menu for an album or a playlist, and Show songs (#638). `name` is
    // what to call it. Signed out, it only says to sign in. Returns true while
    // it's open for that one.
    bool draw_item(const net::HomeItem& item, std::string_view name, bool signed_in,
                   UserLibrary& library);

    // Copies the link to a song's page at Apple and says so in the note. `title` may
    // be empty.
    void copy_link(std::uint64_t catalog_id, const std::string& title);

    // What Show songs or Go to album was picked for, once.
    [[nodiscard]] std::optional<ShownItem> take_shown();

    struct Artist {
        std::uint64_t id = 0;
        std::string name;
    };
    // What Go to artist was picked for, once.
    [[nodiscard]] std::optional<Artist> take_artist() {
        return std::exchange(artist_, std::nullopt);
    }
    // Another part of the window was opened: a Go to that's still looking, or found
    // it this frame, mustn't take the user away from it.
    void stay_here();

    // Says so in the note if `request`, a change to the queue sent elsewhere,
    // fails.
    void watch(RequestId request) { watched_ = request; }

    // Fetches the songs of what was picked, one album or playlist after the
    // other, and adds them to the queue in the order they were picked. Signed
    // out, everything still waiting is dropped. Call every time round the
    // window's loop.
    void send_ready(const DaemonState& state, UserLibrary& library, DaemonLink& link);

    // Whether the mouse is in the second click of a double-click that began on
    // the menu. The first one closed it, so this one would land on what was
    // under it: nothing else should take it.
    [[nodiscard]] bool eats_click() const { return eats_click_; }

    // Opens the dialog for a new playlist with these catalog songs (#725).
    void name_playlist(std::vector<std::uint64_t> songs);

    // The dialog New playlist... asks for the name in, while it's wanted. Call
    // once a frame, in the window the menus are in.
    void draw_dialog();

    // Something was picked from a menu drawn elsewhere (a queue row's): its
    // second click is eaten the same way.
    void picked_elsewhere();

    // The note, in a small box whose middle is `center_x` and whose lower edge
    // is `bottom`, at most `max_width` wide. Gone a few seconds after it was
    // first drawn: an answer that comes while another view is up waits there.
    void draw_note(float center_x, float bottom, float max_width);

    // The request Add to queue or Play next sent in draw() or send_ready(), once: the library
    // view keeps naming the playlist that plays when something is added to it.
    [[nodiscard]] std::optional<RequestId> take_added();

    // The catalog ids of the newest songs sent, in order, for the tests.
    [[nodiscard]] const std::vector<std::uint64_t>& last_sent() const { return last_sent_; }

    // What the note says now, or empty.
    [[nodiscard]] const std::string& note() const { return note_; }

  private:
    UserLibrary& library_;
    std::string adding_title_;    // the song going into a playlist
    std::string adding_playlist_; // that playlist's name
    std::uint64_t adding_ = 0;    // UserLibrary's id for it; 0: none to wait for
    bool making_ = false;         // that playlist is a new one
    // Set when adding_ is a save() of adding_title_, not an add to a playlist.
    std::optional<net::SaveTo> saving_;
    std::string save_href_; // the menu's album or playlist, as menu() got it
    bool signed_in_ = false;
    bool offer_save_ = false; // signed in when the menu was opened
    // The dialog: the songs the new playlist is for (none: no dialog), and the
    // name typed.
    std::vector<std::uint64_t> naming_songs_;
    bool open_naming_ = false;
    std::array<char, net::kMaxPlaylistNameBytes + 1> name_box_{};
    // Picked and not sent yet: a song, or an album or playlist whose songs
    // still have to be fetched.
    struct Waiting {
        std::uint64_t song = 0; // 0: an album or a playlist, at `href`
        std::string href;
        std::string name;
        bool next = false; // Play next, not Add to queue
    };

    // Whether one item's menu is up, and what was picked in it.
    struct Menu {
        bool open = false;
        bool picked = false;
        bool next = false; // it was Play next
        bool show = false; // Show songs, not one of the two above
    };
    // Only a `song` can go into a playlist.
    // `href` is the album's or the playlist's address.
    [[nodiscard]] Menu menu(bool song, std::string_view href = {});
    void draw_playlists();
    void draw_go_to();
    // Opens what Go to found, or says why there's nothing.
    void read_found();
    // Add to library and Favorite, for what has a catalog id.
    void draw_save_entries(bool song);
    void draw_copy_link(const std::string& link);
    // Puts `link` on the clipboard and says so. `title` may be empty.
    void copy_text(const std::string& link, const std::string& title);
    // Says how the save() under way went, once Apple answered.
    void read_saved();
    // Says how the request sent last went, once the daemon answered it.
    void read_answer(const DaemonState& state);
    void add_song(std::uint64_t catalog_id, std::string name, bool next, DaemonLink& link);
    void append(std::vector<common::QueueItem> items, std::string name, bool next,
                DaemonLink& link);
    // The note, for `seconds` from when it's first drawn, or the usual time.
    void say(std::string text, bool failed);
    void say(std::string text, bool failed, double seconds);
    // Drops what's waiting; an answer for what was already sent still counts.
    void call_off();

    std::vector<std::uint64_t> last_sent_;
    std::deque<Waiting> waiting_;
    std::uint64_t fetching_ = 0; // UserLibrary's id for the front of waiting_
    bool asked_item_ = false;    // asked_request_ added an album or a playlist
    ShownItem opened_item_;      // the album or playlist the menu was opened on
    std::optional<ShownItem> shown_;
    CatalogSearch* catalog_ = nullptr;
    std::string going_from_; // the song whose artist or album is looked for, or empty
    bool going_to_album_ = false;
    std::optional<ShownItem> found_album_;
    std::optional<Artist> artist_;
    std::uint64_t opened_id_ = 0; // the song the menu was opened on
    std::string opened_title_;
    bool picked_ = false; // the last click was on the menu
    bool eats_click_ = false;
    std::string asked_title_;
    bool asked_next_ = false;     // it was Play next
    RequestId asked_request_ = 0; // 0: no answer to wait for
    RequestId watched_ = 0;       // watch()'s, the same
    std::optional<RequestId> added_;
    std::uint64_t seen_connection_ = 0;
    std::string note_;
    bool note_failed_ = false;
    double note_seconds_ = 0.0; // how long it stays
    double note_until_ = 0.0;   // ImGui::GetTime(); 0: not drawn yet
};

} // namespace am::client
