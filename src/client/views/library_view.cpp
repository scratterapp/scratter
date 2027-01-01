#include "client/views/library_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/song_filter.hpp"
#include "client/views/auth_chip.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/drawing.hpp"
#include "client/views/volume_input.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/song_rows.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <string>
#include <string_view>
#include <utility>

namespace am::client {

namespace {

using common::AuthState;
using common::PlaybackState;

// The player bar's height, and the gap around it and the side bar, which
// float on the background as rounded panels; in em.
constexpr float kBarEms = 4.6f;
constexpr float kGapEms = 0.5f;

std::string_view playlist_label(const net::Playlist& playlist) {
    return playlist.name.empty() ? std::string_view{"Untitled playlist"} : playlist.name;
}

void draw_library_heading(const Fonts& fonts, float em) {
    small_caps(fonts, "APPLE MUSIC", palette::kTextDim);
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Your Library");
    ImGui::PopFont();
    ImGui::Dummy({0.0f, em * 0.4f});
}

// One line in the side bar, lit with the accent edge when `open`. Returns
// true when clicked.
bool side_bar_item(std::string_view label, bool open) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 size{ImGui::GetContentRegionAvail().x, em * 1.7f};
    const bool pressed = ImGui::InvisibleButton("##item", size, ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const ImVec2 far{at.x + size.x, at.y + size.y};
    if (open || hovered) {
        draw.AddRectFilled(at, far, to_u32(kRaised, open ? 1.0f : 0.5f), em * 0.4f);
    }
    if (open) {
        // Inside the highlight's rounded corners, with round ends of its own.
        draw.AddRectFilled({at.x + em * 0.15f, at.y + em * 0.45f},
                           {at.x + em * 0.15f + 3.0f, far.y - em * 0.45f}, to_u32(kText), 1.5f);
    }
    const float pad = em * 0.6f;
    if (draw_fitted(draw, {at.x + pad, at.y + (size.y - em) * 0.5f}, label, size.x - pad * 2.0f,
                    to_u32(open || hovered ? kText : kTextDim))) {
        ImGui::SetItemTooltip("%.*s", static_cast<int>(label.size()), label.data());
    }
    return pressed;
}

} // namespace

std::optional<Section> LibraryView::section_pressed(const DaemonState& state) const {
    const bool slider_held = ImGui::IsAnyItemActive() && !ImGui::GetIO().WantTextInput;
    if (slider_held || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) {
        return std::nullopt;
    }
    constexpr std::array kKeys{
        std::pair{ImGuiKey_1, Section::Home},     std::pair{ImGuiKey_2, Section::Search},
        std::pair{ImGuiKey_3, Section::Albums},   std::pair{ImGuiKey_4, Section::Songs},
        std::pair{ImGuiKey_5, Section::Settings},
    };
    for (const auto& [key, section] : kKeys) {
        if (ImGui::IsKeyChordPressed(flags(ImGuiMod_Ctrl, key)) && has_section(section, state)) {
            return section;
        }
    }
    return std::nullopt;
}

bool LibraryView::has_section(Section section, const DaemonState& state) const {
    switch (section) {
    case Section::Home:
        return home_ != nullptr;
    case Section::Search:
        return search_ != nullptr;
    case Section::Albums:
        return albums_ != nullptr;
    case Section::Songs:
        return state.has_auth && state.auth == AuthState::SignedIn;
    case Section::Settings:
        return settings_ != nullptr;
    }
    return false;
}

void LibraryView::go_to(Section section, LibraryState& lib) {
    switch (section) {
    case Section::Home:
        if (!home_open_ || item_page_) {
            close_panes();
            home_open_ = true;
            home_->opened();
        }
        break;
    case Section::Search:
        if (!search_open_ || item_page_ || search_->artist_open()) {
            close_panes();
            search_open_ = true;
        }
        search_->focus_box();
        break;
    case Section::Albums:
        albums_->show_all(); // from an album's page too
        song_menu_.stay_here();
        if (!albums_open_ || item_page_) {
            close_panes();
            albums_open_ = true;
        }
        break;
    case Section::Songs:
        if (!songs_open() || grid_open() || home_open_ || search_open_ || albums_open_ ||
            settings_open_) {
            open_songs_of(kLibrarySongsId, lib);
        }
        break;
    case Section::Settings:
        if (!settings_open_) {
            close_panes();
            settings_open_ = true;
        }
        break;
    }
}

void LibraryView::open_screen(LibraryScreen screen) {
    if (screen == LibraryScreen::Home && home_ != nullptr) {
        home_open_ = true;
    } else if (screen == LibraryScreen::Search && search_ != nullptr) {
        // The box doesn't take the keyboard: space still plays and pauses.
        search_open_ = true;
    } else if (screen == LibraryScreen::Albums && albums_ != nullptr) {
        albums_open_ = true;
    } else {
        return;
    }
    remembered_ = screen;
}

void LibraryView::set_queue_open(bool open) {
    queue_open_ = open && queue_ != nullptr;
    if (queue_open_) {
        queue_->scroll_to_current();
    }
}

void LibraryView::follow(const DaemonState& state) {
    song_menu_.follow(state);
    if (home_ != nullptr && state.has_auth && state.auth != AuthState::SignedIn) {
        home_->forget_play(); // or its station's answer would show at the next sign-in
    }
    // A new daemon connection: any queue feedback from before it no longer applies.
    if (state.connection_count != seen_connection_) {
        seen_connection_ = state.connection_count;
        results_after_ = state.last_result ? state.last_result->id : 0;
        clear_asked_queue();
        clear_active_playlist();
    }

    // Track the error banner for the open playlist's newest ReplaceQueue request.
    if (asked_request_ != 0 && !asked_outcome_ && state.last_result) {
        if (state.last_result->id == asked_request_) {
            asked_outcome_ = state.last_result->outcome;
        } else if (state.last_result->id > asked_request_) {
            clear_asked_queue();
        }
    }

    follow_active_playlist(state);
}

// Independently of the error banner, so switching playlists or adjusting volume
// while ReplaceQueue is in flight can't leave a failed playlist marked active.
// Every external LoadTrackReq / QueueReplaceReq / QueueAppendReq the daemon
// accepts moves queue_revision by one. A change that keeps the playlist may move
// nothing: shuffle was already on, say (#751).
void LibraryView::follow_active_playlist(const DaemonState& state) {
    const std::uint32_t moved = !state.has_queue || !pending_before_revision_
                                    ? static_cast<std::uint32_t>(pending_changes_.size())
                                    : state.queue_revision - *pending_before_revision_;
    std::uint32_t done = 0;
    std::uint32_t replaced = 0;
    bool waiting = false;
    for (QueueChange& change : pending_changes_) {
        if (!change.done && state.last_result) {
            if (state.last_result->id == change.request) {
                change.done = state.last_result->outcome == CommandOutcome::Ok;
            } else if (state.last_result->id > change.request) {
                // Its answer went by unseen. IPC is ordered: if it worked, its
                // QueueChangedEvent arrived before this newer command's answer.
                change.done = moved > done;
            }
        }
        waiting = waiting || !change.done;
        done += change.done.value_or(false) ? 1U : 0U;
        replaced += change.done.value_or(false) && !change.same_playlist ? 1U : 0U;
    }
    // The revision is only compared once all of them are answered: until then
    // it can't be told whose change it was.
    if (waiting || moved < replaced) {
        return;
    }
    if (done > 0) {
        for (QueueChange& change : pending_changes_) {
            if (*change.done && !change.same_playlist) {
                active_playlist_id_ = std::move(change.playlist_id);
                active_playlist_name_ = std::move(change.playlist_name);
            }
        }
        active_playlist_revision_ =
            state.has_queue ? std::optional<std::uint32_t>{state.queue_revision} : std::nullopt;
        // Each change's revision follows its answer, so these may still be coming.
        late_revisions_ = moved < done ? done - moved : 0;
        last_change_ = pending_changes_.back().request;
    }
    clear_pending_changes();
    if (!active_playlist_id_.empty() && state.has_queue && active_playlist_revision_ &&
        state.queue_revision != *active_playlist_revision_) {
        const std::uint32_t more = state.queue_revision - *active_playlist_revision_;
        if (more <= late_revisions_) {
            late_revisions_ -= more;
            active_playlist_revision_ = state.queue_revision;
        } else {
            clear_active_playlist();
        }
    }
    // A newer command's answer comes after all of them.
    if (state.last_result && state.last_result->id > last_change_) {
        late_revisions_ = 0;
    }
}

void LibraryView::play_when_ready(const DaemonState& state, DaemonLink& link) {
    shuffle_.follow(state); // draw() may not have run since it changed
    std::mt19937_64* const shuffle = shuffle_.shown() ? &rng_ : nullptr;
    std::optional<ItemPlayer::Play> play =
        home_ != nullptr ? home_->take_play(shuffle) : std::nullopt;
    if (!play && search_ != nullptr) {
        play = search_->take_play(shuffle);
    }
    if (play) {
        queue_and_play(std::move(play->queue), play->name, play->id, play->name, state, link);
    }
    // After the play, so what was added while it loaded isn't replaced by it.
    song_menu_.send_ready(state, library_, link);
    // A song added to the end leaves the playlist that plays the one playing.
    if (const std::optional<RequestId> added = song_menu_.take_added()) {
        keep_active_playlist(*added, state);
    }
}

void LibraryView::draw(const Fonts& fonts, const DaemonState& state,
                       const TelemetryReader& telemetry, DaemonLink& link, PlayerKeys keys,
                       Screen& screen) {
    // The player's keys work here too: space plays or pauses, left and right
    // go back and skip ahead, up and down change the volume.
    // The place in the song first: Next pressed in the same frame starts another.
    const std::uint64_t daemon_position =
        telemetry.mapped() ? telemetry.snapshot().pts_micros : state.position_micros;
    const std::uint64_t length = has_loaded_track(state) ? state.track_duration_micros : 0;
    seek_.follow(state, daemon_position, length);
    seek_.skip(keys.skips, daemon_position, length, link);
    if (keys.toggle && has_loaded_track(state)) {
        link.toggle();
    }
    for (int i = 0; has_loaded_track(state) && i < keys.previous_presses; ++i) {
        link.previous();
    }
    for (int i = 0; has_loaded_track(state) && i < keys.next_presses; ++i) {
        link.next();
    }
    if (keys.volume_steps != 0) {
        link.set_volume(step_volume(state.volume_percent, keys.volume_steps));
    }
    if (keys.mute) {
        link.set_volume(link.mute_or_unmute(state.volume_percent));
    }

    follow(state);
    shuffle_.follow(state); // before the panes, which may turn it on

    if (keys.shuffle) {
        shuffle_.press(link);
        if (const std::optional<RequestId> asked = shuffle_.take_request()) {
            keep_active_playlist(*asked, state);
        }
    }
    repeat_.follow(state);
    if (keys.repeat) {
        repeat_.press(link);
    }
    if (keys.queue) {
        set_queue_open(!queue_open_);
    }

    // Keep the user library in sync with the daemon's sign-in state.
    if (state.has_auth) {
        if (state.auth == AuthState::SignedIn) {
            library_.load();
        } else {
            library_.clear();
            open_ = 0;
            open_id_.clear();
            playlist_grid_ = true;
            picked_.reset();
            clear_asked_queue();
            clear_active_playlist();
            playlist_find_.clear();
            if (albums_ != nullptr) {
                albums_->clear_find();
            }
        }
    }

    LibraryState lib = library_.state();
    if (lib.status == LibraryStatus::Idle) {
        open_ = 0;
        open_id_.clear();
        picked_.reset();
        clear_asked_queue();
        clear_active_playlist();
    }
    const bool has_playlists =
        lib.status == LibraryStatus::Ready && lib.playlists && !lib.playlists->playlists.empty();
    if (has_playlists || (lib.status == LibraryStatus::Ready && songs_open())) {
        const auto& playlists = lib.playlists->playlists;
        const auto found = std::ranges::find(playlists, open_id_, &net::Playlist::id);
        if (songs_open()) {
            open_ = 0;
        } else if (found != playlists.end()) {
            open_ = static_cast<std::size_t>(found - playlists.begin());
        } else {
            open_ = 0;
            open_id_ = std::string{playlists[0].id};
            picked_.reset();
        }
        // Not for songs that aren't shown, as when the window opens on another
        // screen (#684).
        const bool shown =
            !home_open_ && !search_open_ && !albums_open_ && !settings_open_ && !grid_open();
        const bool need_tracks =
            shown && (lib.open_playlist_id != open_id_ || lib.tracks_status == TracksStatus::Idle);
        if (need_tracks) {
            library_.open_playlist(open_id_);
            lib = library_.state();
        }
    } else {
        open_ = 0;
    }

    if (find_.playlist != open_id_) {
        FindBox box = find_.box;
        box.clear();
        find_ = {};
        find_.playlist = open_id_;
        find_.box = box;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    constexpr ImGuiWindowFlags kFlags = flags(
        ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoSavedSettings,
        ImGuiWindowFlags_NoBringToFrontOnFocus, ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::Begin("library", nullptr, kFlags);
    ImGui::PopStyleVar();
    // Looks as usual, but takes no click that was meant for the menu over it.
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f);
    ImGui::BeginDisabled(song_menu_.eats_click());
    ImGui::PopStyleVar(); // or nothing in the window grays out

    const float em = ImGui::GetFontSize();
    const ImVec2 size = ImGui::GetWindowSize();
    const float gap = em * kGapEms;
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, em * 0.8f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {em * 0.6f, em * 0.25f});
    float note_bottom = 0.0f; // in the window
    if (layout() == Layout::Sleeve) {
        note_bottom = draw_sleeve(fonts, state, lib, link);
    } else {
        const float side_width = std::clamp(size.x * 0.24f, em * 10.0f, em * 15.0f);
        // Above the player bar, with a gap over, under and beside it.
        const float upper_height = std::max(0.0f, size.y - em * kBarEms - gap * 3.0f);

        // Side bar, a rounded panel in the raised surface color (ImGuiCol_ChildBg).
        ImGui::SetCursorPos({gap, gap});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 0.8f, em * 1.5f});
        ImGui::BeginChild("##side", {side_width - gap, upper_height},
                          ImGuiChildFlags_AlwaysUseWindowPadding);
        draw_side_bar(fonts, state, lib);
        remember_screen();
        ImGui::EndChild();
        ImGui::PopStyleVar();

        // The open playlist (or search), on the plain background, scrolling on its own.
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 2.2f, em * 2.0f});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, palette::kBackground);
        if (scroll_to_top_) {
            ImGui::SetNextWindowScroll({0.0f, 0.0f});
            scroll_to_top_ = false;
        }
        // With the queue panel open, the middle gives up its right-hand side to it.
        const bool queue_panel = queue_open_ && queue_ != nullptr;
        // Never most of a narrow window, however large the text (#683).
        const float queue_width =
            queue_panel
                ? std::min(std::clamp(size.x * 0.30f, em * 16.0f, em * 24.0f), size.x * 0.45f)
                : 0.0f;
        ImGui::BeginChild("##playlist", {-queue_width, upper_height},
                          ImGuiChildFlags_AlwaysUseWindowPadding);
        draw_middle(fonts, state, lib, link);
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();

        if (queue_panel) {
            ImGui::SameLine(0.0f, 0.0f);
            draw_queue_panel(fonts, state, lib.add.status == SongAddStatus::Adding, link,
                             {queue_width - gap, upper_height});
        }
        note_bottom = gap + upper_height;
    }

    ImGui::PopStyleVar(2);

    // A song added to the end leaves the playlist that plays the one playing.
    if (const std::optional<RequestId> added = song_menu_.take_added()) {
        keep_active_playlist(*added, state);
    }

    if (layout() == Layout::Sleeve) {
        draw_dock(state, daemon_position, link, screen, note_bottom);
    } else {
        draw_player_bar(fonts, state, daemon_position, link, screen);
    }
    song_menu_.draw_dialog();
    const ImVec2 window_at = ImGui::GetWindowPos();
    song_menu_.draw_note(window_at.x + size.x * 0.5f, window_at.y + note_bottom - em * 0.6f,
                         size.x - gap * 4.0f);
    ImGui::EndDisabled();
    ImGui::End();
}

// What the middle's window shows.
void LibraryView::draw_middle(const Fonts& fonts, const DaemonState& state, LibraryState& lib,
                              DaemonLink& link) {
    const bool signed_in = state.has_auth && state.auth == AuthState::SignedIn;
    // Why the last thing played as a whole didn't start, for where it was
    // clicked; empty when it did, or was something else.
    const auto refused = [&](std::string_view clicked) {
        return asked_outcome_ && *asked_outcome_ != CommandOutcome::Ok &&
                       asked_playlist_id_ == clicked
                   ? song_answer_line(asked_outcome_)
                   : std::string_view{};
    };
    // Over the pane it was opened from, which stays lit in the side bar.
    const bool page_was_open = albums_ != nullptr && albums_->page_open();
    const bool artist_was_open = search_ != nullptr && search_->artist_open();
    item_page_ = item_page_ && signed_in && page_was_open;
    if (home_open_ && !item_page_ && home_ != nullptr && signed_in) {
        const RequestId before = home_->asked_station();
        home_->draw(fonts, state, link, refused(home_->asked_id()), song_menu_);
        if (search_ != nullptr && home_->asked_station() != before) {
            search_->forget_play(); // the station plays instead
        }
    } else if ((albums_open_ || item_page_) && albums_ != nullptr && signed_in) {
        if (layout() == Layout::Sleeve && !item_page_ && !page_was_open) {
            draw_library_chips(state, lib);
        }
        if (const auto play = albums_->draw(fonts, state, link, song_menu_, active_playlist_id_,
                                            refused(albums_->open_id()), asked_label_)) {
            if (play->shuffled) {
                turn_shuffle_on(state, link);
            }
            // Its Play starts with any song while shuffled, as a playlist's does.
            const std::span<const net::Song> tracks{play->songs->tracks};
            const std::optional<std::size_t> first =
                !play->row && shuffle_.shown() ? random_playable_row(tracks, rng_) : play->row;
            queue_and_play(build_playlist_queue(tracks, first), play->label, play->id, play->name,
                           state, link);
        }
    } else if (search_open_ && search_ != nullptr) {
        const RequestId before = search_->asked_request();
        search_->draw(fonts, state, link, song_menu_, refused(search_->asked_id()));
        if (home_ != nullptr && search_->asked_request() != before) {
            home_->forget_play(); // a song from the search plays instead
        }
        if (auto play = search_->take_artist_play()) {
            queue_and_play(std::move(play->queue), play->name, play->id, play->name, state, link);
        }
    } else if (settings_open_ && settings_ != nullptr) {
        settings_->draw(fonts, state, link);
    } else if (layout() == Layout::Sleeve) {
        draw_sleeve_library(fonts, state, lib, link);
    } else {
        draw_playlist(fonts, state, lib, link);
    }
    // A page opened, or Back from one.
    if ((albums_ != nullptr && albums_->page_open() != page_was_open) ||
        (search_ != nullptr && search_->artist_open() != artist_was_open)) {
        song_menu_.stay_here();
    }
    follow_artist();
    follow_item_page(signed_in);
}

// The queue, a rounded panel like the side bar, down the right. Its name and buttons stay
// while the rest scrolls.
void LibraryView::draw_queue_panel(const Fonts& fonts, const DaemonState& state, bool adding,
                                   DaemonLink& link, ImVec2 size) {
    const float em = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild("##queue", size, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar(); // or the tooltips in it have none either
    draw_queue_head(fonts, state, size.x, adding, link);
    ImGui::SetCursorPos({0.0f, em * 3.1f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 1.2f, 0.0f});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4{}); // the panel's is there already
    ImGui::BeginChild("##rows", {0.0f, 0.0f}, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (const std::optional<QueueEdit> edit = queue_->draw(fonts, state)) {
        send_queue_edit(*edit, state, link);
    }
    if (const std::optional<QueueView::Linked> song = queue_->take_linked()) {
        song_menu_.picked_elsewhere();
        song_menu_.copy_link(song->catalog_id, song->title);
    }
    ImGui::EndChild();
    ImGui::EndChild();
}

void LibraryView::remember_screen() {
    if (!settings_open_) {
        remembered_ = home_open_     ? LibraryScreen::Home
                      : search_open_ ? LibraryScreen::Search
                      : albums_open_ ? LibraryScreen::Albums
                                     : LibraryScreen::Playlists;
    }
}

void LibraryView::open_pressed_section(const DaemonState& state, LibraryState& lib) {
    if (const std::optional<Section> section = section_pressed(state)) {
        go_to(*section, lib);
        // Or the keys pressed next stay ImGui's, not the player's.
        ImGui::SetNavCursorVisible(false);
    }
}

// Opens the page Go to artist asked for, in Search. In the middle's window.
void LibraryView::follow_artist() {
    const std::optional<SongMenu::Artist> artist = song_menu_.take_artist();
    if (!artist || search_ == nullptr) {
        return;
    }
    // Where Back scrolls Search's results to.
    std::optional<float> results_scroll = 0.0f;
    if (search_open_) {
        if (search_->artist_open()) {
            results_scroll.reset();
        } else {
            results_scroll = item_page_ ? covered_scroll_ : ImGui::GetScrollY();
        }
    }
    close_panes();
    search_open_ = true;
    search_->show_artist(artist->id, artist->name, results_scroll);
    scrolled_ = true; // one more frame, to draw it
}

// Opens the page Show songs asked for, and puts the pane it covered back where it
// was scrolled to once that page is closed. In the middle's window.
void LibraryView::follow_item_page(bool signed_in) {
    if (back_to_scroll_) {
        ImGui::SetScrollY(*back_to_scroll_);
        back_to_scroll_.reset();
        scrolled_ = true;
    }
    if (std::optional<ShownItem> item = song_menu_.take_shown();
        item && signed_in && albums_ != nullptr) {
        covered_scroll_ = ImGui::GetScrollY();
        const bool artist = search_open_ && search_->artist_open();
        albums_->show(std::move(*item), home_open_     ? "Back to Home"
                                        : artist       ? "Back to the artist"
                                        : search_open_ ? "Back to Search"
                                        : albums_open_ ? "All albums"
                                        : grid_open()  ? "All playlists"
                                        : songs_open() ? "Back to Songs"
                                                       : "Back to the playlist");
        item_page_ = true;
        scroll_to_top_ = true;
        song_menu_.stay_here();
    } else if (item_page_ && !albums_->page_open()) {
        item_page_ = false;
        back_to_scroll_ = covered_scroll_;
        song_menu_.picked_elsewhere(); // a double-click's second isn't for what's under it
    }
}

void LibraryView::draw_side_bar(const Fonts& fonts, const DaemonState& state, LibraryState& lib) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + em * 0.6f);
    draw_app_label(fonts);
    ImGui::Dummy({0.0f, em * 0.8f});

    open_pressed_section(state, lib);
    if (home_ != nullptr) {
        ImGui::PushID("home");
        if (side_bar_item("Home", home_open_)) {
            go_to(Section::Home, lib);
        }
        ImGui::PopID();
    }
    if (search_ != nullptr) {
        ImGui::PushID("search");
        if (side_bar_item("Search", search_open_)) {
            go_to(Section::Search, lib);
        }
        ImGui::PopID();
    }
    if (albums_ != nullptr) {
        ImGui::PushID("albums");
        if (side_bar_item("Albums", albums_open_)) {
            go_to(Section::Albums, lib);
        }
        ImGui::PopID();
    }
    const bool signed_in = has_section(Section::Songs, state);
    if (signed_in) {
        const bool other_pane = home_open_ || search_open_ || albums_open_ || settings_open_;
        ImGui::PushID("songs");
        if (side_bar_item("Songs", songs_open() && !other_pane)) {
            go_to(Section::Songs, lib);
        }
        ImGui::PopID();
    }
    if (settings_ != nullptr) {
        ImGui::PushID("settings");
        if (side_bar_item("Settings", settings_open_)) {
            go_to(Section::Settings, lib);
        }
        ImGui::PopID();
    }

    ImGui::Dummy({0.0f, em * 0.8f});
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + em * 0.6f);
    small_caps(fonts, "PLAYLISTS", kTextDim);
    ImGui::Dummy({0.0f, em * 0.1f});

    // When no playlists are listed (signed out, loading, failed, or empty),
    // still offer a clickable item so the user can always return from Search
    // or Settings to the library pane.
    const bool pane_open = home_open_ || search_open_ || albums_open_ || settings_open_;
    if (!signed_in) {
        ImGui::PushID("library_signed_out");
        const std::string_view label = state.has_auth && state.auth == AuthState::SignedOut
                                           ? std::string_view{"Sign in to view"}
                                           : std::string_view{"Your Library"};
        if (side_bar_item(label, !pane_open) && pane_open) {
            close_panes();
        }
        ImGui::PopID();
        return;
    }

    if (lib.status == LibraryStatus::Loading) {
        ImGui::PushID("library_loading");
        if (side_bar_item("Loading\xE2\x80\xA6", !pane_open) && pane_open) {
            close_panes();
        }
        ImGui::PopID();
        return;
    }

    if (!lib.playlists || lib.playlists->playlists.empty()) {
        ImGui::PushID("library_empty");
        const bool open = !pane_open && !songs_open();
        if (side_bar_item("Your Library", open) && !open) {
            if (songs_open()) {
                open_id_.clear();
                picked_.reset();
            }
            close_panes();
        }
        ImGui::PopID();
        return;
    }

    const auto& playlists = lib.playlists->playlists;
    const std::vector<std::size_t>& shown = draw_playlist_tools(lib.playlists);
    if (shown.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextWrapped("No playlist has those words");
        ImGui::PopStyleColor();
        return;
    }
    const float row_height = em * 1.7f + ImGui::GetStyle().ItemSpacing.y;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(shown.size()), row_height);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const std::size_t i = shown[static_cast<std::size_t>(row)];
            ImGui::PushID(static_cast<int>(i));
            const bool open = !pane_open && playlists[i].id == open_id_;
            if (side_bar_item(playlist_label(playlists[i]), open) && !open) {
                open_ = i;
                open_songs_of(playlists[i].id, lib);
            }
            ImGui::PopID();
        }
    }
}

const std::vector<std::size_t>&
LibraryView::draw_playlist_tools(const std::shared_ptr<const PlaylistListPage>& page) {
    const float em = ImGui::GetFontSize();
    // Beside each other where there's room: not in the side bar.
    const bool wide = ImGui::GetContentRegionAvail().x > em * 27.0f;
    find_box("Find a playlist", playlist_find_, kFindPlaylist, "Ctrl+Shift+F",
             wide ? em * 16.0f : -FLT_MIN);
    if (wide) {
        ImGui::SameLine(0.0f, em * 0.8f);
    }
    sort_menu(playlist_sort_, false, wide ? em * 10.0f : -FLT_MIN);
    ImGui::Dummy({0.0f, em * 0.2f});
    return playlist_order_.rows(page, playlist_find_.words(), playlist_sort_, [&] {
        std::vector<ListNames> names;
        names.reserve(page->playlists.size());
        for (const net::Playlist& playlist : page->playlists) {
            names.push_back(
                {.name = playlist_label(playlist), .artist = {}, .added = playlist.added});
        }
        return names;
    });
}

void LibraryView::open_songs_of(std::string_view playlist_id, LibraryState& lib) {
    if (open_id_ != playlist_id) {
        picked_.reset();
        open_id_ = std::string{playlist_id};
    }
    close_panes();
    playlist_grid_ = false;
    library_.open_playlist(open_id_);
    // Refresh this frame's snapshot so draw_playlist() doesn't flash the
    // previous playlist's track state for a frame.
    lib = library_.state();
}

void LibraryView::draw_signed_out(const Fonts& fonts, const DaemonState& state,
                                  DaemonLink& link) const {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    draw_library_heading(fonts, em);

    if (!state.has_auth || state.auth == AuthState::Checking) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Checking Apple ID sign-in\xE2\x80\xA6");
        ImGui::PopStyleColor();
        return;
    }
    if (state.auth == AuthState::SigningIn) {
        if (sign_in_page_ != nullptr) {
            sign_in_help(*sign_in_page_, state, link);
            return;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Finish signing in to Apple Music in your browser\xE2\x80\xA6");
        ImGui::PopStyleColor();
        return;
    }
    if (state.auth == AuthState::SignedOut) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("Sign in with your Apple ID to browse your Apple Music playlists.");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Dummy({0.0f, em * 0.6f});
        if (chip("Sign in", true)) {
            link.sign_in();
        }
        // The newest answer, when it's a no to that button: a daemon whose
        // browser didn't start stays signed out (#308).
        if (state.last_result && state.last_result->id > results_after_ &&
            state.last_result->command == Command::SignIn) {
            const std::string failure = command_failure_text(*state.last_result, state.auth);
            if (!failure.empty()) {
                ImGui::Dummy({0.0f, em * 0.6f});
                ImGui::PushStyleColor(ImGuiCol_Text, kAlert);
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(failure.c_str(), failure.c_str() + failure.size());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
            }
        }
        return;
    }

    // AuthState::Unavailable
    const std::string_view reason = auth_explanation(state.auth, state.auth_problem);
    ImGui::PushStyleColor(ImGuiCol_Text, kAlert);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(reason.data(), reason.data() + reason.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    if (keyring_refused(state.auth, state.auth_problem)) {
        ImGui::Dummy({0.0f, em * 0.6f});
        if (chip("Check keyring", true)) {
            link.check_sign_in();
        }
    }
}

void LibraryView::draw_queue_head(const Fonts& fonts, const DaemonState& state, float width,
                                  bool adding, DaemonLink& link) {
    const float em = ImGui::GetFontSize();
    const float radius = em * 1.05f;
    const float chip_y = em * 0.8f + radius - ImGui::GetFrameHeight() * 0.5f;
    float left = width - em * 1.2f; // where the buttons begin
    bool fits = true;
    // A chip to the left of the ones before it, when there's room. After one that
    // doesn't fit none comes, also not a narrower one.
    const auto chip_before = [&](const char* label, const char* tooltip) {
        const float chip_left = left - ImGui::CalcTextSize(label).x - em * 1.8f; // chip()'s
        fits = fits && chip_left >= em * 0.6f;
        if (!fits) {
            return false;
        }
        ImGui::SetCursorPos({chip_left, chip_y});
        left = chip_left - em * 0.4f;
        const bool clicked = chip(label, false);
        ImGui::SetItemTooltip("%s", tooltip);
        return clicked;
    };
    autoplay_.follow(state);
    if (autoplay_.offered()) {
        left -= radius * 2.0f;
        ImGui::SetCursorPos({left, em * 0.8f});
        autoplay_.draw("##autoplay", radius, link);
        left -= em * 0.6f;
        // A daemon from before autoplay doesn't know QueueClearReq either.
        if (state.queue_list && state.queue_list->items.size() > 1 &&
            chip_before("Clear", "Take out every song but the one that plays")) {
            send_queue_edit({.kind = QueueEdit::Kind::Clear}, state, link);
        }
    }
    const auto is_song = [](const common::QueueItem& item) {
        return item.source == common::TrackSource::Catalog && item.catalog_id != 0;
    };
    if (state.has_auth && state.auth == AuthState::SignedIn && state.queue_list &&
        std::ranges::any_of(state.queue_list->items, is_song)) {
        // One add at a time, as in a song's menu.
        ImGui::BeginDisabled(adding);
        if (chip_before("Save", adding ? "Something else is still being added"
                                       : "Make a playlist of these songs")) {
            std::vector<std::uint64_t> songs;
            songs.reserve(state.queue_list->items.size());
            for (const common::QueueItem& item : state.queue_list->items) {
                if (is_song(item)) {
                    songs.push_back(item.catalog_id);
                }
            }
            song_menu_.name_playlist(std::move(songs));
        }
        ImGui::EndDisabled();
    }
    // The queue's own heading is under it, so in a narrow panel it can go.
    ImGui::PushFont(fonts.body_bold, kBodySize * 0.72f); // small_caps()'s
    const float name_width = ImGui::CalcTextSize("PLAY QUEUE").x;
    ImGui::PopFont();
    if (em * 1.2f + name_width < left) {
        ImGui::SetCursorPos({em * 1.2f, em * 1.5f});
        small_caps(fonts, "PLAY QUEUE", palette::kTextDim);
    }
}

void LibraryView::send_queue_edit(const QueueEdit& edit, const DaemonState& state,
                                  DaemonLink& link) {
    RequestId request = 0;
    switch (edit.kind) {
    case QueueEdit::Kind::Play:
        forget_clicks();
        request = link.play_from_queue(edit.index, edit.revision);
        break;
    case QueueEdit::Kind::Remove:
        request = link.remove_from_queue(edit.index, edit.revision);
        break;
    case QueueEdit::Kind::Clear:
        request = link.clear_queue();
        break;
    case QueueEdit::Kind::Move:
        request = link.move_in_queue(edit.index, edit.to, edit.revision);
        break;
    }
    if (edit.from_menu) {
        song_menu_.picked_elsewhere();
    }
    last_queue_edit_ = SentQueueEdit{.request = request, .edit = edit};
    song_menu_.watch(request);
    // The rest of the songs are still the playlist's. Playing one doesn't change
    // the queue, so there's no new revision to wait for; taking the only one out
    // leaves nothing of the playlist.
    const bool last_one = state.queue_list && state.queue_list->items.size() == 1;
    if (edit.kind != QueueEdit::Kind::Play && !last_one) {
        keep_active_playlist(request, state);
    }
}

void LibraryView::keep_active_playlist(RequestId request, const DaemonState& state) {
    if (!active_playlist_id_.empty() || !pending_changes_.empty()) {
        add_pending_change(QueueChange::keeping(request), state);
    }
}

void LibraryView::turn_shuffle_on(const DaemonState& state, DaemonLink& link) {
    shuffle_.turn_on(link);
    if (const std::optional<RequestId> asked = shuffle_.take_request()) {
        add_pending_change(QueueChange::keeping(*asked), state); // even if none plays yet
    }
}

void LibraryView::add_pending_change(QueueChange change, const DaemonState& state) {
    if (pending_changes_.empty()) {
        pending_before_revision_ =
            state.has_queue ? std::optional<std::uint32_t>{state.queue_revision} : std::nullopt;
    }
    pending_changes_.push_back(std::move(change));
}

void LibraryView::close_panes() {
    home_open_ = false;
    search_open_ = false;
    albums_open_ = false;
    settings_open_ = false;
    item_page_ = false;
    back_to_scroll_.reset();
    scroll_to_top_ = true;
    song_menu_.stay_here();
}

void LibraryView::forget_clicks() {
    if (home_ != nullptr) {
        home_->forget_play();
    }
    if (search_ != nullptr) {
        search_->forget_play();
    }
}

void LibraryView::clear_asked_queue() {
    asked_playlist_id_.clear();
    asked_label_.clear();
    asked_request_ = 0;
    asked_outcome_.reset();
}

void LibraryView::clear_pending_changes() {
    pending_changes_.clear();
    pending_before_revision_.reset();
}

void LibraryView::clear_active_playlist() {
    clear_pending_changes();
    active_playlist_id_.clear();
    active_playlist_name_.clear();
    active_playlist_revision_.reset();
}

void LibraryView::queue_and_play(PlaylistQueue queue, std::string_view label,
                                 std::string_view playlist_id, std::string_view playlist_name,
                                 const DaemonState& state, DaemonLink& link) {
    if (queue.items.empty()) {
        return;
    }
    forget_clicks();
    asked_playlist_id_ = std::string{playlist_id};
    asked_label_ = std::string{label};
    asked_request_ =
        link.replace_queue(std::move(queue.items), queue.start_index, /*play_if_paused=*/true);
    asked_outcome_.reset();
    add_pending_change({.request = asked_request_,
                        .same_playlist = false,
                        .playlist_id = std::string{playlist_id},
                        .playlist_name = std::string{playlist_name},
                        .done = {}},
                       state);
}

namespace {

constexpr const char* kShowPlaying = "Show playing song";

float show_playing_width() {
    return ImGui::CalcTextSize(kShowPlaying).x + ImGui::GetFontSize() * 1.8f; // chip()'s
}

} // namespace

void LibraryView::draw_find_box(std::span<const net::Song> tracks) {
    const float em = ImGui::GetFontSize();
    const float gap = em * 0.8f;
    const std::string count =
        find_.rows ? std::to_string(find_.rows->size()) + " of " + std::to_string(tracks.size())
                   : std::string{};
    // The box makes room for what's beside it, down to a width that still works.
    const float avail = ImGui::GetContentRegionAvail().x;
    float beside = 0.0f;
    if (find_.rows) {
        beside += gap + ImGui::CalcTextSize(count.c_str()).x;
    }
    if (find_.playing_line) {
        beside += gap + show_playing_width();
    }
    find_box(songs_open() ? "Find in your songs" : "Find in this playlist", find_.box,
             flags(ImGuiMod_Ctrl, ImGuiKey_F), "Ctrl+F",
             std::min(avail, std::clamp(avail - beside, em * 9.0f, em * 16.0f)));
    if (find_.rows) {
        ImGui::SameLine(0.0f, gap);
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, palette::kTextDim);
        ImGui::TextUnformatted(count.c_str());
        ImGui::PopStyleColor();
    }
}

void LibraryView::follow_playing_line(std::span<const net::Song> tracks, std::uint64_t playing) {
    if (find_.line_of == playing) {
        return;
    }
    find_.line_of = playing;
    find_.playing_line.reset();
    const std::vector<std::size_t>* const rows = rows_to_list();
    const std::size_t count = rows != nullptr ? rows->size() : tracks.size();
    for (std::size_t line = 0; playing != 0 && line < count; ++line) {
        if (tracks[rows != nullptr ? (*rows)[line] : line].catalog_id == playing) {
            find_.playing_line = line;
            return;
        }
    }
}

bool LibraryView::draw_show_playing() const {
    if (!find_.playing_line) {
        return false;
    }
    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.8f);
    return show_playing_width() <= ImGui::GetContentRegionAvail().x && chip(kShowPlaying, false);
}

void LibraryView::draw_playlist(const Fonts& fonts, const DaemonState& state,
                                const LibraryState& lib, DaemonLink& link) {
    using namespace palette;
    if (!state.has_auth || state.auth != AuthState::SignedIn) {
        draw_signed_out(fonts, state, link);
        return;
    }

    const float em = ImGui::GetFontSize();
    if (lib.status == LibraryStatus::Idle || lib.status == LibraryStatus::Loading) {
        draw_library_heading(fonts, em);
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Loading your playlists\xE2\x80\xA6");
        ImGui::PopStyleColor();
        return;
    }

    if (lib.status == LibraryStatus::NoToken || lib.status == LibraryStatus::Failed) {
        draw_library_heading(fonts, em);
        ImGui::PushStyleColor(ImGuiCol_Text, kAlert);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(lib.message.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Dummy({0.0f, em * 0.6f});
        if (chip("Try again", true)) {
            library_.refresh();
        }
        return;
    }

    if (!songs_open() && (!lib.playlists || lib.playlists->playlists.empty())) {
        draw_library_heading(fonts, em);
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("No playlists in your library yet");
        ImGui::PopStyleColor();
        ImGui::Dummy({0.0f, em * 0.6f});
        if (chip("Refresh", false)) {
            library_.refresh();
        }
        return;
    }

    // All the library's songs look and play like one more playlist.
    const bool all_songs = songs_open();
    net::Playlist playlist;
    if (all_songs) {
        playlist.id = kLibrarySongsId;
        playlist.name = "Songs";
    } else {
        playlist = lib.playlists->playlists[open_];
    }
    const bool for_this_playlist = lib.open_playlist_id == playlist.id;
    const bool tracks_loading = for_this_playlist && lib.tracks_status == TracksStatus::Loading;
    const bool tracks_failed = for_this_playlist && lib.tracks_status == TracksStatus::Failed;
    const bool tracks_ready = for_this_playlist && lib.tracks_status == TracksStatus::Ready &&
                              lib.tracks && lib.tracks->playlist_id == playlist.id;
    const std::span<const net::Song> tracks = tracks_ready
                                                  ? std::span<const net::Song>{lib.tracks->tracks}
                                                  : std::span<const net::Song>{};

    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;

    // The header: cover, name, who made it and how long it is, Play and Refresh.
    const float cover = std::clamp((right - left) * 0.22f, em * 5.0f, em * 9.0f);
    const ImVec2 cover_at = ImGui::GetCursorScreenPos();
    draw_cover(draw, cover_at, cover, open_, covers_, playlist.artwork.url_template,
               playlist.artwork.width);
    ImGui::Dummy({cover, cover});
    ImGui::SameLine(0.0f, em * 1.6f);
    ImGui::SetCursorScreenPos({ImGui::GetCursorScreenPos().x, cover_at.y + em * 0.4f});
    ImGui::BeginGroup();
    small_caps(fonts, all_songs ? "YOUR LIBRARY" : "PLAYLIST", kTextDim);

    const std::string name =
        playlist.name.empty() ? std::string{"Untitled playlist"} : std::string{playlist.name};
    const float name_right = right;
    ImGui::PushFont(fonts.display, kBodySize * 3.2f);
    if (ImGui::CalcTextSize(name.c_str()).x > name_right - ImGui::GetCursorScreenPos().x) {
        ImGui::PopFont();
        ImGui::PushFont(fonts.display, kBodySize * 2.2f);
    }
    ImGui::PushTextWrapPos(name_right - ImGui::GetWindowPos().x);
    ImGui::TextUnformatted(name.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();

    std::string about;
    if (tracks_ready) {
        about = playlist_summary(tracks);
    } else if (tracks_loading) {
        about = "Loading songs\xE2\x80\xA6";
    }
    if (!playlist.curator.empty()) {
        about = about.empty() ? std::string{playlist.curator}
                              : std::string{playlist.curator} + "  \xC2\xB7  " + about;
    }
    if (!about.empty()) {
        ImGui::PushFont(fonts.display_italic, kBodySize * 1.3f);
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted(about.c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    if (tracks_ready && lib.tracks->cut_short) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::Text("There are more, but only the first %zu are listed", tracks.size());
        ImGui::PopStyleColor();
    }
    if (!playlist.description.empty()) {
        ImGui::Dummy({0.0f, em * 0.2f});
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::PushTextWrapPos(name_right - ImGui::GetWindowPos().x);
        ImGui::TextUnformatted(playlist.description.data(),
                               playlist.description.data() + playlist.description.size());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }

    const char* const no_songs =
        all_songs ? "No songs in your library yet" : "No songs in this playlist yet";

    if (asked_request_ != 0 && asked_playlist_id_ != playlist.id) {
        clear_asked_queue();
    }

    // Play queues the playlist's playable tracks through the daemon (#258).
    const bool can_play = tracks_ready && has_playable_tracks(tracks);
    const bool playlist_active = !active_playlist_id_.empty() && active_playlist_id_ == playlist.id;
    const bool playing_state =
        state.playback == PlaybackState::Playing || state.playback == PlaybackState::Buffering;
    const bool playlist_playing = playlist_active && playing_state;
    ImGui::Dummy({0.0f, em * 0.4f});
    ImGui::BeginDisabled(!can_play && !playlist_playing);
    if (chip(playlist_playing ? "Playing###play" : "Play###play", true)) {
        if (playlist_playing) {
            link.pause();
        } else if (playlist_active && state.playback == PlaybackState::Paused) {
            link.play();
        } else {
            // Shuffled, it starts with any of them, and the daemon shuffles the
            // rest (#468).
            const std::optional<std::size_t> first =
                shuffle_.shown() ? random_playable_row(tracks, rng_) : std::nullopt;
            queue_and_play(queue_in_order(tracks, find_.sorted, first), name, open_id_, name, state,
                           link);
        }
    }
    const char* const why_not = tracks_loading   ? "Loading songs\xE2\x80\xA6"
                                : tracks_failed  ? "Couldn't load the songs"
                                : tracks.empty() ? no_songs
                                                 : "None of these songs have a catalog id to play";
    if (playlist_playing) {
        ImGui::SetItemTooltip("Click to pause");
    } else if (!can_play) {
        ImGui::SetItemTooltip("%s", why_not);
    }
    ImGui::EndDisabled();
    chip_beside("Shuffle");
    ImGui::BeginDisabled(!can_play);
    if (chip("Shuffle", false)) {
        turn_shuffle_on(state, link);
        queue_and_play(queue_in_order(tracks, find_.sorted, random_playable_row(tracks, rng_)),
                       name, open_id_, name, state, link);
    }
    ImGui::SetItemTooltip("%s", can_play ? "Play it in a random order" : why_not);
    ImGui::EndDisabled();
    chip_beside("Refresh");
    if (chip("Refresh", false)) {
        picked_.reset();
        clear_asked_queue();
        library_.refresh();
    }
    ImGui::SetItemTooltip("Reload your library from Apple Music");
    if (asked_request_ != 0 && asked_outcome_.has_value() &&
        *asked_outcome_ != CommandOutcome::Ok) {
        const std::string_view answer = song_answer_line(asked_outcome_);
        if (!answer.empty()) {
            ImGui::Dummy({0.0f, em * 0.25f});
            const std::string line =
                "\xE2\x80\x9C" + asked_label_ + "\xE2\x80\x9D: " + std::string{answer};
            ImGui::PushStyleColor(ImGuiCol_Text, kAlert);
            ImGui::PushTextWrapPos(name_right - ImGui::GetWindowPos().x);
            ImGui::TextUnformatted(line.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndGroup();
    const float header_bottom = std::max(cover_at.y + cover, ImGui::GetItemRectMax().y);

    // The box keeps its place while the songs load, so they don't jump.
    const float find_y = header_bottom + em * 1.2f;
    ImGui::SetCursorScreenPos({left, find_y});
    bool show_playing = false;
    if (!tracks.empty()) {
        const std::uint64_t playing = playing_song(state);
        follow_playing_line(tracks, playing);
        draw_find_box(tracks);
        // Only worked out again for other words or songs, not every frame.
        const std::string_view words = find_.box.words();
        if (words != find_.words || find_.tracks.lock() != lib.tracks ||
            find_.sorted_by != find_.order) {
            find_.words = words;
            find_.tracks = lib.tracks;
            find_.sorted_by = find_.order;
            find_.line_of.reset();
            find_.sorted.reset();
            if (find_.order.by != SongColumn::Number) {
                find_.sorted = rows_in_order(tracks, find_.order);
            }
            find_.rows.reset();
            if (words.find_first_not_of(' ') != std::string_view::npos) {
                find_.rows = rows_with(tracks, words);
                if (find_.sorted) {
                    std::vector<char> has(tracks.size(), 0);
                    for (const std::size_t row : *find_.rows) {
                        has[row] = 1;
                    }
                    find_.rows = *find_.sorted;
                    std::erase_if(*find_.rows, [&](std::size_t row) { return has[row] == 0; });
                }
            }
        }
        follow_playing_line(tracks, playing);
        show_playing = draw_show_playing();
    }

    draw_song_heads(fonts, SongTable::Playlist, find_y + ImGui::GetFrameHeight() + em * 1.2f,
                    tracks.empty() ? nullptr : &find_.order);

    if (tracks_loading) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Loading songs\xE2\x80\xA6");
        ImGui::PopStyleColor();
        return;
    }
    if (tracks_failed) {
        ImGui::PushStyleColor(ImGuiCol_Text, kAlert);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(lib.tracks_message.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Dummy({0.0f, em * 0.4f});
        if (chip("Try again", true)) {
            library_.open_playlist(open_id_);
        }
        return;
    }
    if (tracks.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted(no_songs);
        ImGui::PopStyleColor();
        return;
    }

    if (find_.rows && find_.rows->empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("No song here has those words");
        ImGui::PopStyleColor();
        return;
    }

    // A song that was found plays the whole playlist from there, in the order shown.
    const std::vector<std::size_t>* const only = rows_to_list();
    if (show_playing && find_.playing_line) {
        const float y =
            ImGui::GetCursorPosY() + static_cast<float>(*find_.playing_line) * song_row_height();
        ImGui::SetScrollY(std::max(0.0f, y - ImGui::GetWindowHeight() * 0.4f));
        scrolled_ = true;
    }
    if (const auto row = draw_song_rows(tracks, SongTable::Playlist, picked_, playing_song(state),
                                        song_menu_, link, only)) {
        const std::string_view title = tracks[*row].title;
        queue_and_play(queue_in_order(tracks, find_.sorted, row),
                       title.empty() ? std::string_view{name} : title, open_id_, name, state, link);
    }
}

void LibraryView::draw_player_bar(const Fonts& fonts, const DaemonState& state,
                                  std::uint64_t daemon_position, DaemonLink& link, Screen& screen) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const ImVec2 window_at = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    const float bar_height = em * kBarEms;
    const float gap = em * kGapEms;
    // A rounded panel along the bottom, like the side bar over it.
    const float top = window_at.y + size.y - gap - bar_height;
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    draw.AddRectFilled({window_at.x + gap, top}, {window_at.x + size.x - gap, top + bar_height},
                       to_u32(kSurface), em * 0.8f);

    const bool playing =
        state.playback == PlaybackState::Playing || state.playback == PlaybackState::Buffering;

    // What plays, on the left. A click there goes back to the now-playing view.
    const float mini = bar_height - em * 1.6f;
    const ImVec2 mini_at{window_at.x + em * 1.2f, top + em * 0.8f};
    // The middle controls: Previous, play/pause and next, with shuffle and
    // repeat outside them.
    const float center_x = window_at.x + size.x * 0.5f;
    const float radius = em * 1.05f;
    const float small = em * 0.75f;
    const float skip_apart = radius + em * 0.9f + small;
    const float shuffle_left = center_x - skip_apart - small * 3.0f - em * 0.6f;
    // With large text in a narrow window the title stops short of shuffle (#683).
    const float info_width =
        std::min({size.x * 0.28f, em * 16.0f, shuffle_left - em * 0.5f - mini_at.x});
    ImGui::SetCursorScreenPos(mini_at);
    if (ImGui::InvisibleButton("##now playing", {info_width, mini}, ImGuiButtonFlags_EnableNav)) {
        screen = Screen::NowPlaying;
    }
    ImGui::SetItemTooltip("%s", player_bar_tooltip(state).c_str());
    // The menu its row in a playlist has (#750). Only an Apple Music song has one.
    net::Song playing_now;
    playing_now.catalog_id = playing_song(state);
    playing_now.title = state.track_title;
    song_menu_.draw(playing_now, link);
    // The daemon sends the playing track's cover with its size filled in.
    draw_cover(draw, mini_at, mini, 0, covers_,
               has_loaded_track(state) ? std::string_view{state.track_artwork_url}
                                       : std::string_view{});
    const float text_x = mini_at.x + mini + em * 0.9f;
    const float text_width = mini_at.x + info_width - text_x;
    const bool loaded = has_loaded_track(state);
    const std::string_view title = displayed_track_title(state);
    draw_fitted(draw, {text_x, top + bar_height * 0.5f - em * 1.05f}, title, text_width,
                to_u32(kText));
    ImGui::PushFont(nullptr, kBodySize * 0.82f);
    const std::string from = player_bar_subtitle(state);
    draw_fitted(draw, {text_x, top + bar_height * 0.5f + em * 0.15f}, from, text_width,
                to_u32(kTextDim));
    ImGui::PopFont();

    // Previous, play/pause and next in the middle, as in the now-playing
    // view (#345), with where playback is under them.
    const float buttons_y = top + bar_height * 0.40f;
    // Shuffle left of Previous (#468), as far out as repeat is on the right.
    ImGui::SetCursorScreenPos({shuffle_left, buttons_y - small});
    shuffle_.draw("##shuffle", small, link);
    if (const std::optional<RequestId> asked = shuffle_.take_request()) {
        keep_active_playlist(*asked, state);
    }
    ImGui::SetCursorScreenPos({center_x - skip_apart - small, buttons_y - small});
    if (round_button("##previous", "Previous (Left)", Icon::Previous, small, false, loaded)) {
        link.previous();
    }
    ImGui::SetCursorScreenPos({center_x - radius, buttons_y - radius});
    if (round_button("##playpause", playing ? "Pause (Space)" : "Play (Space)",
                     playing ? Icon::Pause : Icon::Play, radius, true, loaded)) {
        if (playing) {
            link.pause();
        } else {
            link.play();
        }
    }
    ImGui::SetCursorScreenPos({center_x + skip_apart - small, buttons_y - small});
    if (round_button("##next", "Next (Right)", Icon::Next, small, false, loaded)) {
        link.next();
    }
    // Repeat to the right of the middle (#318), where it stays clear of
    // Previous and Next (#345) on either side of play/pause.
    const float repeat_radius = em * 0.75f;
    // Close to Next, so a short volume slider still fits in the smallest window.
    const float repeat_left = center_x + skip_apart + small + em * 0.6f;
    const float repeat_right = repeat_left + repeat_radius * 2.0f;
    ImGui::SetCursorScreenPos({repeat_left, buttons_y - repeat_radius});
    repeat_.draw("##repeat", repeat_radius, link);
    const std::uint64_t length = loaded ? state.track_duration_micros : 0;
    const std::uint64_t position = seek_.shown(daemon_position);
    const float line_y = top + bar_height * 0.80f;
    ImGui::PushFont(nullptr, kBodySize * 0.8f);
    // How far right the middle controls reach; the volume stays clear of it.
    float middle_right = repeat_right + em * 0.6f;
    const std::string clock = format_clock(position);
    // The bar keeps clear of the title on the left, times included.
    const float info_right = mini_at.x + info_width;
    const float width =
        std::min({size.x * 0.32f, em * 22.0f, (center_x - info_right - em * 3.6f) * 2.0f});
    if (length > 0 && width > em * 4.0f) {
        // A bar you can drag to move through the track (#345), like the
        // now-playing view's.
        const float bar_left = center_x - width * 0.5f;
        const float grab = em * 0.8f;
        seek_.draw("##position", draw, {bar_left, line_y - grab * 0.5f}, width, grab,
                   daemon_position, length, link);
        const float text_y = line_y - ImGui::GetFontSize() * 0.5f;
        const float clock_width = ImGui::CalcTextSize(clock.c_str()).x;
        draw.AddText({bar_left - em * 0.8f - clock_width, text_y}, to_u32(kTextDim), clock.c_str());
        // As wide as it gets, so the volume beside it doesn't move with the seconds.
        const std::string_view widest = widest_end_clock(length, time_left_);
        const float end_width = ImGui::CalcTextSize(widest.data(), widest.data() + widest.size()).x;
        middle_right = std::max(middle_right, bar_left + width + em * 0.8f + end_width + em * 0.6f);
        draw_end_clock(draw, {bar_left + width + em * 0.8f, text_y},
                       end_clock(position, length, time_left_), time_left_);
    } else {
        seek_.hide();
        const float clock_width = ImGui::CalcTextSize(clock.c_str()).x;
        draw.AddText({center_x - clock_width * 0.5f, line_y - ImGui::GetFontSize() * 0.5f},
                     to_u32(kTextDim), clock.c_str());
    }
    ImGui::PopFont();

    // The toggles at the right end (#376): the queue panel, the mini player
    // (#672), then the now-playing view, lit while they're on. The volume sits
    // left of them, and they're small enough for it in the smallest window.
    const float middle_y = top + bar_height * 0.5f;
    const float toggle_radius = em * 0.85f;
    const float toggle_gap = em * 0.3f;
    float toggles_left = window_at.x + size.x - em * 1.5f;
    toggles_left -= toggle_radius * 2.0f;
    ImGui::SetCursorScreenPos({toggles_left, middle_y - toggle_radius});
    if (round_button("##now playing toggle", "Now playing (Esc goes back)", Icon::Expand,
                     toggle_radius, false, true)) {
        screen = Screen::NowPlaying;
    }
    toggles_left -= toggle_gap + toggle_radius * 2.0f;
    ImGui::SetCursorScreenPos({toggles_left, middle_y - toggle_radius});
    if (round_button("##mini player toggle", "Mini player (Ctrl+M)", Icon::Mini, toggle_radius,
                     false, true)) {
        mini_asked_ = true;
    }
    if (queue_ != nullptr) {
        toggles_left -= toggle_gap + toggle_radius * 2.0f;
        ImGui::SetCursorScreenPos({toggles_left, middle_y - toggle_radius});
        if (round_button("##queue toggle",
                         queue_open_ ? "Hide the queue (Q)" : "Show the queue (Q)", Icon::Queue,
                         toggle_radius, queue_open_, true)) {
            set_queue_open(!queue_open_);
        }
    }

    // The volume, between the middle controls (Previous, play, Next and the
    // position bar) and the toggles. It gets shorter as the window narrows, then
    // loses its label, and only goes when even a short one wouldn't fit.
    const float shortest = em * 3.0f;
    const float room = toggles_left - em * 1.2f - middle_right;
    const bool labelled = room - em * 2.6f >= shortest;
    const float label_width = labelled ? em * 2.6f : 0.0f;
    const float slider_width = std::min(em * 6.5f, room - label_width);
    volume_width_ = 0.0f;
    volume_gap_ = 0.0f;
    if (slider_width >= shortest) {
        volume_width_ = slider_width;
        const float slider_x = toggles_left - em * 1.2f - slider_width;
        volume_gap_ = slider_x - label_width - repeat_right;
        if (labelled) {
            ImGui::SetCursorScreenPos({slider_x - label_width, middle_y - em * 0.36f});
            if (draw_volume_label(fonts, state.volume_percent == 0)) {
                link.set_volume(link.mute_or_unmute(state.volume_percent));
            }
        }
        if (!slider_held_) {
            slider_volume_ = state.volume_percent;
        }
        ImGui::SetCursorScreenPos({slider_x, middle_y - ImGui::GetFrameHeight() * 0.5f});
        ImGui::SetNextItemWidth(slider_width);
        // A pill, with a round grab, like the chips; on the panel's color, a
        // step lighter.
        const float frame = ImGui::GetFrameHeight();
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, frame * 0.5f);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, frame * 0.5f);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, kRaised);
        if (ImGui::SliderInt("##volume", &slider_volume_, 0, 100, "%d%%",
                             ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
            link.set_volume(static_cast<std::uint8_t>(slider_volume_));
        }
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        slider_held_ = ImGui::IsItemActive();
        ImGui::SetItemTooltip("%s", kVolumeTip);
        if (const int steps = wheel_steps(wheel_turned_); steps != 0 && !slider_held_) {
            link.set_volume(step_volume(state.volume_percent, steps));
        }
    }
}

} // namespace am::client
