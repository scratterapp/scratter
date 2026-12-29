// The library view in the Sleeve layout (#839): pills along the top, the open page over the
// whole window, and the player floating over its lower end. What the pages do is in
// library_view.cpp.

#include "client/now_playing_text.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/cover_tile.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/library_view.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace am::client {

namespace {

using common::AuthState;
using common::PlaybackState;

// In em.
constexpr float kTopEms = 3.4f;
constexpr float kDockEms = 4.0f;
constexpr float kDockWidestEms = 37.0f;
constexpr float kDockGapEms = 0.8f;
constexpr float kPillPadEms = 0.95f;

constexpr double kVolumeShownSeconds = 1.5;

float pill_width(const char* label) {
    return ImGui::CalcTextSize(label).x + ImGui::GetFontSize() * kPillPadEms * 2.0f;
}

// Without a background until it's lit or the mouse is on it.
bool pill(const char* label, bool lit) {
    using namespace palette;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetFrameHeight() * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        {ImGui::GetFontSize() * kPillPadEms, ImGui::GetStyle().FramePadding.y});
    ImGui::PushStyleColor(ImGuiCol_Button, lit ? kRaised : ImVec4{});
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, lit ? kRaised : kHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kRaised);
    ImGui::PushStyleColor(ImGuiCol_Text, lit ? kText : kTextDim);
    const bool pressed = ImGui::Button(label);
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
    return pressed;
}

net::HomeItem as_item(const net::Playlist& playlist) {
    net::HomeItem item;
    item.kind = net::HomeItemKind::Playlist;
    item.id = playlist.id;
    item.name = playlist.name;
    item.by = playlist.curator;
    item.artwork = playlist.artwork;
    item.href = playlist.href;
    item.added = playlist.added;
    return item;
}

} // namespace

bool LibraryView::volume_shown() const { return ImGui::GetTime() < volume_until_; }

void LibraryView::go_to_playlists() {
    if (!grid_open() || home_open_ || search_open_ || albums_open_ || settings_open_ ||
        item_page_) {
        close_panes();
        playlist_grid_ = true;
    }
}

float LibraryView::draw_sleeve(const Fonts& fonts, const DaemonState& state, LibraryState& lib,
                               DaemonLink& link) {
    const float em = ImGui::GetFontSize();
    const ImVec2 size = ImGui::GetWindowSize();
    const float gap = em * kDockGapEms;
    const float top = em * kTopEms;
    const float dock_top = std::max(top, size.y - gap - em * kDockEms);

    open_pressed_section(state, lib);
    // The box is only on the playlists' page, which takes the same press when it's drawn.
    if (has_section(Section::Songs, state) && ImGui::IsKeyChordPressed(kFindPlaylist) &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) {
        go_to_playlists();
    }
    draw_top_bar(state, lib, top);
    remember_screen();

    const bool queue_panel = queue_open_ && queue_ != nullptr;
    // Never most of a narrow window, however large the text (#683).
    const float queue_width =
        queue_panel ? std::min(std::clamp(size.x * 0.32f, em * 16.0f, em * 24.0f), size.x * 0.45f)
                    : 0.0f;
    ImGui::SetCursorPos({0.0f, top});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 2.2f, em * 0.8f});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4{});
    if (scroll_to_top_) {
        ImGui::SetNextWindowScroll({0.0f, 0.0f});
        scroll_to_top_ = false;
    }
    ImGui::BeginChild("##playlist", {size.x - queue_width, size.y - top},
                      ImGuiChildFlags_AlwaysUseWindowPadding);
    draw_middle(fonts, state, lib, link);
    // The end of the page can be scrolled out from under the player.
    ImGui::Dummy({0.0f, size.y - dock_top});
    keep_focus_above(ImGui::GetWindowPos().y + dock_top - top);
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();

    if (queue_panel) {
        ImGui::SetCursorPos({size.x - queue_width, top});
        draw_queue_panel(fonts, state, lib.add.status == SongAddStatus::Adding, link,
                         {queue_width - gap, dock_top - gap - top});
    }
    return dock_top;
}

// ImGui scrolls what Tab and the arrows reach into the window, but not out from under the
// player. In the middle's window.
void LibraryView::keep_focus_above(float bottom) {
    const ImGuiContext& context = *ImGui::GetCurrentContext();
    ImGuiWindow* const window = context.CurrentWindow;
    if (!context.NavCursorVisible || context.NavWindow != window || context.NavId == last_focus_) {
        return;
    }
    last_focus_ = context.NavId;
    const ImRect focus = ImGui::WindowRectRelToAbs(window, window->NavRectRel[ImGuiNavLayer_Main]);
    const float under = focus.Max.y - bottom;
    if (under > 0.0f) {
        ImGui::SetScrollY(ImGui::GetScrollY() + under + ImGui::GetFontSize() * 0.5f);
        scrolled_ = true;
    }
}

void LibraryView::draw_top_bar(const DaemonState& state, LibraryState& lib, float height) {
    const float em = ImGui::GetFontSize();
    const float width = ImGui::GetWindowSize().x;
    const float y = (height - ImGui::GetFrameHeight()) * 0.5f;
    const float apart = em * 0.3f;
    const float edge = em * 0.8f;

    float middle = pill_width("Library");
    middle += home_ != nullptr ? pill_width("Home") + apart : 0.0f;
    middle += search_ != nullptr ? pill_width("Search") + apart : 0.0f;
    const float settings_x = width - edge - pill_width("Settings");
    // In the middle, unless large text in a narrow window leaves no room there.
    const float x = std::max(edge, std::min((width - middle) * 0.5f, settings_x - apart - middle));
    ImGui::SetCursorPos({x, y});
    if (home_ != nullptr) {
        if (pill("Home", home_open_)) {
            go_to(Section::Home, lib);
        }
        ImGui::SameLine(0.0f, apart);
    }
    if (pill("Library", !home_open_ && !search_open_ && !settings_open_)) {
        go_to_playlists();
    }
    if (search_ != nullptr) {
        ImGui::SameLine(0.0f, apart);
        if (pill("Search", search_open_)) {
            go_to(Section::Search, lib);
        }
    }
    if (has_section(Section::Settings, state)) {
        ImGui::SetCursorPos({settings_x, y});
        if (pill("Settings", settings_open_)) {
            go_to(Section::Settings, lib);
        }
    }
}

// The library's three pages, over each of them in place of a heading.
void LibraryView::draw_library_chips(const DaemonState& state, LibraryState& lib) {
    const float em = ImGui::GetFontSize();
    if (pill("Playlists", grid_open() && !albums_open_)) {
        go_to_playlists();
    }
    if (has_section(Section::Albums, state)) {
        ImGui::SameLine(0.0f, em * 0.3f);
        if (pill("Albums", albums_open_)) {
            go_to(Section::Albums, lib);
        }
    }
    if (has_section(Section::Songs, state)) {
        ImGui::SameLine(0.0f, em * 0.3f);
        if (pill("Songs", !grid_open() && !albums_open_ && songs_open())) {
            go_to(Section::Songs, lib);
        }
    }
    ImGui::Dummy({0.0f, em * 0.5f});
}

void LibraryView::draw_sleeve_library(const Fonts& fonts, const DaemonState& state,
                                      LibraryState& lib, DaemonLink& link) {
    const bool signed_in = state.has_auth && state.auth == AuthState::SignedIn;
    if (!signed_in) {
        draw_playlist(fonts, state, lib, link); // which says to sign in
        return;
    }
    if (!grid_open() && !songs_open()) {
        if (chip("All playlists", false)) {
            go_to_playlists();
            song_menu_.picked_elsewhere(); // a double-click's second isn't for a cover there
        }
        ImGui::Dummy({0.0f, ImGui::GetFontSize() * 0.6f});
        draw_playlist(fonts, state, lib, link);
        return;
    }
    // An empty library has a Refresh of its own.
    const bool has_grid = grid_open() && lib.status == LibraryStatus::Ready && lib.playlists &&
                          !lib.playlists->playlists.empty();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float refresh_x = at.x + ImGui::GetContentRegionAvail().x - pill_width("Refresh");
    draw_library_chips(state, lib);
    if (has_grid) {
        const ImVec2 below = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos({refresh_x, at.y});
        if (pill("Refresh", false)) {
            library_.refresh();
        }
        ImGui::SetItemTooltip("Reload your library from Apple Music");
        ImGui::SetCursorScreenPos(below);
        draw_playlist_grid(lib);
    } else {
        draw_playlist(fonts, state, lib, link);
    }
}

void LibraryView::draw_playlist_grid(LibraryState& lib) {
    const float em = ImGui::GetFontSize();
    // Kept, or opening one below takes the names away.
    const std::shared_ptr<const PlaylistListPage> page = lib.playlists;
    const std::vector<std::size_t>& shown = draw_playlist_tools(page);
    ImGui::Dummy({0.0f, em * 0.8f});
    if (shown.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette::kTextDim);
        ImGui::TextUnformatted("No playlist has those words");
        ImGui::PopStyleColor();
        return;
    }
    const CoverGrid grid = CoverGrid::fit();
    const auto columns = static_cast<std::size_t>(grid.columns);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>((shown.size() + columns - 1) / columns), grid.row_height());
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const std::size_t first = static_cast<std::size_t>(row) * columns;
            const std::size_t end = std::min(first + columns, shown.size());
            for (std::size_t at = first; at < end; ++at) {
                if (at != first) {
                    ImGui::SameLine(0.0f, grid.gap);
                }
                const std::size_t i = shown[at];
                const net::Playlist& playlist = page->playlists[i];
                if (cover_tile(as_item(playlist), i, grid, false, covers_, song_menu_, library_)) {
                    open_ = i;
                    open_songs_of(playlist.id, lib);
                    song_menu_.picked_elsewhere(); // nor is one for what's on its page
                }
            }
        }
    }
}

void LibraryView::draw_dock(const DaemonState& state, std::uint64_t daemon_position,
                            DaemonLink& link, Screen& screen, float top) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const float room = ImGui::GetWindowSize().x;
    const ImVec2 size{std::min(em * kDockWidestEms, room - em * kDockGapEms * 2.0f), em * kDockEms};
    const float rounding = em * 1.2f;
    ImGui::SetCursorPos({(room - size.x) * 0.5f, top});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, rounding);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4{});
    ImGui::BeginChild("##dock", size, ImGuiChildFlags_NavFlattened,
                      flags(ImGuiWindowFlags_NoScrollbar, ImGuiWindowFlags_NoScrollWithMouse));
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    // There's no slider here: the wheel over any of it is the volume, as in the mini player.
    if (ImGui::IsWindowHovered()) {
        wheel_turned_ += ImGui::GetIO().MouseWheel;
        const float whole = std::trunc(wheel_turned_);
        wheel_turned_ -= whole;
        if (const int steps = static_cast<int>(whole); steps != 0) {
            link.set_volume(step_volume(state.volume_percent, steps));
            volume_until_ = ImGui::GetTime() + kVolumeShownSeconds;
        }
    } else {
        wheel_turned_ = 0.0f;
    }
    if (seen_volume_ && *seen_volume_ != state.volume_percent) {
        volume_until_ = ImGui::GetTime() + kVolumeShownSeconds;
    }
    seen_volume_ = state.volume_percent;
    volume_width_ = 0.0f;
    volume_gap_ = 0.0f;

    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetWindowPos();
    const ImVec2 far{at.x + size.x, at.y + size.y};
    // Not ImGui's background: with the queue open it draws that under the page. Darker than
    // the panels, as the page's words go by under it.
    draw.AddRectFilled(at, far, to_u32({kSurface.x, kSurface.y, kSurface.z, 0.94f}), rounding);
    draw.AddRect(at, far, to_u32(kRaised), rounding);

    const bool loaded = has_loaded_track(state);
    const bool playing =
        state.playback == PlaybackState::Playing || state.playback == PlaybackState::Buffering;
    const float middle_y = at.y + em * 1.75f;

    // From the right: the mini player, the queue, then Next, play or pause and Previous.
    const float small = em * 0.8f;
    const float radius = em * 1.05f;
    float x = at.x + size.x - em * 1.1f;
    const auto button = [&](const char* id, const char* tooltip, Icon icon, float r, bool primary,
                            bool enabled) {
        x -= r * 2.0f;
        ImGui::SetCursorScreenPos({x, middle_y - r});
        const bool pressed = round_button(id, tooltip, icon, r, primary, enabled);
        x -= em * 0.45f;
        return pressed;
    };
    if (button("##mini player toggle", "Mini player (Ctrl+M)", Icon::Mini, small, false, true)) {
        mini_asked_ = true;
    }
    if (queue_ != nullptr &&
        button("##queue toggle", queue_open_ ? "Hide the queue (Q)" : "Show the queue (Q)",
               Icon::Queue, small, queue_open_, true)) {
        set_queue_open(!queue_open_);
    }
    x -= em * 0.7f;
    if (button("##next", "Next (Right)", Icon::Next, small, false, loaded)) {
        link.next();
    }
    if (button("##playpause", playing ? "Pause (Space)" : "Play (Space)",
               playing ? Icon::Pause : Icon::Play, radius, true, loaded)) {
        if (playing) {
            link.pause();
        } else {
            link.play();
        }
    }
    if (button("##previous", "Previous (Left)", Icon::Previous, small, false, loaded)) {
        link.previous();
    }

    // What plays, on the left. A click there opens the now-playing view.
    const float cover = em * 2.5f;
    const ImVec2 cover_at{at.x + em * 0.9f, middle_y - cover * 0.5f};
    const float info_width = std::max(cover, x - em * 0.4f - cover_at.x);
    ImGui::SetCursorScreenPos(cover_at);
    if (ImGui::InvisibleButton("##now playing", {info_width, cover}, ImGuiButtonFlags_EnableNav)) {
        screen = Screen::NowPlaying;
    }
    ImGui::SetItemTooltip("%s", player_bar_tooltip(state).c_str());
    // The menu its row in a playlist has (#750). Only an Apple Music song has one.
    net::Song playing_now;
    playing_now.catalog_id = playing_song(state);
    playing_now.title = state.track_title;
    song_menu_.draw(playing_now, link);
    draw_cover(draw, cover_at, cover, 0, covers_,
               loaded ? std::string_view{state.track_artwork_url} : std::string_view{}, 0,
               cover * 0.5f);
    const float text_x = cover_at.x + cover + em * 0.8f;
    const float text_width = std::max(0.0f, cover_at.x + info_width - text_x);
    draw_fitted(draw, {text_x, middle_y - em * 1.05f}, displayed_track_title(state), text_width,
                to_u32(kText));
    ImGui::PushFont(nullptr, kBodySize * 0.82f);
    const std::string under = !volume_shown() ? player_bar_subtitle(state)
                              : state.volume_percent == 0
                                  ? std::string{"Muted"}
                                  : "Volume " + std::to_string(state.volume_percent) + "%";
    draw_fitted(draw, {text_x, middle_y + em * 0.15f}, under, text_width, to_u32(kTextDim));
    ImGui::PopFont();

    // Where the song is, along the lower edge, clear of the rounded corners.
    const std::uint64_t length = loaded ? state.track_duration_micros : 0;
    if (length > 0) {
        const float grab = em * 0.8f;
        seek_.draw("##position", draw, {at.x + rounding, at.y + size.y - em * 0.45f - grab * 0.5f},
                   size.x - rounding * 2.0f, grab, daemon_position, length, link);
    } else {
        seek_.hide();
    }
    ImGui::EndChild();
}

} // namespace am::client
