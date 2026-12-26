#include "client/views/artist_view.hpp"

#include "client/views/cover_tile.hpp"
#include "client/views/drawing.hpp"
#include "client/views/song_rows.hpp"

#include <imgui.h>

#include <cstdint>
#include <span>

namespace am::client {

namespace {

void text(std::string_view words, ImVec4 color) {
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(words.data(), words.data() + words.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

// One click plays, as on Search's own songs. A double-click's second press or
// release doesn't count: its first may have opened this page or played already.
std::optional<std::size_t> clicked_song(std::span<const net::Song> songs, std::uint64_t playing,
                                        SongMenu& menu, DaemonLink& link) {
    std::optional<std::size_t> clicked;
    (void)draw_song_rows(songs, SongTable::Playlist, clicked, playing, menu, link);
    if (!clicked || songs[*clicked].catalog_id == 0 || ends_double_click() ||
        ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        return std::nullopt;
    }
    return clicked;
}

std::optional<std::size_t> clicked_album(std::span<const net::HomeItem> albums,
                                         std::string_view loading_album, bool signed_in,
                                         CoverArt* covers, SongMenu& menu, UserLibrary& library) {
    const CoverGrid grid = CoverGrid::fit();
    std::optional<std::size_t> clicked;
    for (std::size_t i = 0; i < albums.size(); ++i) {
        if (i % static_cast<std::size_t>(grid.columns) != 0) {
            ImGui::SameLine(0.0f, grid.gap);
        }
        if (cover_tile(albums[i], i, grid, albums[i].id == loading_album, covers, menu, library,
                       signed_in) &&
            !ends_double_click()) {
            clicked = i;
        }
    }
    return clicked;
}

} // namespace

ArtistClick draw_artist(const Fonts& fonts, const ArtistState& artist, std::string_view problem,
                        std::string_view loading_album, std::uint64_t playing, bool signed_in,
                        CoverArt* covers, SongMenu& menu, UserLibrary& library, DaemonLink& link) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    ArtistClick click;
    click.back = chip("Back to Search", false) && !ends_double_click();
    ImGui::Dummy({0.0f, em * 0.6f});

    small_caps(fonts, "ARTIST", kTextDim);
    const std::string_view name = artist.page && !artist.page->page.artist.name.empty()
                                      ? artist.page->page.artist.name
                                  : artist.name.empty() ? std::string_view{"Unnamed artist"}
                                                        : std::string_view{artist.name};
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    text(name, kText);
    ImGui::PopFont();
    if (!problem.empty()) {
        ImGui::Dummy({0.0f, em * 0.2f});
        text(problem, kAlert);
    }
    ImGui::Dummy({0.0f, em * 0.8f});

    if (artist.status == SearchStatus::NoToken || artist.status == SearchStatus::Failed) {
        text(artist.message, kAlert);
        ImGui::Dummy({0.0f, em * 0.4f});
        click.retry = chip("Try again", true);
        return click;
    }
    if (!artist.page) {
        text("Loading\xE2\x80\xA6", kTextDim);
        return click;
    }
    const net::ArtistPage& page = artist.page->page;
    if (page.top_songs.empty() && page.albums.empty()) {
        text("No songs or albums from this artist", kTextDim);
        return click;
    }
    if (!page.top_songs.empty()) {
        small_caps(fonts, "TOP SONGS", kTextDim);
        draw_song_heads(fonts, SongTable::Playlist, ImGui::GetCursorScreenPos().y + em * 0.6f);
        click.song = clicked_song(page.top_songs, playing, menu, link);
    }
    if (!page.albums.empty()) {
        small_caps(fonts, "ALBUMS", kTextDim);
        ImGui::Dummy({0.0f, em * 0.3f});
        click.album = clicked_album(page.albums, loading_album, signed_in, covers, menu, library);
        ImGui::Dummy({0.0f, em});
    }
    return click;
}

} // namespace am::client
