#include "client/views/cover_tile.hpp"

#include "client/theme.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"

#include <imgui.h>

#include <algorithm>

namespace am::client {

namespace {

// On the ImGui item just made, whose corner is `at`.
void draw_tile(ImVec2 at, std::string_view name, std::string_view by, const net::Artwork& artwork,
               std::size_t which, float side, bool lit, CoverArt* covers) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    if (lit || ImGui::IsItemHovered()) {
        const float edge = em * 0.4f;
        draw.AddRectFilled({at.x - edge, at.y - edge},
                           {at.x + side + edge, at.y + side + em * 3.0f}, to_u32(kSurface),
                           em * 0.6f);
    }
    draw_cover(draw, at, side, which, covers, artwork.url_template, artwork.width);
    const bool cut = draw_fitted(draw, {at.x, at.y + side + em * 0.4f}, name, side, to_u32(kText));
    ImGui::PushFont(nullptr, kBodySize * 0.82f);
    draw_fitted(draw, {at.x, at.y + side + em * 1.55f}, by, side, to_u32(kTextDim));
    ImGui::PopFont();
    if (cut) {
        ImGui::SetItemTooltip("%.*s", static_cast<int>(name.size()), name.data());
    }
}

} // namespace

CoverGrid CoverGrid::fit(float letters) {
    const float em = ImGui::GetFontSize();
    const float gap = em * 1.1f;
    const float width = ImGui::GetContentRegionAvail().x;
    const int columns = std::max(1, static_cast<int>((width + gap) / (em * letters + gap)));
    return {.columns = columns,
            .side = (width - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns),
            .gap = gap};
}

float CoverGrid::row_height() const {
    return side + ImGui::GetFontSize() * 3.0f + ImGui::GetStyle().ItemSpacing.y;
}

std::string_view item_name(const net::HomeItem& item) {
    if (!item.name.empty()) {
        return item.name;
    }
    switch (item.kind) {
    case net::HomeItemKind::Album:
        return "Untitled album";
    case net::HomeItemKind::Station:
        return "Untitled station";
    case net::HomeItemKind::Playlist:
        break;
    }
    return "Untitled playlist";
}

bool cover_tile(const net::HomeItem& item, std::size_t which, const CoverGrid& grid, bool busy,
                CoverArt* covers, SongMenu& menu, UserLibrary& library, bool signed_in) {
    const float em = ImGui::GetFontSize();
    const float side = grid.side;
    const std::string_view name = item_name(item);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::PushID(static_cast<int>(which));
    const bool clicked =
        ImGui::InvisibleButton("##item", {side, side + em * 3.0f}, ImGuiButtonFlags_EnableNav);
    // Before the early return below: on Home an open menu stays while its cover
    // is scrolled out of view. Albums doesn't draw those rows at all.
    // A station's songs aren't known before it plays, so it has none.
    const bool menu_open =
        item.kind != net::HomeItemKind::Station && menu.draw_item(item, name, signed_in, library);
    ImGui::PopID();
    if (!ImGui::IsItemVisible()) {
        return clicked; // its cover isn't needed until it's scrolled to
    }
    draw_tile(at, name, busy ? "Loading\xE2\x80\xA6" : item.by, item.artwork, which, side,
              busy || menu_open, covers);
    return clicked;
}

bool artist_tile(const net::Artist& artist, std::size_t which, const CoverGrid& grid,
                 CoverArt* covers) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::PushID(static_cast<int>(which));
    const bool clicked =
        ImGui::InvisibleButton("##artist", {grid.side, grid.side + ImGui::GetFontSize() * 3.0f},
                               ImGuiButtonFlags_EnableNav);
    ImGui::PopID();
    if (ImGui::IsItemVisible()) {
        draw_tile(at, artist.name.empty() ? "Unnamed artist" : artist.name, {}, artist.artwork,
                  which, grid.side, false, covers);
    }
    return clicked;
}

} // namespace am::client
