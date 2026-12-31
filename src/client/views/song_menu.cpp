#include "client/views/song_menu.hpp"

#include "client/now_playing_text.hpp"
#include "client/theme.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"

#include <imgui.h>

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

namespace am::client {

namespace {

constexpr const char* kNewPlaylistDialog = "##new playlist";
constexpr const char* kNewPlaylist = "New playlist\xE2\x80\xA6";

std::string in_quotes(const std::string& name) { return "\xE2\x80\x9C" + name + "\xE2\x80\x9D"; }

// For a new playlist that went without some of its songs.
std::string left_out_text(const SongAdd& add) {
    if (add.left_out == 0) {
        return {};
    }
    return std::string{", without "} + (add.more_left_out ? "at least " : "") +
           std::to_string(add.left_out) + (add.left_out == 1 ? " song" : " songs") +
           " that Apple Music no longer has";
}

std::string_view shown_name(const net::Playlist& playlist) {
    return playlist.name.empty() ? std::string_view{"Untitled playlist"} : playlist.name;
}

// `text` without the spaces around it.
std::string_view trimmed(std::string_view text) {
    const std::size_t from = text.find_first_not_of(' ');
    if (from == std::string_view::npos) {
        return {};
    }
    return text.substr(from, text.find_last_not_of(' ') - from + 1);
}

} // namespace

std::string song_link(std::uint64_t catalog_id) {
    return "https://music.apple.com/song/" + std::to_string(catalog_id);
}

std::string item_link(std::string_view href) {
    const std::optional<net::CatalogRef> item = net::catalog_ref_from_href(href);
    if (!item || item->id.starts_with("pl.pm-")) {
        return {};
    }
    const bool album = item->kind == net::CatalogKind::Album;
    return std::string{"https://music.apple.com/"} + (album ? "album/" : "playlist/") +
           std::string{item->id};
}

void SongMenu::picked_elsewhere() { picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left); }

void SongMenu::follow(const DaemonState& state) {
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        picked_ = picked_ && ImGui::GetMouseClickedCount(ImGuiMouseButton_Left) > 1;
        eats_click_ = picked_;
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
               !ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        eats_click_ = false;
    }
    if (state.connection_count != seen_connection_) {
        // A new daemon: nothing asked before it gets an answer.
        seen_connection_ = state.connection_count;
        asked_request_ = 0;
        watched_ = 0;
        call_off();
    }
    signed_in_ = state.has_auth && state.auth == common::AuthState::SignedIn;
    if (state.has_auth && !signed_in_) {
        naming_songs_.clear(); // signed out: the dialog goes
    }
    if (!note_.empty() && note_until_ > 0.0 && ImGui::GetTime() >= note_until_) {
        note_.clear();
    }
    if (adding_ != 0 && saving_) {
        read_saved();
    }
    if (adding_ != 0 && !saving_) {
        const SongAdd add = library_.state().add;
        switch (add.status) {
        case SongAddStatus::None:
        case SongAddStatus::Adding:
            break;
        case SongAddStatus::Added:
            say(making_
                    ? "Made " + in_quotes(adding_playlist_) + left_out_text(add) +
                          ". It can take a moment to show"
                    : "Added " + in_quotes(adding_title_) + " to " + in_quotes(adding_playlist_),
                false);
            break;
        case SongAddStatus::NotAdded:
            say((making_ ? "Didn't make " + in_quotes(adding_playlist_)
                         : "Didn't add " + in_quotes(adding_title_)) +
                    ": " + add.message,
                true);
            break;
        case SongAddStatus::Unknown:
            // Never just "try again": it may already be there.
            say(making_ ? "No clear answer from Apple" +
                              (add.message.empty() ? "" : " (" + add.message + ")") +
                              ". Press Refresh and look for " + in_quotes(adding_playlist_) +
                              " before trying again"
                        : "No clear answer from Apple. Look in " + in_quotes(adding_playlist_) +
                              " for " + in_quotes(adding_title_) + " before adding it again",
                true);
            break;
        }
        if (add.status != SongAddStatus::Adding) {
            adding_ = 0;
        }
    }
    read_answer(state);
    if (going_to_album_ && !signed_in_) {
        stay_here(); // an album's songs need the sign-in
    }
    read_found();
}

void SongMenu::read_found() {
    if (catalog_ == nullptr || going_from_.empty()) {
        return;
    }
    std::optional<FoundParent> found = catalog_->take_parent();
    if (!found) {
        return;
    }
    const bool album = found->kind == net::SongParent::Album;
    const std::string from = std::exchange(going_from_, {});
    going_to_album_ = false;
    if (!note_failed_) {
        note_.clear(); // "Looking for ..."
    }
    if (!found->problem.empty()) {
        say(std::string{album ? "Couldn't find the album of " : "Couldn't find the artist of "} +
                from + ": " + found->problem,
            true);
    } else if (!album) {
        artist_ = Artist{.id = found->artist_id, .name = std::move(found->name)};
    } else {
        found_album_ = ShownItem{.kind = net::HomeItemKind::Album,
                                 .id = std::move(found->id),
                                 .name = std::move(found->name),
                                 .by = std::move(found->by),
                                 .href = std::move(found->href),
                                 .artwork_url = std::move(found->artwork_url),
                                 .artwork_width = found->artwork_width};
    }
}

std::optional<ShownItem> SongMenu::take_shown() {
    return std::exchange(shown_ ? shown_ : found_album_, std::nullopt);
}

void SongMenu::stay_here() {
    artist_.reset(); // found this very frame
    found_album_.reset();
    if (catalog_ == nullptr || going_from_.empty()) {
        return;
    }
    going_from_.clear();
    going_to_album_ = false;
    catalog_->forget_parent();
    if (!note_failed_) {
        note_.clear();
    }
}

void SongMenu::read_saved() {
    const SongAdd add = library_.state().add;
    const bool library = saving_ == net::SaveTo::Library;
    const std::string name = in_quotes(adding_title_);
    switch (add.status) {
    case SongAddStatus::None:
    case SongAddStatus::Adding:
        return;
    case SongAddStatus::Added:
        say(library ? "Added " + name + " to your library" : name + " is a favorite now", false);
        break;
    case SongAddStatus::NotAdded:
        say((library ? "Didn't add " + name + " to your library"
                     : "Didn't make " + name + " a favorite") +
                ": " + add.message,
            true);
        break;
    case SongAddStatus::Unknown:
        say("No clear answer from Apple. Look in your " +
                std::string{library ? "library" : "favorites"} + " for " + name +
                " before trying again",
            true);
        break;
    }
    adding_ = 0;
}

void SongMenu::read_answer(const DaemonState& state) {
    if (watched_ != 0 && state.last_result && state.last_result->id >= watched_) {
        if (state.last_result->id == watched_ && state.last_result->outcome != CommandOutcome::Ok) {
            say(command_failure_text(*state.last_result), true);
        }
        watched_ = 0;
    }
    if (asked_request_ == 0 || !state.last_result || state.last_result->id < asked_request_) {
        return;
    }
    // A newer answer means this one went by unseen: then there's nothing to say.
    if (state.last_result->id == asked_request_) {
        const bool failed = state.last_result->outcome != CommandOutcome::Ok;
        say(failed        ? std::string{command_failure_text(*state.last_result)}
            : asked_next_ ? in_quotes(asked_title_) + " plays next"
                          : "Added " + in_quotes(asked_title_) + " to the queue",
            failed);
    }
    asked_request_ = 0;
}

void SongMenu::say(std::string text, bool failed) {
    say(std::move(text), failed, failed ? 6.0 : 3.0);
}

void SongMenu::say(std::string text, bool failed, double seconds) {
    // Why one didn't make it stays up: what comes after it by itself mustn't
    // cover it. A new pick clears it.
    if (!failed && note_failed_ && !note_.empty()) {
        return;
    }
    note_ = std::move(text);
    note_failed_ = failed;
    note_seconds_ = seconds;
    note_until_ = 0.0;
}

void SongMenu::call_off() {
    if (!waiting_.empty() && !note_failed_) {
        note_.clear(); // "Adding ..." no longer holds
    }
    waiting_.clear();
    fetching_ = 0;
}

SongMenu::Menu SongMenu::menu(bool song, std::string_view href) {
    Menu result;
    // The rows push their own spacing (none); a menu needs some.
    const float em = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 0.8f, em * 0.7f});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {em * 0.8f, em * 0.6f});
    // The usual highlight is the popup's own color, so it wouldn't show.
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, palette::kHover);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, palette::kHover);
    result.open = ImGui::BeginPopupContextItem();
    if (result.open) {
        if (ImGui::IsWindowAppearing()) {
            opened_id_ = 0;
            opened_item_ = {};
            opened_title_.clear();
            save_href_ = std::string{href};
            offer_save_ = signed_in_;
        }
        if (ImGui::MenuItem("Add to queue")) {
            picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            result.picked = true;
        }
        if (ImGui::MenuItem("Play next")) {
            picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            result.picked = true;
            result.next = true;
        }
        draw_save_entries(song);
        if (song) {
            draw_playlists();
            draw_go_to();
            draw_copy_link(song_link(opened_id_));
        } else {
            draw_copy_link(item_link(save_href_));
            if (ImGui::MenuItem("Show songs")) {
                picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
                result.show = true;
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    return result;
}

void SongMenu::draw_copy_link(const std::string& link) {
    if (link.empty() || !ImGui::MenuItem("Copy link")) {
        return;
    }
    picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    copy_text(link, opened_title_);
}

void SongMenu::copy_link(std::uint64_t catalog_id, const std::string& title) {
    copy_text(song_link(catalog_id), title);
}

void SongMenu::copy_text(const std::string& link, const std::string& title) {
    note_failed_ = false;
    note_.clear();
    ImGui::SetClipboardText(link.c_str());
    say(title.empty() ? std::string{"Copied the link"} : "Copied the link to " + in_quotes(title),
        false);
}

bool SongMenu::draw(const net::Song& song, DaemonLink& link) {
    if (song.catalog_id == 0) {
        return false;
    }
    const Menu shown = menu(true);
    if (shown.open && opened_id_ == 0 && opened_item_.href.empty()) {
        opened_id_ = song.catalog_id;
        opened_title_ = std::string{song.title};
    }
    if (shown.picked) {
        note_failed_ = false;
        note_.clear();
        // Behind an album or a playlist that isn't in yet, so the queue gets
        // them in the order they were picked.
        if (!waiting_.empty() || (asked_item_ && asked_request_ != 0)) {
            waiting_.push_back(
                {.song = opened_id_, .href = {}, .name = opened_title_, .next = shown.next});
        } else {
            add_song(opened_id_, opened_title_, shown.next, link);
        }
    }
    return shown.open && opened_id_ == song.catalog_id;
}

ShownItem ShownItem::of(const net::HomeItem& item, std::string_view name) {
    return {.kind = item.kind,
            .id = std::string{item.id},
            .name = std::string{name},
            .by = std::string{item.by},
            .href = std::string{item.href},
            .artwork_url = std::string{item.artwork.url_template},
            .artwork_width = item.artwork.width};
}

bool SongMenu::draw_item(const net::HomeItem& item, std::string_view name, bool signed_in,
                         UserLibrary& library) {
    const Menu shown = menu(false, item.href);
    if (shown.open && opened_id_ == 0 && opened_item_.href.empty()) {
        opened_item_ = ShownItem::of(item, name);
        opened_title_ = opened_item_.name;
    }
    if (shown.show) {
        stay_here(); // instead of what a Go to finds
        note_failed_ = false;
        note_.clear();
        if (signed_in) {
            shown_ = opened_item_;
        } else {
            say("Sign in to see the songs of albums and playlists", true);
        }
    }
    if (shown.picked) {
        note_failed_ = false;
        note_.clear();
        if (!signed_in) {
            say("Sign in to add whole albums and playlists", true);
        } else {
            waiting_.push_back(
                {.song = 0, .href = opened_item_.href, .name = opened_title_, .next = shown.next});
            if (waiting_.size() == 1) {
                // At once, so a sign-out before the next send_ready() is seen.
                fetching_ = library.fetch_item_songs(opened_item_.href, ItemUse::Queue);
                say("Adding \xE2\x80\x9C" + opened_title_ + "\xE2\x80\x9D\xE2\x80\xA6", false,
                    60.0);
            }
        }
    }
    return shown.open && opened_item_.href == item.href;
}

void SongMenu::add_song(std::uint64_t catalog_id, std::string name, bool next, DaemonLink& link) {
    asked_item_ = false;
    append({common::QueueItem{
               .catalog_id = catalog_id,
               .source = common::TrackSource::Catalog,
               .reserved = {},
           }},
           std::move(name), next, link);
}

void SongMenu::append(std::vector<common::QueueItem> items, std::string name, bool next,
                      DaemonLink& link) {
    last_sent_.clear();
    for (const common::QueueItem& item : items) {
        last_sent_.push_back(item.catalog_id);
    }
    asked_title_ = std::move(name);
    asked_next_ = next;
    asked_request_ = next ? link.play_next(std::move(items)) : link.append_queue(std::move(items));
    added_ = asked_request_;
}

void SongMenu::send_ready(const DaemonState& state, UserLibrary& library, DaemonLink& link) {
    if (state.has_auth && state.auth != common::AuthState::SignedIn) {
        call_off();
        return;
    }
    // A new daemon that follow() hasn't seen yet: it drops what was waiting.
    if (state.connection_count != seen_connection_) {
        return;
    }
    // Here too: the next one mustn't wait for a frame to be drawn.
    read_answer(state);
    // One album or playlist at a time, each answered before the next goes, so
    // every answer is seen.
    if (waiting_.empty() || (asked_item_ && asked_request_ != 0)) {
        return;
    }
    const Waiting& next = waiting_.front();
    if (next.song != 0) {
        add_song(next.song, next.name, next.next, link);
        waiting_.pop_front();
        return;
    }
    if (fetching_ == 0) {
        fetching_ = library.fetch_item_songs(next.href, ItemUse::Queue);
        say("Adding \xE2\x80\x9C" + next.name + "\xE2\x80\x9D\xE2\x80\xA6", false, 60.0);
    }
    const ItemSongs songs = library.state().queued_songs;
    if (songs.id == fetching_ && songs.status == FetchStatus::Loading) {
        return;
    }
    // Cleared meanwhile: signed out.
    if (songs.id != fetching_ || songs.status == FetchStatus::Idle) {
        call_off();
        return;
    }
    fetching_ = 0;
    std::vector<common::QueueItem> items;
    if (songs.status == FetchStatus::Ready && songs.songs) {
        // As many as one message and the queue can hold; see build_playlist_queue().
        items = build_playlist_queue(songs.songs->tracks).items;
    }
    if (items.empty()) {
        const std::string why =
            songs.status == FetchStatus::Failed ? songs.message : "none of its songs can be played";
        say("\xE2\x80\x9C" + next.name + "\xE2\x80\x9D: " + why, true);
    } else {
        asked_item_ = true;
        append(std::move(items), next.name, next.next, link);
    }
    waiting_.pop_front();
}

void SongMenu::draw_playlists() {
    const LibraryState library = library_.state(); // keeps the names below alive
    // Once the list is here, even an empty one: a new one can always be made.
    // One add at a time, so an impatient second click can't add the song twice.
    if (!ImGui::BeginMenu("Add to playlist", library.playlists != nullptr &&
                                                 library.add.status != SongAddStatus::Adding)) {
        return;
    }
    const float em = ImGui::GetFontSize();
    const auto& playlists = library.playlists->playlists;
    float width = std::max(em * 6.0f, ImGui::CalcTextSize(kNewPlaylist).x);
    for (const net::Playlist& playlist : playlists) {
        if (playlist.can_edit) {
            const std::string_view name = shown_name(playlist);
            width = std::max(width, ImGui::CalcTextSize(name.data(), name.data() + name.size()).x);
        }
    }
    width = std::min(width, em * 18.0f);
    if (ImGui::Selectable(kNewPlaylist, false, 0, {width, 0.0f})) {
        picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
        name_playlist({opened_id_});
    }
    if (std::ranges::any_of(playlists, &net::Playlist::can_edit)) {
        ImGui::Separator();
    }
    for (const net::Playlist& playlist : playlists) {
        if (!playlist.can_edit) {
            continue;
        }
        // The name is drawn over the item, not used as its label: ImGui would
        // cut it at a "##", and two playlists can have the same one. By its
        // id, so a list that changes under the menu can't change what's picked.
        ImGui::PushID(playlist.id.data(), playlist.id.data() + playlist.id.size());
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##playlist", false, 0, {width, 0.0f})) {
            picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            note_failed_ = false;
            note_.clear();
            adding_ = library_.add_song(playlist.id, opened_id_);
            saving_.reset();
            making_ = false;
            adding_title_ = opened_title_;
            adding_playlist_ = std::string{shown_name(playlist)};
        }
        draw_fitted(*ImGui::GetWindowDrawList(), at, shown_name(playlist), width,
                    to_u32(palette::kText));
        ImGui::PopID();
    }
    ImGui::EndMenu();
}

void SongMenu::draw_go_to() {
    if (catalog_ == nullptr) {
        return;
    }
    for (const net::SongParent parent : {net::SongParent::Artist, net::SongParent::Album}) {
        const bool album = parent == net::SongParent::Album;
        if (!ImGui::MenuItem(album ? "Go to album" : "Go to artist")) {
            continue;
        }
        picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
        stay_here(); // the one picked before
        note_failed_ = false;
        note_.clear();
        if (album && !signed_in_) {
            say("Sign in to see the songs of albums and playlists", true);
            continue;
        }
        going_from_ = in_quotes(opened_title_);
        going_to_album_ = album;
        catalog_->find_parent(opened_id_, parent);
        say(std::string{album ? "Looking for the album of " : "Looking for the artist of "} +
                going_from_ + "\xE2\x80\xA6",
            false, 60.0);
    }
}

void SongMenu::draw_save_entries(bool song) {
    // A library's albums and playlists, and stations, have no catalog address.
    const std::optional<net::CatalogRef> item =
        song ? std::nullopt : net::catalog_ref_from_href(save_href_);
    if (!offer_save_ || (!song && !item)) {
        return;
    }
    // One at a time, as for Add to playlist. Signed out under an open menu, they
    // stay, grayed, so nothing moves under the mouse.
    const bool usable = signed_in_ && library_.state().add.status != SongAddStatus::Adding;
    for (const net::SaveTo to : {net::SaveTo::Library, net::SaveTo::Favorites}) {
        const char* label = to == net::SaveTo::Library ? "Add to library" : "Favorite";
        if (!ImGui::MenuItem(label, nullptr, false, usable)) {
            continue;
        }
        picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
        note_failed_ = false;
        note_.clear();
        const std::string song_id = std::to_string(opened_id_);
        adding_ = library_.save(
            to, item ? *item : net::CatalogRef{.kind = net::CatalogKind::Song, .id = song_id});
        saving_ = to;
        adding_title_ = opened_title_;
    }
}

void SongMenu::name_playlist(std::vector<std::uint64_t> songs) {
    note_failed_ = false;
    note_.clear();
    naming_songs_ = std::move(songs);
    name_box_.fill('\0');
    open_naming_ = true;
}

void SongMenu::draw_dialog() {
    if (std::exchange(open_naming_, false)) {
        ImGui::OpenPopup(kNewPlaylistDialog);
    }
    shade_behind(kNewPlaylistDialog);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, {0.5f, 0.5f});
    constexpr ImGuiWindowFlags kDialogFlags =
        flags(ImGuiWindowFlags_NoTitleBar, ImGuiWindowFlags_AlwaysAutoResize,
              ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, opaque(palette::kSurface));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4{}); // the shade instead
    const bool open = ImGui::BeginPopupModal(kNewPlaylistDialog, nullptr, kDialogFlags);
    ImGui::PopStyleColor(2);
    if (!open) {
        naming_songs_.clear();
        return;
    }
    const float em = ImGui::GetFontSize();
    ImGui::TextUnformatted("New playlist");
    ImGui::Dummy({0.0f, em * 0.2f});
    ImGui::SetNextItemWidth(em * 18.0f);
    if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
    }
    // The box's own color is the dialog's, so it wouldn't show.
    ImGui::PushStyleColor(ImGuiCol_FrameBg, palette::kRaised);
    const bool entered = ImGui::InputTextWithHint(
        "##name", "Name", name_box_.data(), name_box_.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopStyleColor();
    const std::string_view name = trimmed(name_box_.data());
    const bool usable = net::valid_playlist_name(name);
    if (entered && !usable) {
        ImGui::SetKeyboardFocusHere(-1); // Enter let go of the box
    }
    ImGui::Dummy({0.0f, em * 0.4f});
    const bool cancelled = chip("Cancel", false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    ImGui::SameLine(0.0f, em * 0.7f);
    const bool create = chip("Create", usable) || entered;
    if (!cancelled && create && usable && !naming_songs_.empty()) {
        if (const std::uint64_t id = library_.create_playlist(name, naming_songs_); id != 0) {
            adding_ = id;
            saving_.reset();
            making_ = true;
            adding_playlist_ = std::string{name};
        } else {
            say("Didn't make " + in_quotes(std::string{name}) +
                    ": something else is still being added. Try again in a moment",
                true);
        }
        naming_songs_.clear();
    }
    if (cancelled || naming_songs_.empty()) {
        naming_songs_.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void SongMenu::draw_note(float center_x, float bottom, float max_width) {
    if (note_.empty()) {
        return;
    }
    if (note_until_ <= 0.0) {
        note_until_ = ImGui::GetTime() + note_seconds_;
    }
    const float em = ImGui::GetFontSize();
    const ImVec2 pad{em * 0.9f, em * 0.55f};
    const float width =
        std::min(ImGui::CalcTextSize(note_.c_str()).x, std::max(0.0f, max_width - pad.x * 2.0f));
    const ImVec2 at{center_x - width * 0.5f - pad.x, bottom - em - pad.y * 2.0f};
    // Over the panels, which are windows of their own.
    ImDrawList& draw = *ImGui::GetForegroundDrawList();
    draw.AddRectFilled(at, {at.x + width + pad.x * 2.0f, bottom}, to_u32(palette::kPopup),
                       em * 0.6f);
    draw_fitted(draw, {at.x + pad.x, at.y + pad.y}, note_, width,
                to_u32(note_failed_ ? palette::kAlert : palette::kText));
}

std::optional<RequestId> SongMenu::take_added() { return std::exchange(added_, std::nullopt); }

} // namespace am::client
