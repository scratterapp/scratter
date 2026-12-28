#include "client/views/queue_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace am::client {

void QueueView::follow(const DaemonState& state) {
    if (library_ != nullptr) {
        known_.learn(library_->state());
    }
    if (search_ != nullptr) {
        known_.learn(search_->state());
        if (const std::uint64_t changes = search_->store_changes(); changes != store_changes_) {
            store_changes_ = changes;
            known_.forget_unknown();
            asked_list_.reset();
        }
        const std::vector<LookedUpSong> looked_up = search_->take_lookups();
        known_.learn(looked_up);
    }
    known_.learn(state);
}

bool QueueView::draw_menu(std::size_t index, std::optional<std::size_t> current,
                          std::optional<QueueEdit>& edit) {
    // The rows push their own spacing (none); a menu needs some.
    const float em = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 0.8f, em * 0.7f});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {em * 0.8f, em * 0.6f});
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, palette::kSurface);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, palette::kSurface);
    const bool open = ImGui::BeginPopupContextItem();
    if (open) {
        if (ImGui::IsWindowAppearing()) {
            edited_list_ = shown_list_;
        }
        if (edited_list_ != shown_list_) {
            ImGui::CloseCurrentPopup();
        } else {
            const std::uint32_t revision = shown_list_->revision;
            // Not for the song that plays, nor the one that's next already.
            if (current && index != *current && index != *current + 1 &&
                ImGui::MenuItem("Play next")) {
                // One from before the current song moves that song up a place.
                edit = QueueEdit{.kind = QueueEdit::Kind::Move,
                                 .index = index,
                                 .to = index < *current ? *current : *current + 1,
                                 .revision = revision,
                                 .from_menu = true};
            }
            if (ImGui::MenuItem("Remove from queue")) {
                edit = QueueEdit{.kind = QueueEdit::Kind::Remove,
                                 .index = index,
                                 .to = 0,
                                 .revision = revision,
                                 .from_menu = true};
            }
            const common::QueueItem& item = shown_list_->items[index];
            if (item.source == common::TrackSource::Catalog && item.catalog_id != 0 &&
                ImGui::MenuItem("Copy link")) {
                const KnownSong* const song = known_.find(item.catalog_id);
                linked_ = Linked{.catalog_id = item.catalog_id,
                                 .title = song != nullptr ? song->title : std::string{}};
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    return open;
}

void QueueView::draw_drag(float left, float right, float top, float row_height,
                          std::optional<QueueEdit>& edit) {
    if (!dragged_) {
        return;
    }
    if (edited_list_ != shown_list_) {
        dragged_.reset();
        return;
    }
    const std::size_t lines = shown_list_->items.size() + headings_.count();
    const float mouse_y = ImGui::GetMousePos().y;
    // Where the dragged row's top is now, in lines from the top of the list.
    const auto line =
        static_cast<std::size_t>(std::clamp(std::round((mouse_y - grabbed_at_ - top) / row_height),
                                            0.0f, static_cast<float>(lines - 1)));
    // Coming down onto a heading it stays above it, coming up below it.
    const std::size_t under = headings_.row_at(line);
    const std::size_t to = headings_.heading_at(line) && under > *dragged_ ? under - 1 : under;
    const bool dropped = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    if (!dropped && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        dragged_.reset(); // the window lost the focus, and with it where the mouse was
        return;
    }
    if (dropped) {
        if (to != *dragged_) {
            edit = QueueEdit{.kind = QueueEdit::Kind::Move,
                             .index = *dragged_,
                             .to = to,
                             .revision = shown_list_->revision};
        }
        dragged_.reset();
        return;
    }
    if (to != *dragged_) {
        const std::size_t edge = headings_.line_of(to) + (to > *dragged_ ? 1 : 0);
        const float y = top + static_cast<float>(edge) * row_height;
        ImGui::GetWindowDrawList()->AddLine({left, y}, {right, y}, to_u32(palette::kText),
                                            ImGui::GetFontSize() * 0.12f);
    }
    // Held near the top or bottom edge, the list scrolls, faster closer to it.
    const float panel_top = ImGui::GetWindowPos().y;
    const float panel_bottom = panel_top + ImGui::GetWindowHeight();
    const float over = mouse_y < panel_top + row_height      ? mouse_y - panel_top - row_height
                       : mouse_y > panel_bottom - row_height ? mouse_y - panel_bottom + row_height
                                                             : 0.0f;
    if (over != 0.0f) {
        const float speed = std::clamp(over * 8.0f, row_height * -20.0f, row_height * 20.0f);
        // The first frame after an idle window's sleep can be seconds long.
        const float seconds = std::min(ImGui::GetIO().DeltaTime, 0.05f);
        const float to_y =
            std::clamp(ImGui::GetScrollY() + speed * seconds, 0.0f, ImGui::GetScrollMaxY());
        scrolling_ = to_y != ImGui::GetScrollY();
        ImGui::SetScrollY(to_y);
    }
}

std::optional<QueueEdit> QueueView::draw(const Fonts& fonts, const DaemonState& state) {
    using namespace palette;
    follow(state);
    scrolling_ = false;
    const float em = ImGui::GetFontSize();
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;

    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Queue");
    ImGui::PopFont();

    const std::shared_ptr<const common::QueueList> last_list =
        std::exchange(shown_list_, state.queue_list);
    const common::QueueList* list = shown_list_.get();
    if (list == nullptr) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Loading the queue\xE2\x80\xA6");
        ImGui::PopStyleColor();
        shown_current_.reset();
        return std::nullopt;
    }
    // An edit moves the revision a moment before the new list is here. Until then
    // the row stays: the list's own index is from when it was fetched.
    const bool list_on_its_way =
        last_list == shown_list_ && shown_current_ && list->revision != state.queue_revision;
    const std::optional<std::size_t> current =
        list_on_its_way ? shown_current_ : current_queue_row(*list, state);

    if (last_list != shown_list_) {
        headings_ = queue_headings(*list);
    }
    // Only added up again for another list or name, not every frame.
    if (length_of_ != shown_list_ || length_changes_ != known_.changes()) {
        length_of_ = shown_list_;
        length_changes_ = known_.changes();
        length_ = queue_length(*list, known_);
    }
    const std::string summary = queue_summary(list->items.size(), current, length_);
    ImGui::PushFont(fonts.display_italic, kBodySize * 1.3f);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(summary.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
    const std::string cut_note = queue_cut_note(list->items.size());
    if (!cut_note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(cut_note.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    if (list->items.empty()) {
        ImGui::Dummy({0.0f, em * 0.6f});
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("Play a playlist or a song, and what's coming up shows here.");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        shown_current_.reset();
        return std::nullopt;
    }

    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const float title_x = left + em * 2.4f;
    const float time_width = em * 3.2f;
    const float title_width = right - time_width - title_x - em;
    const float heads_y = ImGui::GetCursorScreenPos().y + em * 1.2f;
    ImGui::SetCursorScreenPos({left, heads_y});
    small_caps(fonts, "#", kTextDim);
    ImGui::SetCursorScreenPos({title_x, heads_y});
    small_caps(fonts, "TITLE", kTextDim);
    ImGui::PushFont(fonts.body_bold, kBodySize * 0.72f);
    const float time_head_width = ImGui::CalcTextSize("TIME").x;
    ImGui::PopFont();
    ImGui::SetCursorScreenPos({right - time_head_width, heads_y});
    small_caps(fonts, "TIME", kTextDim);
    const float rule_y = heads_y + em * 1.3f;
    draw.AddLine({left, rule_y}, {right, rule_y}, to_u32(kRaised));
    ImGui::SetCursorScreenPos({left, rule_y + em * 0.5f});

    // A move to the next visible row, or an edit that only moves the same song, leaves the list
    // where the user put it.
    const float row_height = std::round(em * 2.7f); // ImGui lays rows out in whole pixels
    if (current) {
        const bool same_song =
            last_list != shown_list_ && last_list && shown_current_ &&
            *shown_current_ < last_list->items.size() && *current < list->items.size() &&
            last_list->items[*shown_current_].catalog_id == list->items[*current].catalog_id;
        const bool moved_on = current != shown_current_ && !same_song && !dragged_;
        const float row_y =
            ImGui::GetCursorPosY() + static_cast<float>(headings_.line_of(*current)) * row_height;
        const float view_top = ImGui::GetScrollY();
        const float view_bottom = view_top + ImGui::GetWindowHeight();
        const bool in_view = row_y >= view_top && row_y + row_height <= view_bottom;
        if (scroll_to_current_ || (moved_on && !in_view)) {
            // From the top when it's in sight there, so the heading is too (#744).
            const bool from_top = row_y + row_height <= ImGui::GetWindowHeight();
            ImGui::SetScrollY(from_top ? 0.0f : row_y - ImGui::GetWindowHeight() * 0.3f);
            scrolled_ = true;
        }
    }
    scroll_to_current_ = false;
    shown_current_ = current;

    // Not on a list a revision behind: it isn't the queue the daemon has now.
    const bool can_edit = state.has_queue && list->revision == state.queue_revision;
    std::optional<QueueEdit> edit;
    const float rows_top = ImGui::GetCursorScreenPos().y;
    std::vector<std::uint64_t> visible_unnamed;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(list->items.size() + headings_.count()), row_height);
    if (dragged_ && *dragged_ < list->items.size()) {
        // Out of sight too, or ImGui would take the mouse press from it.
        clipper.IncludeItemByIndex(static_cast<int>(headings_.line_of(*dragged_)));
    }
    while (clipper.Step()) {
        for (int line = clipper.DisplayStart; line < clipper.DisplayEnd; ++line) {
            const std::size_t index = headings_.row_at(static_cast<std::size_t>(line));
            if (headings_.heading_at(static_cast<std::size_t>(line))) {
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImGui::SetCursorScreenPos({left, at.y + row_height - em * 1.4f});
                const char* const heading = index == headings_.yours ? "ADDED BY YOU"
                                            : headings_.station      ? "STATION"
                                                                     : "AUTOPLAY";
                small_caps(fonts, heading, kTextDim);
                ImGui::SetCursorScreenPos({left, at.y});
                ImGui::Dummy({right - left, row_height});
                continue;
            }
            const QueueRowText text = queue_row_text(list->items[index], known_);
            if (needs_name_lookup(list->items[index], known_)) {
                visible_unnamed.push_back(list->items[index].catalog_id);
            }
            const bool playing = current == index;
            const bool played = current && index < *current;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::PushID(static_cast<int>(index));
            const bool clicked = ImGui::InvisibleButton("##row", {right - left, row_height},
                                                        ImGuiButtonFlags_EnableNav);
            const bool hovered = ImGui::IsItemHovered();
            if (ImGui::IsItemActivated()) {
                moved_ = false;
                edited_list_ = shown_list_;
                grabbed_at_ = ImGui::GetMousePos().y - at.y;
            }
            const bool same_list = edited_list_ == shown_list_; // as when it was pressed
            if (can_edit && !moved_ && same_list && ImGui::IsItemActive() &&
                ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
                moved_ = true;
                dragged_ = index;
            }
            // A key presses and lets go at once.
            const bool by_key = !ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            if (clicked && can_edit && !moved_ && (same_list || by_key) && !playing) {
                edit = QueueEdit{.kind = QueueEdit::Kind::Play,
                                 .index = index,
                                 .to = 0,
                                 .revision = list->revision};
            }
            if (hovered && can_edit && !playing) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
            const bool lit = (can_edit && draw_menu(index, current, edit)) || dragged_ == index;
            ImGui::PopID();
            if (playing || hovered || lit) {
                draw.AddRectFilled({left - em * 0.6f, at.y + em * 0.1f},
                                   {right + em * 0.6f, at.y + row_height - em * 0.1f},
                                   to_u32(playing || lit ? kRaised : kSurface), em * 0.4f);
            }

            const float middle_y = at.y + (row_height - em) * 0.5f;
            if (playing) {
                draw_play_mark(draw, {left, at.y + row_height * 0.5f});
            } else {
                const std::string number = std::to_string(index + 1);
                draw.AddText({left, middle_y}, to_u32(kTextDim), number.c_str());
            }

            const ImVec4 title_color = playing || (!played && text.known) ? kText : kTextDim;
            bool cut = false;
            if (text.artist.empty()) {
                cut = draw_fitted(draw, {title_x, middle_y}, text.title, title_width,
                                  to_u32(title_color));
            } else {
                const float title_y = at.y + row_height * 0.5f - em * 1.0f;
                cut = draw_fitted(draw, {title_x, title_y}, text.title, title_width,
                                  to_u32(title_color));
                ImGui::PushFont(nullptr, kBodySize * 0.82f);
                cut = draw_fitted(draw, {title_x, title_y + em * 1.15f}, text.artist, title_width,
                                  to_u32(kTextDim)) ||
                      cut;
                ImGui::PopFont();
            }
            if (cut && hovered && !dragged_) {
                ImGui::SetTooltip("%s%s%s", text.title.c_str(), text.artist.empty() ? "" : "\n",
                                  text.artist.c_str());
            }

            if (text.duration_micros > 0) {
                const std::string length = format_clock(text.duration_micros);
                const float length_width = ImGui::CalcTextSize(length.c_str()).x;
                draw.AddText({right - length_width, middle_y}, to_u32(kTextDim), length.c_str());
            }
        }
    }
    ImGui::PopStyleVar();
    draw_drag(left, right, rows_top, row_height, edit);
    ImGui::Dummy({0.0f, em});

    // A new list asks for all its unnamed songs (rows on screen last, so they go first); after that
    // only rows on screen.
    if (search_ != nullptr) {
        if (state.queue_list != asked_list_) {
            asked_list_ = state.queue_list;
            std::vector<std::uint64_t> rest;
            for (const common::QueueItem& item : list->items) {
                if (needs_name_lookup(item, known_)) {
                    rest.push_back(item.catalog_id);
                }
            }
            search_->lookup_songs(rest);
        }
        if (!visible_unnamed.empty()) {
            search_->lookup_songs(visible_unnamed);
        }
    }
    return edit;
}

} // namespace am::client
