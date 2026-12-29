#include "client/views/cover_art.hpp"

#include "client/views/drawing.hpp"

#include <SDL3/SDL_iostream.h>
#include <SDL3_image/SDL_image.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace am::client {

namespace {

struct StreamDeleter {
    void operator()(SDL_IOStream* stream) const noexcept { SDL_CloseIO(stream); }
};

} // namespace

std::expected<SurfacePtr, CoverRefusal> decode_cover(const CoverBytes& cover) {
    const std::unique_ptr<SDL_IOStream, StreamDeleter> stream{
        SDL_IOFromConstMem(cover.bytes.data(), cover.bytes.size())};
    if (!stream) {
        return std::unexpected(CoverRefusal::Undecodable);
    }
    // Avoid IMG_Load_IO() sniffing extra formats. On Windows, WIC still sniffs bytes, so
    // check_cover_bytes() filters formats. Call on the window thread: SDL_Init(SDL_INIT_VIDEO)
    // only initializes COM there.
    SurfacePtr surface{cover.info.format == ImageFormat::Png ? IMG_LoadPNG_IO(stream.get())
                                                             : IMG_LoadJPG_IO(stream.get())};
    if (!surface || surface->w != static_cast<int>(cover.info.width) ||
        surface->h != static_cast<int>(cover.info.height)) {
        return std::unexpected(CoverRefusal::Undecodable);
    }
    return surface;
}

SurfacePtr fit_cover(SurfacePtr picture) {
    const int side = std::min(picture->w, picture->h);
    if (picture->w == picture->h && side <= kMaxTextureSide) {
        return picture;
    }
    SDL_Rect from{.x = (picture->w - side) / 2, .y = (picture->h - side) / 2, .w = side, .h = side};
    // Halve iteratively so SDL's 2x2 linear filter doesn't skip pixels.
    while (true) {
        const int to = std::max(from.w / 2, std::min(from.w, kMaxTextureSide));
        SurfacePtr smaller{SDL_CreateSurface(to, to, SDL_PIXELFORMAT_RGBA32)};
        // Copied as it is, see-through parts too, not blended onto nothing.
        if (!smaller || !SDL_SetSurfaceBlendMode(picture.get(), SDL_BLENDMODE_NONE) ||
            !SDL_BlitSurfaceScaled(picture.get(), &from, smaller.get(), nullptr,
                                   SDL_SCALEMODE_LINEAR)) {
            return nullptr;
        }
        picture = std::move(smaller);
        if (to <= kMaxTextureSide) {
            return picture;
        }
        from = {.x = 0, .y = 0, .w = to, .h = to};
    }
}

namespace {

// Null on SDL failure. Takes a picture fit_cover() made square.
std::optional<CoverColors> colors_of(SDL_Surface& square) {
    constexpr auto kSide = static_cast<int>(kColorSample);
    const SurfacePtr small{SDL_CreateSurface(kSide, kSide, SDL_PIXELFORMAT_RGBA32)};
    // Black under a cover's see-through parts, not their hidden colors. RGBA32 rows have no
    // padding, so the pixels are one block.
    if (!small || small->pitch != kSide * 4 ||
        !SDL_FillSurfaceRect(small.get(), nullptr, SDL_MapSurfaceRGBA(small.get(), 0, 0, 0, 255)) ||
        !SDL_BlitSurfaceScaled(&square, nullptr, small.get(), nullptr, SDL_SCALEMODE_LINEAR)) {
        return std::nullopt;
    }
    return cover_colors(CoverSample{static_cast<const std::uint8_t*>(small->pixels),
                                    kColorSample * kColorSample * 4});
}

} // namespace

std::expected<UploadedCover, CoverRefusal> upload_cover(SDL_Renderer& renderer,
                                                        const CoverBytes& cover) {
    auto decoded = decode_cover(cover);
    if (!decoded) {
        return std::unexpected(decoded.error());
    }
    const SurfacePtr surface = fit_cover(std::move(*decoded));
    if (!surface) {
        return std::unexpected(CoverRefusal::Undecodable);
    }
    TexturePtr texture{SDL_CreateTextureFromSurface(&renderer, surface.get())};
    // Force BLEND even for opaque covers so ImGui's rounded-corner AA isn't jagged.
    if (!texture || !SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_BLEND)) {
        return std::unexpected(CoverRefusal::Undecodable);
    }
    const std::optional<CoverColors> colors = colors_of(*surface);
    if (!colors) {
        return std::unexpected(CoverRefusal::Undecodable);
    }
    return UploadedCover{.texture = std::move(texture), .colors = *colors};
}

CoverArt::CoverArt(CoverFetcherOptions options, std::function<void()> wake,
                   std::size_t max_texture_bytes, std::chrono::milliseconds retry_after)
    : wake_(wake), max_texture_bytes_(max_texture_bytes), retry_after_(retry_after),
      fetcher_(options, std::move(wake)) {}

ImTextureID CoverArt::texture(std::string_view url) {
    auto it = entries_.find(url);
    if (it == entries_.end()) {
        it = entries_.emplace(std::string{url}, Entry{}).first;
    }
    Entry& entry = it->second;
    entry.last_used = frame_;
    if (entry.retry_at && std::chrono::steady_clock::now() >= *entry.retry_at) {
        entry.retry_at.reset();
        entry.stage = Stage::Wanted;
    }
    if (entry.stage != Stage::Ready) {
        return ImTextureID{};
    }
    // SDL_Renderer's ImGui backend takes the SDL_Texture* as the id.
    return static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(entry.texture.get()));
}

std::optional<CoverColors> CoverArt::colors(std::string_view url) {
    if (texture(url) == ImTextureID{}) {
        return std::nullopt;
    }
    return entries_.find(url)->second.colors;
}

bool CoverArt::failed(std::string_view url) const {
    const auto it = entries_.find(url);
    return it != entries_.end() && it->second.stage == Stage::Failed;
}

void CoverArt::update(SDL_Renderer& renderer) {
    take_fetched();
    decode(renderer);
    start_fetches();
    evict();
    find_next_retry();
    ++frame_;
}

void CoverArt::find_next_retry() {
    next_retry_.reset();
    for (const auto& [url, entry] : entries_) {
        // One that's off screen isn't asked for, so it's nothing to wake for.
        if (entry.retry_at && entry.last_used == frame_ &&
            (!next_retry_ || *entry.retry_at < *next_retry_)) {
            next_retry_ = entry.retry_at;
        }
    }
}

void CoverArt::take_fetched() {
    for (FetchedCover& done : fetcher_.take_finished()) {
        const auto it = entries_.find(done.url);
        if (it == entries_.end() || it->second.stage != Stage::Fetching) {
            continue;
        }
        Entry& entry = it->second;
        if (done.cover) {
            entry.fetched = std::move(*done.cover);
            entry.stage = Stage::Fetched;
        } else if (done.cover.error() == CoverRefusal::NoAnswer) {
            no_answer(entry);
        } else {
            entry.stage = Stage::Failed;
        }
    }
}

void CoverArt::no_answer(Entry& entry) const {
    ++entry.no_answers;
    if (entry.no_answers == 1) {
        entry.stage = Stage::Wanted;
        return;
    }
    entry.stage = Stage::Failed;
    const unsigned doublings = std::min(entry.no_answers - 2, 5U);
    entry.retry_at = std::chrono::steady_clock::now() + retry_after_ * (1U << doublings);
}

void CoverArt::decode(SDL_Renderer& renderer) {
    std::size_t decoded = 0;
    std::uint64_t pixels = 0;
    bool more = false;
    for (auto& [url, entry] : entries_) {
        if (entry.stage != Stage::Fetched) {
            continue;
        }
        if (decoded == kDecodesPerUpdate || pixels >= kPixelsPerUpdate) {
            more = true;
            break;
        }
        ++decoded;
        auto uploaded = upload_cover(renderer, entry.fetched);
        pixels += std::uint64_t{entry.fetched.info.width} * entry.fetched.info.height;
        entry.fetched = {};
        if (!uploaded) {
            entry.stage = Stage::Failed;
            continue;
        }
        entry.texture = std::move(uploaded->texture);
        entry.colors = uploaded->colors;
        entry.bytes = std::size_t{4} * static_cast<std::size_t>(entry.texture->w) *
                      static_cast<std::size_t>(entry.texture->h);
        texture_bytes_ += entry.bytes;
        entry.stage = Stage::Ready;
    }
    // Wake to display new textures or finish remaining decodes next frame.
    if ((decoded != 0 || more) && wake_) {
        wake_();
    }
}

void CoverArt::start_fetches() {
    for (auto it = entries_.begin(); it != entries_.end();) {
        Entry& entry = it->second;
        if (entry.stage != Stage::Wanted) {
            ++it;
            continue;
        }
        // Scrolled off-screen.
        if (entry.last_used != frame_) {
            it = entries_.erase(it);
            continue;
        }
        if (!fetcher_.has_room()) {
            ++it;
            continue;
        }
        entry.stage = fetcher_.fetch(it->first) ? Stage::Fetching : Stage::Failed;
        ++it;
    }
}

void CoverArt::evict() {
    while (texture_bytes_ > max_texture_bytes_ || entries_.size() > kMaxEntries) {
        auto oldest = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            const Entry& entry = it->second;
            const bool settled = entry.stage == Stage::Ready || entry.stage == Stage::Failed;
            if (settled && entry.last_used != frame_ &&
                (oldest == entries_.end() || entry.last_used < oldest->second.last_used)) {
                oldest = it;
            }
        }
        if (oldest == entries_.end()) {
            return;
        }
        texture_bytes_ -= oldest->second.bytes;
        entries_.erase(oldest);
    }
}

void draw_cover(ImDrawList& draw, ImVec2 corner, float side, std::size_t which, CoverArt* covers,
                std::string_view url_template, std::uint32_t original_width,
                std::optional<float> rounding) {
    const ImVec2 far{corner.x + side, corner.y + side};
    if (covers != nullptr && !url_template.empty() && ImGui::IsRectVisible(corner, far)) {
        const float pixels = side * ImGui::GetIO().DisplayFramebufferScale.x;
        if (const auto url = artwork_url(url_template, cover_pixels(pixels), original_width)) {
            if (const ImTextureID texture = covers->texture(*url); texture != ImTextureID{}) {
                draw.AddImageRounded(texture, corner, far, {0, 0}, {1, 1}, IM_COL32_WHITE,
                                     rounding.value_or(cover_rounding(side)));
                return;
            }
        }
    }
    draw_cover(draw, corner, side, which, rounding);
}

} // namespace am::client
