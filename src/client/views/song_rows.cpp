#include "client/views/song_rows.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"

#include <imgui.h>

#include <string>
#include <string_view>
#include <vector>

namespace am::client {

namespace {

// Where the columns are, in screen pixels.
struct Columns {
    float left = 0.0f;
    float right = 0.0f;
    float title_x = 0.0f;
    float title_width = 0.0f;
    bool album_shown = false;
    float album_x = 0.0f;
    float album_width = 0.0f;
};

// A narrow window drops the album column first.
Columns columns_of(SongTable table) {
    const float em = ImGui::GetFontSize();
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;
    const bool album_shown = table == SongTable::Playlist && right - left > em * 26.0f;
    const float title_x = left + em * 2.4f;
    const float time_width = em * 3.2f;
    const float album_x = album_shown ? left + (right - left) * 0.58f : right - time_width;
    return {.left = left,
            .right = right,
            .title_x = title_x,
            .title_width = album_x - title_x - em,
            .album_shown = album_shown,
            .album_x = album_x,
            .album_width = right - time_width - album_x - em};
}

} // namespace

float song_row_height() { return ImGui::GetFontSize() * 2.7f; }

void draw_song_heads(const Fonts& fonts, SongTable table, float y, SongOrder* order) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const Columns at_x = columns_of(table);
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const auto head = [&](float x, const char* text, SongColumn column) {
        const bool sorted = order != nullptr && order->by == column && column != SongColumn::Number;
        bool hovered = false;
        ImGui::PushFont(fonts.body_bold, kBodySize * 0.72f);
        const float width = ImGui::CalcTextSize(text).x;
        ImGui::PopFont();
        const float arrow = em * 0.8f; // room for it, next to the word
        // The last column's words end at the edge, so its arrow goes before.
        const bool arrow_first = column == SongColumn::Time;
        if (order != nullptr) {
            ImGui::SetCursorScreenPos({arrow_first ? x - arrow : x, y - em * 0.3f});
            if (ImGui::InvisibleButton(text, {width + arrow, em * 1.4f},
                                       ImGuiButtonFlags_EnableNav)) {
                *order = order_after_click(*order, column);
            }
            hovered = ImGui::IsItemHovered();
            ImGui::SetItemTooltip("%s", column == SongColumn::Number ? "The playlist's own order"
                                                                     : "Sort by this");
        }
        const ImVec4 color = sorted || hovered ? kText : kTextDim;
        if (sorted) {
            const float middle = arrow_first ? x - arrow * 0.6f : x + width + arrow * 0.6f;
            const float up = y + em * 0.24f;
            const float down = y + em * 0.52f;
            const float tip = order->backwards ? down : up;
            const float base = order->backwards ? up : down;
            draw.AddTriangleFilled({middle, tip}, {middle - em * 0.2f, base},
                                   {middle + em * 0.2f, base}, to_u32(color));
        }
        ImGui::SetCursorScreenPos({x, y});
        small_caps(fonts, text, color);
    };
    head(at_x.left, "#", SongColumn::Number);
    head(at_x.title_x, "TITLE", SongColumn::Title);
    if (at_x.album_shown) {
        head(at_x.album_x, "ALBUM", SongColumn::Album);
    }
    ImGui::PushFont(fonts.body_bold, kBodySize * 0.72f);
    const float time_head_width = ImGui::CalcTextSize("TIME").x;
    ImGui::PopFont();
    head(at_x.right - time_head_width, "TIME", SongColumn::Time);
    const float rule_y = y + em * 1.3f;
    draw.AddLine({at_x.left, rule_y}, {at_x.right, rule_y}, to_u32(kRaised));
    ImGui::SetCursorScreenPos({at_x.left, rule_y + em * 0.5f});
}

std::optional<std::size_t> draw_song_rows(std::span<const net::Song> songs, SongTable table,
                                          std::optional<std::size_t>& picked, std::uint64_t playing,
                                          SongMenu& menu, DaemonLink& link,
                                          const std::vector<std::size_t>* only) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const Columns at_x = columns_of(table);
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    // The songs. Only the rows on screen are laid out (ImGuiListClipper), so
    // a playlist of thousands costs the same per frame as one of ten.
    const float row_height = song_row_height();
    std::optional<std::size_t> play;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(only != nullptr ? only->size() : songs.size()), row_height);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const auto shown = static_cast<std::size_t>(row);
            const std::size_t index = only != nullptr ? (*only)[shown] : shown;
            const net::Song& song = songs[index];
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::PushID(static_cast<int>(index));
            const bool clicked = ImGui::InvisibleButton(
                "##song", {at_x.right - at_x.left, row_height}, ImGuiButtonFlags_EnableNav);
            const bool hovered = ImGui::IsItemHovered();
            const bool held = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
            const bool double_clicked =
                hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            const bool activated_key =
                ImGui::IsItemFocused() && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                                           ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
            const bool menu_open = menu.draw(song, link);
            ImGui::PopID();
            if (clicked || double_clicked || activated_key) {
                picked = index;
            }
            if ((double_clicked || activated_key) && song.catalog_id != 0) {
                play = index;
            }
            const bool lit = picked == index;
            if (lit || hovered || menu_open) {
                draw.AddRectFilled({at_x.left - em * 0.6f, at.y + em * 0.1f},
                                   {at_x.right + em * 0.6f, at.y + row_height - em * 0.1f},
                                   to_u32(lit ? kRaised : kSurface), em * 0.4f);
            }

            const float middle_y = at.y + (row_height - em) * 0.5f;
            if (playing != 0 && song.catalog_id == playing) {
                draw_play_mark(draw, {at_x.left, at.y + row_height * 0.5f});
            } else {
                const std::string number = std::to_string(index + 1);
                draw.AddText({at_x.left, middle_y}, to_u32(lit ? kText : kTextDim), number.c_str());
            }

            const float title_y = at.y + row_height * 0.5f - em * 1.0f;
            const ImVec4 title_color = (lit || song.catalog_id != 0) ? kText : kTextDim;
            bool cut = draw_title(draw, {at_x.title_x, title_y}, song.title, at_x.title_width,
                                  to_u32(title_color), song.explicit_words);
            ImGui::PushFont(nullptr, kBodySize * 0.82f);
            cut = draw_fitted(draw, {at_x.title_x, title_y + em * 1.15f}, song.artist,
                              at_x.title_width, to_u32(kTextDim)) ||
                  cut;
            ImGui::PopFont();
            if (at_x.album_shown) {
                cut = draw_fitted(draw, {at_x.album_x, middle_y}, song.album, at_x.album_width,
                                  to_u32(kTextDim)) ||
                      cut;
            }
            constexpr const char* kNoId = "This song has no catalog id, so it can't be played";
            if (cut && hovered) {
                const auto safe_data = [](std::string_view sv) {
                    return sv.empty() ? "" : sv.data();
                };
                ImGui::SetTooltip("%.*s\n%.*s  \xC2\xB7  %.*s%s%s",
                                  static_cast<int>(song.title.size()), safe_data(song.title),
                                  static_cast<int>(song.artist.size()), safe_data(song.artist),
                                  static_cast<int>(song.album.size()), safe_data(song.album),
                                  song.catalog_id == 0 ? "\n" : "",
                                  song.catalog_id == 0 ? kNoId : "");
            } else if (song.catalog_id == 0 && held) {
                ImGui::SetTooltip("%s", kNoId);
            }

            const std::string length = format_clock(song.duration_micros);
            const float length_width = ImGui::CalcTextSize(length.c_str()).x;
            draw.AddText({at_x.right - length_width, middle_y}, to_u32(kTextDim), length.c_str());
        }
    }
    ImGui::PopStyleVar();
    ImGui::Dummy({0.0f, em});
    return play;
}

} // namespace am::client
