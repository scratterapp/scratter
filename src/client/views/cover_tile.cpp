#include "client/views/cover_tile.hpp"

#include "client/theme.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"

#include <imgui.h>

#include <algorithm>

namespace am::client {

CoverGrid CoverGrid::fit() {
    const float em = ImGui::GetFontSize();
    const float gap = em * 1.1f;
    const float width = ImGui::GetContentRegionAvail().x;
    const int columns = std::max(1, static_cast<int>((width + gap) / (em * 9.0f + gap)));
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
    return item.kind == net::HomeItemKind::Album ? "Untitled album" : "Untitled playlist";
}

bool cover_tile(const net::HomeItem& item, std::size_t which, const CoverGrid& grid, bool busy,
                CoverArt* covers, SongMenu& menu, UserLibrary& library) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const float side = grid.side;
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const std::string_view name = item_name(item);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::PushID(static_cast<int>(which));
    const bool clicked =
        ImGui::InvisibleButton("##item", {side, side + em * 3.0f}, ImGuiButtonFlags_EnableNav);
    // Before the early return below: on Home an open menu stays while its cover
    // is scrolled out of view. Albums doesn't draw those rows at all.
    const bool menu_open = menu.draw_item(item.href, name, true, library);
    ImGui::PopID();
    if (!ImGui::IsItemVisible()) {
        return clicked; // its cover isn't needed until it's scrolled to
    }
    const bool hovered = ImGui::IsItemHovered();
    if (hovered || busy || menu_open) {
        const float edge = em * 0.4f;
        draw.AddRectFilled({at.x - edge, at.y - edge},
                           {at.x + side + edge, at.y + side + em * 3.0f}, to_u32(kSurface),
                           em * 0.6f);
    }
    draw_cover(draw, at, side, which, covers, item.artwork.url_template, item.artwork.width);
    const bool cut = draw_fitted(draw, {at.x, at.y + side + em * 0.4f}, name, side, to_u32(kText));
    ImGui::PushFont(nullptr, kBodySize * 0.82f);
    draw_fitted(draw, {at.x, at.y + side + em * 1.55f}, busy ? "Loading\xE2\x80\xA6" : item.by,
                side, to_u32(kTextDim));
    ImGui::PopFont();
    if (cut) {
        ImGui::SetItemTooltip("%.*s", static_cast<int>(name.size()), name.data());
    }
    return clicked;
}

} // namespace am::client
