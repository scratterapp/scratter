#pragma once

#include "client/daemon_link.hpp"
#include "client/library.hpp"
#include "client/list_order.hpp"
#include "client/sign_in_page.hpp"
#include "client/song_order.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/user_library.hpp"
#include "client/views/albums_view.hpp"
#include "client/views/autoplay_button.hpp"
#include "client/views/home_view.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/list_tools.hpp"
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
#include <utility>
#include <vector>

namespace am::client {

class CoverArt;

// The side bar's own entries, in its order: Ctrl+1 to Ctrl+5 open them (#723).
enum class Section : std::uint8_t { Home, Search, Albums, Songs, Settings };

class LibraryView {
  public:
    // Everything passed in, here or to the setters below, must outlive the view.
    explicit LibraryView(UserLibrary& library, SearchView* search = nullptr,
                         CoverArt* covers = nullptr)
        : library_(library), search_(search), covers_(covers), rng_(std::random_device{}()) {
        if (search_ != nullptr) {
            search_->set_library(library_);
            song_menu_.set_catalog(&search_->catalog());
        }
    }

    void draw(const Fonts& fonts, const DaemonState& state, const TelemetryReader& telemetry,
              DaemonLink& link, PlayerKeys keys, Screen& screen);

    void set_queue(QueueView* queue) { queue_ = queue; }

    // Whether the player bar's mini player button was clicked, told once.
    [[nodiscard]] bool take_mini_request() { return std::exchange(mini_asked_, false); }

    void set_settings(SettingsView* settings) { settings_ = settings; }
    // Outlives this. Without one, signing in has no Copy address.
    void set_sign_in_page(SignInPage* page) { sign_in_page_ = page; }
    void set_home(HomeView* home) { home_ = home; }
    // Adds Albums to the side bar, which opens `albums` in the middle. `albums`
    // must outlive the view.
    void set_albums(AlbumsView* albums) { albums_ = albums; }

    // Opens on `screen`, before the first frame (#684). Call after the setters;
    // a screen there's no view for leaves the playlists.
    void open_screen(LibraryScreen screen);
    // The one to remember: Settings leaves the one before it.
    [[nodiscard]] LibraryScreen screen_to_remember() const { return remembered_; }

    [[nodiscard]] std::size_t open_playlist() const { return open_; }
    // How the side bar's playlists are sorted (#666).
    [[nodiscard]] ListSort playlist_sort() const { return playlist_sort_; }
    void set_playlist_sort(ListSort sort) { playlist_sort_ = sort; }
    // The playlists the side bar lists, as indexes into the library's, in order.
    [[nodiscard]] const std::vector<std::size_t>& playlists_shown() const {
        return playlist_order_.last();
    }
    [[nodiscard]] std::optional<std::size_t> picked_song() const { return picked_; }
    // The rows the find box left, or none while it's empty.
    [[nodiscard]] const std::optional<std::vector<std::size_t>>& found() const {
        return find_.rows;
    }
    [[nodiscard]] SongOrder song_order() const { return find_.order; }
    [[nodiscard]] bool search_open() const { return search_open_; }
    [[nodiscard]] bool settings_open() const { return settings_open_; }
    [[nodiscard]] bool home_open() const { return home_open_; }
    [[nodiscard]] bool albums_open() const { return albums_open_; }
    // True while the page of an album or a playlist from Home or Search is, over
    // that pane.
    [[nodiscard]] bool item_page_open() const { return item_page_; }
    // Whether the last frame scrolled a pane back to where it was, once: that
    // shows a frame later, and no event may come to draw it.
    [[nodiscard]] bool take_scrolled() { return std::exchange(scrolled_, false); }
    // All the library's songs (#679), rather than a playlist's.
    [[nodiscard]] bool songs_open() const { return open_id_ == kLibrarySongsId; }
    [[nodiscard]] common::RepeatMode repeat_shown() const { return repeat_.shown(); }
    [[nodiscard]] const SeekBar& seek_bar() const { return seek_; }
    [[nodiscard]] bool shuffle_shown() const { return shuffle_.shown(); }
    [[nodiscard]] bool autoplay_shown() const { return autoplay_.shown(); }
    [[nodiscard]] const SongMenu& song_menu() const { return song_menu_; }

    [[nodiscard]] bool note_shown() const { return !song_menu_.note().empty(); }
    [[nodiscard]] bool queue_open() const { return queue_open_; }
    // Opened, it starts at the song that plays. Call after set_queue().
    void set_queue_open(bool open);
    // `request` changes the queue but not what it came from.
    void keep_active_playlist(RequestId request, const DaemonState& state);
    // For the Shuffle beside Play, before its songs are queued.
    void turn_shuffle_on(const DaemonState& state, DaemonLink& link);
    // Whether the time at the end of the position bar is what's left of the song (#721).
    [[nodiscard]] bool time_left() const { return time_left_; }
    void set_time_left(bool left) { time_left_ = left; }
    [[nodiscard]] float volume_width() const { return volume_width_; }
    [[nodiscard]] float volume_gap() const { return volume_gap_; }
    struct SentQueueEdit {
        RequestId request = 0;
        QueueEdit edit;
    };
    [[nodiscard]] const std::optional<SentQueueEdit>& last_queue_edit() const {
        return last_queue_edit_;
    }
    [[nodiscard]] std::optional<RequestId> asked_queue_request() const {
        return asked_request_ == 0 ? std::nullopt : std::optional<RequestId>{asked_request_};
    }
    // While another view is shown, call once a frame.
    void follow(const DaemonState& state);
    // Call every loop while connected, whatever is shown.
    void play_when_ready(const DaemonState& state, DaemonLink& link);
    [[nodiscard]] std::string_view active_playlist_id() const { return active_playlist_id_; }
    [[nodiscard]] std::string_view active_playlist_name() const { return active_playlist_name_; }

    // The section whose keys were pressed, if it can be opened. Not while a question
    // is up or a slider is held, as for mini_chord_pressed(). Only during a frame.
    [[nodiscard]] std::optional<Section> section_pressed(const DaemonState& state) const;

    // Sleeve only (#839): the playlists' covers are shown, not one's songs.
    [[nodiscard]] bool grid_open() const { return layout() == Layout::Sleeve && playlist_grid_; }
    // Sleeve only: the volume just changed, and the player says to what for a moment.
    [[nodiscard]] bool volume_shown() const;

  private:
    static constexpr ImGuiKeyChord kFindPlaylist = flags(ImGuiMod_Ctrl, ImGuiMod_Shift, ImGuiKey_F);

    void draw_middle(const Fonts& fonts, const DaemonState& state, LibraryState& lib,
                     DaemonLink& link);
    void draw_queue_panel(const Fonts& fonts, const DaemonState& state, bool adding,
                          DaemonLink& link, ImVec2 size);
    void remember_screen();
    void open_pressed_section(const DaemonState& state, LibraryState& lib);

    // The Sleeve layout (library_sleeve.cpp): all but the player, whose top in the window
    // it returns.
    [[nodiscard]] float draw_sleeve(const Fonts& fonts, const DaemonState& state, LibraryState& lib,
                                    DaemonLink& link);
    void draw_top_bar(const DaemonState& state, LibraryState& lib, float height);
    void draw_library_chips(const DaemonState& state, LibraryState& lib);
    void draw_sleeve_library(const Fonts& fonts, const DaemonState& state, LibraryState& lib,
                             DaemonLink& link);
    void draw_playlist_grid(LibraryState& lib);
    void draw_dock(const DaemonState& state, std::uint64_t daemon_position, DaemonLink& link,
                   Screen& screen, float top);
    void go_to_playlists();
    void keep_focus_above(float bottom);

    void draw_side_bar(const Fonts& fonts, const DaemonState& state, LibraryState& lib);
    // Whether the side bar has it: Songs only when signed in.
    [[nodiscard]] bool has_section(Section section, const DaemonState& state) const;
    // What a click on it in the side bar does. It has to have it.
    void go_to(Section section, LibraryState& lib);
    // The box and the sort menu over the playlists, and the rows they leave.
    [[nodiscard]] const std::vector<std::size_t>&
    draw_playlist_tools(const std::shared_ptr<const PlaylistListPage>& page);
    void draw_playlist(const Fonts& fonts, const DaemonState& state, const LibraryState& lib,
                       DaemonLink& link);
    void follow_artist();
    void follow_item_page(bool signed_in);
    // The box above a playlist's songs (#623), and how many it found.
    void draw_find_box(std::span<const net::Song> tracks);
    // The rows to list and their order, or null for all of them in the playlist's own.
    [[nodiscard]] const std::vector<std::size_t>* rows_to_list() const {
        return find_.rows ? &*find_.rows : find_.sorted ? &*find_.sorted : nullptr;
    }
    // Keeps find_.playing_line, looking through the songs only when it can have changed.
    void follow_playing_line(std::span<const net::Song> tracks, std::uint64_t playing);
    // The button next to it that goes to the song that plays, when it's listed
    // and there's room (#724). Whether it was clicked.
    [[nodiscard]] bool draw_show_playing() const;
    void draw_signed_out(const Fonts& fonts, const DaemonState& state, DaemonLink& link) const;
    void draw_player_bar(const Fonts& fonts, const DaemonState& state,
                         std::uint64_t daemon_position, DaemonLink& link, Screen& screen);
    void queue_and_play(PlaylistQueue queue, std::string_view label, std::string_view playlist_id,
                        std::string_view playlist_name, const DaemonState& state, DaemonLink& link);
    // What stays over the queue's songs in a panel `width` wide: its name, Save, which
    // asks what to call a playlist of them (#725) unless one is `adding`, Clear and
    // autoplay.
    void draw_queue_head(const Fonts& fonts, const DaemonState& state, float width, bool adding,
                         DaemonLink& link);
    void send_queue_edit(const QueueEdit& edit, const DaemonState& state, DaemonLink& link);
    void close_panes();
    void open_songs_of(std::string_view playlist_id, LibraryState& lib);
    void forget_clicks();
    void clear_asked_queue();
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
    SignInPage* sign_in_page_ = nullptr;
    bool home_open_ = false;
    bool search_open_ = false;
    bool albums_open_ = false;
    bool settings_open_ = false;
    bool item_page_ = false;      // the albums view shows a page over one of them
    float covered_scroll_ = 0.0f; // where the pane under it was scrolled to
    std::optional<float> back_to_scroll_;
    bool scrolled_ = false;
    bool queue_open_ = false;
    bool mini_asked_ = false;
    bool playlist_grid_ = true;
    ImGuiID last_focus_ = 0;
    double volume_until_ = 0.0;
    std::optional<std::uint8_t> seen_volume_;
    LibraryScreen remembered_ = LibraryScreen::Playlists;
    std::optional<SentQueueEdit> last_queue_edit_;
    std::size_t open_ = 0;
    std::string open_id_;
    std::optional<std::size_t> picked_;
    struct Find {
        std::string playlist; // the one it's for: another one starts empty
        FindBox box;
        std::string words;                              // `rows` is for these...
        std::weak_ptr<const PlaylistTracksPage> tracks; // ...in these songs
        std::optional<std::vector<std::size_t>> rows;   // none while the box is empty
        SongOrder order;                                // from a click on a head (#685)
        SongOrder sorted_by;                            // `sorted` and `rows` are for this
        // Every row in that order, or none in the playlist's own.
        std::optional<std::vector<std::size_t>> sorted;
        // The line of the song that plays among those listed, or none; for song
        // `line_of`, and nothing there to look again.
        std::optional<std::size_t> playing_line;
        std::optional<std::uint64_t> line_of;
    };
    Find find_;
    FindBox playlist_find_;
    ListSort playlist_sort_ = ListSort::Name;
    ListOrder playlist_order_;
    bool scroll_to_top_ = false;
    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;

    std::string asked_playlist_id_;
    std::string asked_label_;
    RequestId asked_request_ = 0;
    std::optional<CommandOutcome> asked_outcome_;
    struct QueueChange {
        RequestId request = 0;
        bool same_playlist = false;
        std::string playlist_id;
        std::string playlist_name;
        std::optional<bool> done;

        // One that keeps the playlist.
        [[nodiscard]] static QueueChange keeping(RequestId request) {
            return {.request = request,
                    .same_playlist = true,
                    .playlist_id = {},
                    .playlist_name = {},
                    .done = {}};
        }
    };
    std::vector<QueueChange> pending_changes_;
    std::optional<std::uint32_t> pending_before_revision_;
    std::string active_playlist_id_;
    std::string active_playlist_name_;
    std::optional<std::uint32_t> active_playlist_revision_;
    std::uint32_t late_revisions_ = 0; // how many more of our own may come after it
    RequestId last_change_ = 0;        // the newest change that may bring one
    std::mt19937_64 rng_;

    int slider_volume_ = 0;
    float wheel_turned_ = 0.0f; // the part of a step the wheel has turned over it
    bool slider_held_ = false;

    SongMenu song_menu_{library_};

    RepeatButton repeat_;
    ShuffleButton shuffle_;
    AutoplayButton autoplay_;

    SeekBar seek_;
    bool time_left_ = false;
    float volume_width_ = 0.0f;
    float volume_gap_ = 0.0f;
};

} // namespace am::client
