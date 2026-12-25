#pragma once

// The covers am-ui shows (#320): fetched off the window's thread
// (client/cover_fetcher.hpp), decoded with SDL_image on the window's thread,
// and kept as textures while they're used.
//
//   CoverArt covers{{}, wake};
//   // each frame, between ImGui::NewFrame() and ImGui::Render():
//   draw_cover(draw, corner, side, which, &covers, song.artwork.url_template, song.artwork.width);
//   covers.update(*renderer); // after the views drew
//
// A cover is asked for only when its square is on screen, so scrolling a long
// list fetches the rows shown and not the rest. Until its texture is ready,
// and for good if it can't be fetched or decoded, the gradient stand-in is
// drawn in its place. A fetch that got no answer is tried again, at once and
// then after longer and longer waits, while the cover is still drawn (#499).
// next_retry() says when, so a window that sleeps can wake for it (#544).
//
// Decoding happens here rather than on the HTTP thread because Windows'
// decoder (WIC, under SDL_image) needs COM, which SDL's video set up on this
// thread, and the textures have to be made on it anyway. It's a few covers a
// frame, or one big one, each at most kMaxCoverSide a side, with the size
// checked from the file's header before the decoder sees it
// (client/cover_image.hpp).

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

// Decodes a checked cover with the decoder for the format its header named
// (on Windows, WIC, which goes by the bytes instead). Fails with Undecodable
// when SDL_image says no, or when what it decoded isn't the size the header
// said. Any thread on Linux; on Windows, one with COM set up, as the window's
// is.
[[nodiscard]] std::expected<SurfacePtr, CoverRefusal> decode_cover(const CoverBytes& cover);

// The biggest side of a texture: the largest size covers are asked for at.
inline constexpr int kMaxTextureSide = static_cast<int>(kCoverSizes.back());

// `picture` as it's drawn, in a square: the middle of one that isn't square, and
// no bigger than kMaxTextureSide. A picture that's both already comes back as it
// is. nullptr when SDL can't.
[[nodiscard]] SurfacePtr fit_cover(SurfacePtr picture);

// decode_cover(), fit_cover(), then a texture on `renderer`.
[[nodiscard]] std::expected<TexturePtr, CoverRefusal> upload_cover(SDL_Renderer& renderer,
                                                                   const CoverBytes& cover);

class CoverArt {
  public:
    // Textures are 4 bytes a pixel: 64 MB holds a hundred 320 px headers,
    // or seventeen hundred 96 px rows.
    static constexpr std::size_t kMaxTextureBytes = std::size_t{64} * 1024 * 1024;
    // Covers remembered, textures and failures together.
    static constexpr std::size_t kMaxEntries = 2048;
    // Decoded a frame, so a page of new covers doesn't stall one frame.
    static constexpr std::size_t kDecodesPerUpdate = 4;
    // No more are decoded in a frame once this many pixels have been. Covers at
    // the sizes asked for never get there; a picture someone uploaded can alone.
    static constexpr std::uint64_t kPixelsPerUpdate = std::uint64_t{2} * 1200 * 1200;

    // How long after a second fetch without an answer the third comes. It doubles
    // each time after that, up to 32 times this.
    static constexpr std::chrono::milliseconds kRetryAfter{10'000};

    // `wake` is called on the HTTP thread when a fetch finished, and from
    // update() when there's more to show, so the window draws another frame.
    // `max_texture_bytes` and `retry_after` are for the tests, which fill the one
    // with a few and don't wait long for the other.
    CoverArt(CoverFetcherOptions options, std::function<void()> wake,
             std::size_t max_texture_bytes = kMaxTextureBytes,
             std::chrono::milliseconds retry_after = kRetryAfter);

    // The texture for `url` (already filled in, see artwork_url()), or 0
    // when it isn't ready. Asks for it if it's new. Only during a frame.
    [[nodiscard]] ImTextureID texture(std::string_view url);

    // After the views drew, before the frame is rendered: turns what was
    // fetched into textures (up to kDecodesPerUpdate), starts fetching what
    // was asked for this frame, and lets go of the covers used longest ago
    // once past max_texture_bytes or kMaxEntries. A texture drawn this frame
    // is never let go of here.
    void update(SDL_Renderer& renderer);

    // When the first of the covers drawn in the last frame is due to be fetched
    // again; none when none of them waits for that. Another frame has to be drawn
    // then, as texture() is what asks. As of the last update().
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> next_retry() const noexcept {
        return next_retry_;
    }

    // For the tests.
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

// A cover, `side` pixels square with its corner at `corner`: the picture at
// `url_template` (Apple's, with {w} and {h} in it, or already filled in) when
// `covers` has it, else the gradient stand-in for `which`. With no `covers`,
// always the stand-in.
void draw_cover(ImDrawList& draw, ImVec2 corner, float side, std::size_t which, CoverArt* covers,
                std::string_view url_template, std::uint32_t original_width = 0);

} // namespace am::client
