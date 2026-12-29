#pragma once

// On-demand cover fetching, decoding, and GPU texture caching (#320).
// Decoded on the window thread because WIC on Windows requires COM set up by
// SDL_Init(SDL_INIT_VIDEO), and textures belong to this thread.

#include "client/cover_colors.hpp"
#include "client/cover_fetcher.hpp"
#include "client/cover_image.hpp"

#include <SDL3/SDL_render.h>
#include <SDL3/SDL_surface.h>
#include <imgui.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace am::client {

struct TextureDeleter {
    void operator()(SDL_Texture* texture) const noexcept { SDL_DestroyTexture(texture); }
};
using TexturePtr = std::unique_ptr<SDL_Texture, TextureDeleter>;

struct SurfaceDeleter {
    void operator()(SDL_Surface* surface) const noexcept { SDL_DestroySurface(surface); }
};
using SurfacePtr = std::unique_ptr<SDL_Surface, SurfaceDeleter>;

// Decodes using the format named by the header (on Windows, WIC sniffs bytes, so
// cover_image.hpp validates first). Call on a COM-initialized thread on Windows.
[[nodiscard]] std::expected<SurfacePtr, CoverRefusal> decode_cover(const CoverBytes& cover);

inline constexpr int kMaxTextureSide = static_cast<int>(kCoverSizes.back());

// Crops to a centered square and caps at kMaxTextureSide; returns nullptr on SDL failure.
[[nodiscard]] SurfacePtr fit_cover(SurfacePtr picture);

struct UploadedCover {
    TexturePtr texture;
    CoverColors colors{};
};

[[nodiscard]] std::expected<UploadedCover, CoverRefusal> upload_cover(SDL_Renderer& renderer,
                                                                      const CoverBytes& cover);

class CoverArt {
  public:
    static constexpr std::size_t kMaxTextureBytes = std::size_t{64} * 1024 * 1024;
    static constexpr std::size_t kMaxEntries = 2048;
    // Cap per frame to avoid stalling on new pages.
    static constexpr std::size_t kDecodesPerUpdate = 4;
    // Also cap decoded pixels per frame (guards against large uploaded covers).
    static constexpr std::uint64_t kPixelsPerUpdate = std::uint64_t{2} * 1200 * 1200;

    // Initial backoff after a second failed fetch; doubles up to 32x.
    static constexpr std::chrono::milliseconds kRetryAfter{10'000};

    // wake is called from the HTTP thread or update().
    CoverArt(CoverFetcherOptions options, std::function<void()> wake,
             std::size_t max_texture_bytes = kMaxTextureBytes,
             std::chrono::milliseconds retry_after = kRetryAfter);

    // Returns 0 until ready; queues fetch if new. Call only during a frame.
    [[nodiscard]] ImTextureID texture(std::string_view url);

    // The colors for the window behind it, as texture(): none until the cover is ready.
    [[nodiscard]] std::optional<CoverColors> colors(std::string_view url);

    // Call after views draw and before render; never evicts textures used this frame.
    void update(SDL_Renderer& renderer);

    // Earliest retry time among covers drawn in the last update().
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> next_retry() const noexcept {
        return next_retry_;
    }

    [[nodiscard]] std::size_t texture_bytes() const noexcept { return texture_bytes_; }
    [[nodiscard]] std::size_t entries() const noexcept { return entries_.size(); }
    [[nodiscard]] bool failed(std::string_view url) const;

  private:
    enum class Stage : std::uint8_t { Wanted, Fetching, Fetched, Ready, Failed };
    struct Entry {
        Stage stage = Stage::Wanted;
        std::uint64_t last_used = 0; // the frame it was last asked for in
        CoverBytes fetched;          // while Fetched
        TexturePtr texture;          // while Ready
        CoverColors colors{};        // while Ready
        std::size_t bytes = 0;       // the texture's
        unsigned no_answers = 0;     // fetches in a row that got none
        // While Failed for want of an answer: when to ask again.
        std::optional<std::chrono::steady_clock::time_point> retry_at;
    };
    struct Hash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
    };

    void take_fetched();
    void no_answer(Entry& entry) const;
    void decode(SDL_Renderer& renderer);
    void start_fetches();
    void evict();
    void find_next_retry();

    std::function<void()> wake_;
    std::size_t max_texture_bytes_;
    std::chrono::milliseconds retry_after_;
    std::uint64_t frame_ = 1;
    std::size_t texture_bytes_ = 0;
    std::optional<std::chrono::steady_clock::time_point> next_retry_;
    std::unordered_map<std::string, Entry, Hash, std::equal_to<>> entries_;
    // Declared last, so its HTTP thread stops before the rest goes.
    CoverFetcher fetcher_;
};

// Draws the cached cover for url_template (falling back to the gradient stand-in).
void draw_cover(ImDrawList& draw, ImVec2 corner, float side, std::size_t which, CoverArt* covers,
                std::string_view url_template, std::uint32_t original_width = 0,
                std::optional<float> rounding = std::nullopt);

} // namespace am::client
