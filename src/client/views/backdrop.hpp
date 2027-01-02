#pragma once

// What's behind the window's views in the Sleeve theme (#839): the colors of the cover that
// plays, fading over to the next song's.

#include "client/cover_colors.hpp"
#include "client/views/cover_art.hpp"

#include <SDL3/SDL_render.h>
#include <imgui.h>

#include <optional>
#include <string_view>
#include <vector>

namespace am::client {

class Backdrop {
  public:
    static constexpr double kFadeSeconds = 1.1;

    // `covers` must outlive this.
    explicit Backdrop(CoverArt& covers) : covers_(covers) {}

    // Call once a frame, before the views, while a theme shows it. `artwork_url` is the
    // playing song's, or empty for none. The colors before stay until a new cover is here.
    void draw(SDL_Renderer& renderer, std::string_view artwork_url);

    // Whether the next frame looks different.
    [[nodiscard]] bool fading() const { return layers_.size() > 1; }
    // What it shows or fades to; none for plain dark.
    [[nodiscard]] const std::optional<CoverColors>& colors() const { return shown_; }

    // The top edge's average color as last drawn, for the title bar.
    [[nodiscard]] const ImVec4& top_color() const { return top_color_; }
    // Starts from that color along the whole top edge and eases into the cover's, so a title bar
    // in it has no edge below it. After draw().
    void ease_from_top() const;

  private:
    struct Layer {
        TexturePtr texture; // null: plain dark
        ImVec4 top;
        double since = 0.0;
    };
    void show(SDL_Renderer& renderer, const std::optional<CoverColors>& colors);

    CoverArt& covers_;
    std::optional<CoverColors> shown_;
    std::vector<Layer> layers_; // the newest last, fading in over those before it
    ImVec4 top_color_;
};

} // namespace am::client
