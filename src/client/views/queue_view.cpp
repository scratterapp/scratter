#include "client/views/queue_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <string>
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
            asked_list_.reset(); // ask for the names it hadn't
        }
        const std::vector<LookedUpSong> looked_up = search_->take_lookups();
        known_.learn(looked_up);
    }
    known_.learn(state);
}

std::optional<std::size_t> QueueView::draw(const Fonts& fonts, const DaemonState& state) {
    using namespace palette;
    follow(state);
    const float em = ImGui::GetFontSize();
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;

    small_caps(fonts, "PLAY QUEUE", kTextDim);
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Queue");
    ImGui::PopFont();

    const common::QueueList* list = state.queue_list.get();
    if (list == nullptr) {
        // Asked for straight after the hello; here in a moment.
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Loading the queue\xE2\x80\xA6");
        ImGui::PopStyleColor();
        shown_current_.reset();
        return std::nullopt;
    }
    const std::optional<std::size_t> current = current_queue_row(*list, state);

    const std::string summary = queue_summary(list->items.size(), current);
    ImGui::PushFont(fonts.display_italic, kBodySize * 1.3f);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::TextUnformatted(summary.c_str());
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

    // The column heads, as in a playlist.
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

    // Follow the song that plays: to it when the pane opens, and again when
    // it moves on out of sight. One moving on to the next row in view leaves
    // the list where the user put it.
    const float row_height = em * 2.7f;
    if (current) {
        const float row_y = ImGui::GetCursorPosY() + static_cast<float>(*current) * row_height;
        const float view_top = ImGui::GetScrollY();
        const float view_bottom = view_top + ImGui::GetWindowHeight();
        const bool in_view = row_y >= view_top && row_y + row_height <= view_bottom;
        if (scroll_to_current_ || (current != shown_current_ && !in_view)) {
            ImGui::SetScrollY(std::max(0.0f, row_y - ImGui::GetWindowHeight() * 0.3f));
        }
    }
    scroll_to_current_ = false;
    shown_current_ = current;

    // A click on a song other than the one that plays asks to jump to it. Only
    // on the newest list: one a revision behind (a replace the daemon is still
    // answering) would send the queue back to what it just left.
    const bool can_jump = state.has_queue && list->revision == state.queue_revision;
    std::optional<std::size_t> jump;
    std::vector<std::uint64_t> visible_unnamed; // the rows drawn that still need a name
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(list->items.size()), row_height);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const auto index = static_cast<std::size_t>(row);
            const QueueRowText text = queue_row_text(list->items[index], known_);
            if (needs_name_lookup(list->items[index], known_)) {
                visible_unnamed.push_back(list->items[index].catalog_id);
            }
            const bool playing = current == index;
            const bool played = current && index < *current;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::PushID(row);
            const bool clicked = ImGui::InvisibleButton("##row", {right - left, row_height},
                                                        ImGuiButtonFlags_EnableNav);
            const bool hovered = ImGui::IsItemHovered();
            if (clicked && can_jump && !playing) {
                jump = index;
            }
            if (hovered && can_jump && !playing) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
            ImGui::PopID();
            if (playing || hovered) {
                draw.AddRectFilled({left - em * 0.6f, at.y + em * 0.1f},
                                   {right + em * 0.6f, at.y + row_height - em * 0.1f},
                                   to_u32(playing ? kRaised : kSurface), em * 0.4f);
            }

            const float middle_y = at.y + (row_height - em) * 0.5f;
            if (playing) {
                // A small play mark where the number would be.
                const float mark = em * 0.7f;
                const float mark_y = at.y + row_height * 0.5f;
                draw.AddTriangleFilled({left, mark_y - mark * 0.5f}, {left, mark_y + mark * 0.5f},
                                       {left + mark * 0.85f, mark_y}, to_u32(kText));
            } else {
                const std::string number = std::to_string(index + 1);
                draw.AddText({left, middle_y}, to_u32(kTextDim), number.c_str());
            }

            // Songs already played, and ones without a name, are dimmed.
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
            if (cut && hovered) {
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
    ImGui::Dummy({0.0f, em});

    // Ask the catalog for the names missing. A new list asks for all of its
    // unnamed songs, the rest of the queue behind the rows on screen (the
    // later call goes first); after that only the rows on screen are asked
    // again, so one scrolled to before its turn is moved up. Each id goes out
    // once (CatalogSearch::lookup_songs).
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
    return jump;
}

} // namespace am::client
