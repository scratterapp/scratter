#pragma once

// The library view: the signed-in user's Apple Music playlists down the side
// (user_library.hpp, #257), the open one's songs in the middle, and a slim
// player bar along the bottom with what the daemon plays now. At the top of the
// side bar, "Home" puts the user's Home page (views/home_view.hpp), "Search" the
// catalog search (views/search_view.hpp) and "Albums" the albums in the library
// (views/albums_view.hpp) in the middle instead. It's the window's main screen
// (#376). On the right of the player bar are two toggles: the queue button opens the daemon's play
// queue (views/queue_view.hpp) as a panel down the right of the window, beside whatever is in the
// middle, and the full-screen button shows the now-playing view (Screen::NowPlaying).
//
// Like the now-playing view, it never waits on the daemon: play/pause and the
// volume hand a command to the DaemonLink and the bar follows the daemon's own
// state.

#include "client/daemon_link.hpp"
#include "client/library.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"
#include "client/views/albums_view.hpp"
#include "client/views/home_view.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/queue_view.hpp"
#include "client/views/repeat_button.hpp"
#include "client/views/shuffle_button.hpp"
#include "client/views/screen.hpp"
#include "client/views/seek_bar.hpp"
#include "client/views/search_view.hpp"
#include "client/views/settings_view.hpp"
#include "client/views/song_menu.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::client {

class CoverArt;

class LibraryView {
  public:
    // `library`, and `search` and `covers` when there are some, must outlive
    // the view. Without a search the side bar has no Search entry; without
    // covers the playlist and the player bar get the gradient stand-in.
    explicit LibraryView(UserLibrary& library, SearchView* search = nullptr,
                         CoverArt* covers = nullptr)
        : library_(library), search_(search), covers_(covers), rng_(std::random_device{}()) {
        if (search_ != nullptr) {
            search_->set_library(library_);
        }
    }

    // Fills the whole SDL window. Call between ImGui::NewFrame() and
    // ImGui::Render(), only while `state.status` is Connected. The player
    // bar's full-screen button, or a click on its title, sets `screen` to
    // Screen::NowPlaying.
    void draw(const Fonts& fonts, const DaemonState& state, const TelemetryReader& telemetry,
              DaemonLink& link, PlayerKeys keys, Screen& screen);

    // Adds the queue button to the player bar, which opens `queue` as a panel
    // on the right. `queue` must outlive the view. Without one there's no
    // queue button.
    void set_queue(QueueView* queue) { queue_ = queue; }

    // Adds Settings to the side bar, which opens `settings` in the middle.
    // `settings` must outlive the view.
    void set_settings(SettingsView* settings) { settings_ = settings; }
    // Adds Home to the side bar, which opens `home` in the middle. `home` must
    // outlive the view.
    void set_home(HomeView* home) { home_ = home; }
    // Adds Albums to the side bar, which opens `albums` in the middle. `albums`
    // must outlive the view.
    void set_albums(AlbumsView* albums) { albums_ = albums; }

    // Which playlist is open (its index in the loaded list), for the tests.
    [[nodiscard]] std::size_t open_playlist() const { return open_; }
    // The song row clicked last in the open playlist, for the tests.
    [[nodiscard]] std::optional<std::size_t> picked_song() const { return picked_; }
    // The rows of the open playlist its find box left, or none while the box is
    // empty, for the tests.
    [[nodiscard]] const std::optional<std::vector<std::size_t>>& found() const {
        return find_.rows;
    }
    // True while the search is shown instead of a playlist.
    [[nodiscard]] bool search_open() const { return search_open_; }
    // True while the settings are shown instead of a playlist.
    [[nodiscard]] bool settings_open() const { return settings_open_; }
    // True while the Home page is.
    [[nodiscard]] bool home_open() const { return home_open_; }
    // True while the albums are.
    [[nodiscard]] bool albums_open() const { return albums_open_; }
    // The mode the player bar's repeat button shows, for the tests.
    [[nodiscard]] common::RepeatMode repeat_shown() const { return repeat_.shown(); }
    // Whether its shuffle button is lit, for the tests.
    [[nodiscard]] bool shuffle_shown() const { return shuffle_.shown(); }
    // The menu on a song, for the tests.
    [[nodiscard]] const SongMenu& song_menu() const { return song_menu_; }

    // True while a note is shown that goes by itself after a few seconds: the
    // window has to keep drawing now and then, also when nothing plays.
    [[nodiscard]] bool note_shown() const { return !song_menu_.note().empty(); }
    // True while the queue panel is open on the right.
    [[nodiscard]] bool queue_open() const { return queue_open_; }
    // `request` changes the queue but not what it came from: when the daemon
    // has done it, the playlist that plays now is still the one named.
    void keep_active_playlist(RequestId request, const DaemonState& state);
    // How wide the player bar's volume slider was last frame, 0 if it didn't fit.
    [[nodiscard]] float volume_width() const { return volume_width_; }
    // The space between the repeat button and the volume's label last frame,
    // for the tests; 0 if the volume didn't fit.
    [[nodiscard]] float volume_gap() const { return volume_gap_; }
    // The newest change or jump sent from the queue panel and its request, for
    // the tests.
    struct SentQueueEdit {
        RequestId request = 0;
        QueueEdit edit;
    };
    [[nodiscard]] const std::optional<SentQueueEdit>& last_queue_edit() const {
        return last_queue_edit_;
    }
    // The newest ReplaceQueue request sent from this view (if still tracked),
    // for the tests.
    [[nodiscard]] std::optional<RequestId> asked_queue_request() const {
        return asked_request_ == 0 ? std::nullopt : std::optional<RequestId>{asked_request_};
    }
    // Keeps track of which playlist owns the daemon's queue. draw() calls
    // it; while another view is shown instead, call it once a frame so the
    // playlist is still forgotten when something else replaces the queue.
    void follow(const DaemonState& state);
    // Plays what was clicked on the Home page or in the search, once its songs are here. Call it
    // every time round the window's loop while the daemon is connected, whatever
    // is shown, so a click never waits for this view to come back.
    void play_when_ready(const DaemonState& state, DaemonLink& link);
    // Id of the playlist currently owning the daemon's queue, or empty.
    [[nodiscard]] std::string_view active_playlist_id() const { return active_playlist_id_; }
    // Its name, for "Playing from" in the now-playing view, or empty.
    [[nodiscard]] std::string_view active_playlist_name() const { return active_playlist_name_; }

  private:
    void draw_side_bar(const Fonts& fonts, const DaemonState& state, LibraryState& lib);
    void draw_playlist(const Fonts& fonts, const DaemonState& state, const LibraryState& lib,
                       DaemonLink& link);
    // The box above a playlist's songs (#623), and how many it found.
    void draw_find_box(std::span<const net::Song> tracks);
    void draw_signed_out(const Fonts& fonts, const DaemonState& state, DaemonLink& link) const;
    void draw_player_bar(const Fonts& fonts, const DaemonState& state,
                         const TelemetryReader& telemetry, DaemonLink& link, Screen& screen);
    // `label` names what was asked for in an error; `playlist_id` and
    // `playlist_name` are the playlist (or Home's album) the queue comes from.
    void queue_and_play(PlaylistQueue queue, std::string_view label, std::string_view playlist_id,
                        std::string_view playlist_name, const DaemonState& state, DaemonLink& link);
    // Asks the daemon to play, remove or move a row of the queue shown now. It
    // names the queue's revision, so the daemon refuses a change to a list that
    // has moved on. The playlist the queue came from stays the one "Playing
    // from" names, unless its last song goes.
    void send_queue_edit(const QueueEdit& edit, const DaemonState& state, DaemonLink& link);
    // Back to the open playlist from Home, the search, the albums or the settings.
    void close_panes();
    // Something else plays: what was clicked on the Home page or in the search
    // and still waits for its songs is off.
    void forget_clicks();
    void clear_asked_queue();
    // Works out which playlist plays now from the answers to pending_changes_
    // and the queue's revision.
    void follow_active_playlist(const DaemonState& state);
    struct QueueChange;
    void add_pending_change(QueueChange change, const DaemonState& state);
    void clear_pending_changes();
    void clear_active_playlist();

    UserLibrary& library_;
    SearchView* search_ = nullptr;
    HomeView* home_ = nullptr;
    AlbumsView* albums_ = nullptr;
    CoverArt* covers_ = nullptr;
    QueueView* queue_ = nullptr;
    SettingsView* settings_ = nullptr;
    // What is in the middle instead of a playlist; never two of these.
    bool home_open_ = false;
    bool search_open_ = false;
    bool albums_open_ = false;
    bool settings_open_ = false;
    bool queue_open_ = false; // the queue panel is open on the right
    std::optional<SentQueueEdit> last_queue_edit_;
    std::size_t open_ = 0;              // index of the playlist shown
    std::string open_id_;               // id of the playlist shown, preserved across refresh
    std::optional<std::size_t> picked_; // the song row clicked last, in that playlist
    // What's typed in the box above the songs, and what it found.
    struct Find {
        std::string playlist; // the one it's for: another one starts empty
        std::array<char, 128> box{};
        std::string words;                              // `rows` is for these...
        std::weak_ptr<const PlaylistTracksPage> tracks; // ...in these songs
        std::optional<std::vector<std::size_t>> rows;   // none while the box is empty
    };
    Find find_;
    bool scroll_to_top_ = false;        // a new playlist was opened
    std::uint64_t seen_connection_ = 0; // clears stale queue feedback on daemon reconnect
    RequestId results_after_ = 0;       // the newest answer from before that connection

    // Tracks the newest Play/Shuffle/double-click queue request (for error
    // feedback on the open playlist) and independently tracks which playlist
    // owns the daemon's queue (validated by QueueChangedEvent revision).
    std::string asked_playlist_id_;
    std::string asked_label_;
    RequestId asked_request_ = 0;
    std::optional<CommandOutcome> asked_outcome_;
    // What this window asked to change in the queue, oldest first, until the
    // daemon has answered and moved the revision for all of it.
    struct QueueChange {
        RequestId request = 0;
        bool same_playlist = false; // an added song, a jump: what plays keeps its name
        std::string playlist_id;    // otherwise this one plays
        std::string playlist_name;
        std::optional<bool> done; // the answer
    };
    std::vector<QueueChange> pending_changes_;
    std::optional<std::uint32_t> pending_before_revision_; // before the first of them
    std::string active_playlist_id_;
    std::string active_playlist_name_;
    std::optional<std::uint32_t> active_playlist_revision_;
    std::mt19937_64 rng_;

    // The volume slider's value while it's dragged, as in NowPlayingView.
    int slider_volume_ = 0;
    float wheel_turned_ = 0.0f; // the part of a step the wheel has turned over it
    bool slider_held_ = false;

    // The menu on a song, here and in the search (#466).
    SongMenu song_menu_{library_};

    // The player bar's repeat button, as in NowPlayingView.
    RepeatButton repeat_;
    ShuffleButton shuffle_;

    // The player bar's position bar, as in NowPlayingView.
    SeekBar seek_;
    float volume_width_ = 0.0f;
    float volume_gap_ = 0.0f;
};

} // namespace am::client
