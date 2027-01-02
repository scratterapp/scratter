#include "client/views/backdrop.hpp"

#include "client/theme.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <utility>

namespace am::client {

namespace {

// Stretched over the whole window. There's no detail in it to lose.
constexpr int kWidth = 192;
constexpr int kHeight = 120;

TexturePtr make_texture(SDL_Renderer& renderer, std::span<const std::uint8_t> pixels) {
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
    Layer layer{.texture = nullptr, .top = palette::kBackground, .since = ImGui::GetTime()};
    if (colors) {
        const std::vector<std::uint8_t> pixels = backdrop_pixels(*colors, kWidth, kHeight);
        layer.texture = make_texture(renderer, pixels);
        if (layer.texture) {
            const auto [red, green, blue] = top_edge_color(pixels, kWidth);
            layer.top = {red, green, blue, 1.0f};
        }
    }
    layers_.push_back(std::move(layer));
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
        const ImVec4& top = layers_[i].top;
        top_color_ = {std::lerp(top_color_.x, top.x, alpha), std::lerp(top_color_.y, top.y, alpha),
                      std::lerp(top_color_.z, top.z, alpha), 1.0f};
        if (SDL_Texture* const texture = layers_[i].texture.get()) {
            behind.AddImage(static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(texture)),
                            viewport.Pos, far, {0, 0}, {1, 1}, to_u32({1, 1, 1, 1}, alpha));
        } else {
            behind.AddRectFilled(viewport.Pos, far, to_u32(palette::kBackground, alpha));
        }
    }
}

void Backdrop::ease_from_top() const {
    constexpr float kHeightInLines = 6.0f;
    constexpr int kSteps = 12; // ImGui only blends in straight lines
    const ImGuiViewport& viewport = *ImGui::GetMainViewport();
    const float height = std::min(ImGui::GetFontSize() * kHeightInLines, viewport.Size.y / 2.0f);
    const auto color_at = [&](int step) {
        const float down = static_cast<float>(step) / static_cast<float>(kSteps);
        return to_u32(top_color_, 1.0f - down * down * (3.0f - 2.0f * down));
    };
    const auto y_at = [&](int step) {
        return viewport.Pos.y + height * static_cast<float>(step) / static_cast<float>(kSteps);
    };
    ImDrawList& behind = *ImGui::GetBackgroundDrawList();
    for (int step = 0; step < kSteps; ++step) {
        const ImU32 upper = color_at(step);
        const ImU32 lower = color_at(step + 1);
        behind.AddRectFilledMultiColor({viewport.Pos.x, y_at(step)},
                                       {viewport.Pos.x + viewport.Size.x, y_at(step + 1)}, upper,
                                       upper, lower, lower);
    }
}

} // namespace am::client
