#include "client/views/backdrop.hpp"

#include "client/theme.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstdint>
#include <utility>

namespace am::client {

namespace {

// Stretched over the whole window. There's no detail in it to lose.
constexpr int kWidth = 192;
constexpr int kHeight = 120;

TexturePtr make_texture(SDL_Renderer& renderer, const CoverColors& colors) {
    const std::vector<std::uint8_t> pixels = backdrop_pixels(colors, kWidth, kHeight);
    TexturePtr texture{SDL_CreateTexture(&renderer, SDL_PIXELFORMAT_RGBA32,
                                         SDL_TEXTUREACCESS_STATIC, kWidth, kHeight)};
    if (!texture || !SDL_UpdateTexture(texture.get(), nullptr, pixels.data(), kWidth * 4) ||
        !SDL_SetTextureScaleMode(texture.get(), SDL_SCALEMODE_LINEAR) ||
        !SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_BLEND)) {
        return nullptr;
    }
    return texture;
}

} // namespace

void Backdrop::show(SDL_Renderer& renderer, const std::optional<CoverColors>& colors) {
    if (!layers_.empty() && colors == shown_) {
        return;
    }
    shown_ = colors;
    layers_.push_back(
        {.texture = colors ? make_texture(renderer, *colors) : nullptr, .since = ImGui::GetTime()});
}

void Backdrop::draw(SDL_Renderer& renderer, std::string_view artwork_url) {
    const std::optional<CoverColors> colors =
        artwork_url.empty() ? std::nullopt : covers_.colors(artwork_url);
    // While a cover is on its way, the last one's colors stay.
    if (colors || artwork_url.empty() || layers_.empty() || covers_.failed(artwork_url)) {
        show(renderer, colors);
    }

    const double now = ImGui::GetTime();
    const auto solid = [&](const Layer& layer) { return now - layer.since >= kFadeSeconds; };
    // The first one has nothing to fade from. What a solid one covers is done with: the last
    // frame's drawing, the only one that used it, is over.
    while (layers_.size() > 1 && solid(layers_[1])) {
        layers_.erase(layers_.begin());
    }

    const ImGuiViewport& viewport = *ImGui::GetMainViewport();
    const ImVec2 far{viewport.Pos.x + viewport.Size.x, viewport.Pos.y + viewport.Size.y};
    ImDrawList& behind = *ImGui::GetBackgroundDrawList();
    for (std::size_t i = 0; i < layers_.size(); ++i) {
        const auto in =
            static_cast<float>(std::clamp((now - layers_[i].since) / kFadeSeconds, 0.0, 1.0));
        const float alpha = i == 0 ? 1.0f : in * in * (3.0f - 2.0f * in);
        if (SDL_Texture* const texture = layers_[i].texture.get()) {
            behind.AddImage(static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(texture)),
                            viewport.Pos, far, {0, 0}, {1, 1}, to_u32({1, 1, 1, 1}, alpha));
        } else {
            behind.AddRectFilled(viewport.Pos, far, to_u32(palette::kBackground, alpha));
        }
    }
}

} // namespace am::client
