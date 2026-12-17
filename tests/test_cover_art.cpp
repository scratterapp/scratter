// am-ui's covers as textures (src/client/views/cover_art.hpp, #320): decoded
// with SDL_image onto SDL's software renderer, so no window or GPU is needed,
// and fetched from the local HTTP server in http_test_server.hpp.

#include "client/views/cover_art.hpp"
#include "client/views/imgui_flags.hpp"

#include "http_test_server.hpp"

#include <SDL3/SDL_init.h>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_surface.h>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::client::CoverArt;
using am::client::CoverBytes;
using am::client::CoverFetcherOptions;
using am::client::CoverRefusal;
using am::client::upload_cover;
using am::test::Answer;
using am::test::TestServer;

std::string read_cover(std::string_view name) {
    const std::string path = std::string(AM_COVER_SAMPLES) + "/" + std::string(name);
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// The bytes, checked the way the fetcher checks them.
CoverBytes checked(std::string_view text) {
    const auto bytes = std::as_bytes(std::span(text));
    const auto info = am::client::check_cover_bytes(bytes);
    REQUIRE(info);
    return {*info, {bytes.begin(), bytes.end()}};
}

// On Windows SDL_image decodes with WIC, which needs COM and never sets it up.
// In am-ui SDL_Init(SDL_INIT_VIDEO) does that, so the tests do the same, once.
// With no display (a headless Linux runner) it fails, which is fine: nothing
// here needs video.
[[maybe_unused]] const bool kSdlVideo = SDL_Init(SDL_INIT_VIDEO);

// An ImGui context for one test, at a window size of `size`, drawing nothing
// (the same as test_library_view.cpp's).
class Headless {
  public:
    explicit Headless(ImVec2 size) {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = size;
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        io.Fonts->AddFontDefault();
    }
    Headless(const Headless&) = delete;
    Headless& operator=(const Headless&) = delete;
    ~Headless() { ImGui::DestroyContext(); }
};

// SDL's software renderer, drawing into a surface in memory.
struct SoftwareRenderer {
    struct SurfaceDeleter {
        void operator()(SDL_Surface* s) const noexcept { SDL_DestroySurface(s); }
    };
    struct RendererDeleter {
        void operator()(SDL_Renderer* r) const noexcept { SDL_DestroyRenderer(r); }
    };
    std::unique_ptr<SDL_Surface, SurfaceDeleter> surface{
        SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32)};
    std::unique_ptr<SDL_Renderer, RendererDeleter> renderer{
        surface ? SDL_CreateSoftwareRenderer(surface.get()) : nullptr};
};

bool local_or_apple(std::string_view url) {
    return url.starts_with("http://127.0.0.1:") || am::common::is_cover_art_url(url);
}

const CoverFetcherOptions kLocal{.max_in_flight = 4, .allowed = &local_or_apple};

// Draws frames, asking for `urls` in each, until `done`, 10 s or `frames`.
void frames_until(CoverArt& covers, SDL_Renderer& renderer, const std::vector<std::string>& urls,
                  const std::function<bool()>& done, int frames = 1'000'000) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (int frame = 0; frame < frames && !done() && std::chrono::steady_clock::now() < deadline;
         ++frame) {
        for (const std::string& url : urls) {
            (void)covers.texture(url);
        }
        covers.update(renderer);
        std::this_thread::sleep_for(5ms);
    }
}

} // namespace

TEST_CASE("JPEGs and PNGs decode to textures of the size their headers say", "[cover]") {
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);
    for (const char* name : {"baseline_4x3.jpg", "progressive_5x2.jpg", "rgb_3x4.png"}) {
        INFO(name);
        const std::string file = read_cover(name);
        const CoverBytes cover = checked(file);
        const auto texture = upload_cover(*soft.renderer, cover);
        REQUIRE(texture);
        float width = 0;
        float height = 0;
        REQUIRE(SDL_GetTextureSize(texture->get(), &width, &height));
        CHECK(width == static_cast<float>(cover.info.width));
        CHECK(height == static_cast<float>(cover.info.height));
        // A JPEG has no alpha, so SDL would leave blending off, and the soft
        // edge ImGui draws around a rounded corner would come out solid.
        SDL_BlendMode blend = SDL_BLENDMODE_NONE;
        REQUIRE(SDL_GetTextureBlendMode(texture->get(), &blend));
        CHECK(blend == SDL_BLENDMODE_BLEND);
    }
}

TEST_CASE("a picture that isn't what its header says isn't shown", "[cover]") {
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);

    // A header that lies about the size the decoder finds.
    const std::string jpeg = read_cover("baseline_4x3.jpg");
    CoverBytes lying = checked(jpeg);
    lying.info.width = 8;
    CHECK(upload_cover(*soft.renderer, lying).error() == CoverRefusal::Undecodable);

    // A PNG header followed by nothing a decoder can use.
    std::string png = read_cover("rgb_3x4.png").substr(0, 33);
    png.append(64, '\0');
    CHECK(upload_cover(*soft.renderer, checked(png)).error() == CoverRefusal::Undecodable);
}

TEST_CASE("a cover asked for in a frame is fetched, decoded and then drawn", "[cover]") {
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/a.jpg", Answer{.body = read_cover("baseline_4x3.jpg")});
    server.answer("/missing.jpg", Answer{.status = 404, .body = ""});
    CoverArt covers{kLocal, {}};
    const std::string good = server.url("/a.jpg");
    const std::string missing = server.url("/missing.jpg");

    CHECK(covers.texture(good) == ImTextureID{});
    frames_until(covers, *soft.renderer, {good, missing},
                 [&] { return covers.texture(good) != ImTextureID{} && covers.failed(missing); });
    CHECK(covers.texture(good) != ImTextureID{});
    CHECK(covers.texture_bytes() == std::size_t{4} * 4 * 3);
    CHECK(covers.failed(missing));
    // Failed once, it isn't fetched again.
    const int requests = server.requests();
    frames_until(covers, *soft.renderer, {missing}, [] { return false; }, 20);
    CHECK(server.requests() == requests);
}

TEST_CASE("a cover scrolled away before its fetch started isn't fetched", "[cover]") {
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);
    TestServer server;
    REQUIRE(server.ok());
    for (const char* path : {"/1", "/2", "/3"}) {
        server.answer(path, Answer{.body = read_cover("rgb_3x4.png"), .delay = 300ms});
    }
    CoverArt covers{{.max_in_flight = 1, .allowed = &local_or_apple}, {}};
    (void)covers.texture(server.url("/1"));
    (void)covers.texture(server.url("/2"));
    (void)covers.texture(server.url("/3"));
    covers.update(*soft.renderer); // one fetch starts; the other two wait
    covers.update(*soft.renderer); // a frame without them: they're dropped
    CHECK(covers.entries() == 1);
    REQUIRE(server.wait_for_requests(1, 5s));
    std::this_thread::sleep_for(600ms);
    CHECK(server.requests() == 1);
}

TEST_CASE("past the memory cap, the covers used longest ago go first", "[cover]") {
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/old.png", Answer{.body = read_cover("rgb_3x4.png")});
    server.answer("/new.jpg", Answer{.body = read_cover("progressive_5x2.jpg")});
    const std::string old_url = server.url("/old.png");
    const std::string new_url = server.url("/new.jpg");
    // Room for the 3x4 or the 5x2, not both.
    CoverArt covers{kLocal, {}, std::size_t{4} * 12};

    frames_until(covers, *soft.renderer, {old_url},
                 [&] { return covers.texture(old_url) != ImTextureID{}; });
    REQUIRE(covers.texture_bytes() == std::size_t{4} * 12);
    covers.update(*soft.renderer);

    frames_until(covers, *soft.renderer, {new_url},
                 [&] { return covers.texture(new_url) != ImTextureID{}; });
    CHECK(covers.texture(new_url) != ImTextureID{});
    CHECK(covers.texture_bytes() == std::size_t{4} * 10);
    CHECK(covers.entries() == 1);

    // Both in one frame: over the cap, but neither may go while it's drawn.
    frames_until(covers, *soft.renderer, {old_url, new_url}, [&] {
        return covers.texture(old_url) != ImTextureID{} && covers.texture(new_url) != ImTextureID{};
    });
    CHECK(covers.texture_bytes() == std::size_t{4} * 22);
}

// What the views call. Nothing here runs update(), so nothing is fetched.
TEST_CASE("a cover is asked for only while its square is on screen", "[cover]") {
    const Headless imgui{{400.0f, 400.0f}};
    CoverArt covers{{}, {}};
    constexpr std::string_view kTemplate =
        "https://is1-ssl.mzstatic.com/image/thumb/Music/a/b.jpg/{w}x{h}bb.jpg";
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize({400.0f, 400.0f});
    ImGui::Begin("covers");
    ImDrawList& draw = *ImGui::GetWindowDrawList();

    // Off screen: nothing asked for.
    am::client::draw_cover(draw, {1000.0f, 1000.0f}, 64.0f, 0, &covers, kTemplate);
    CHECK(covers.entries() == 0);

    // No link, or no CoverArt: the stand-in, and nothing asked for.
    am::client::draw_cover(draw, {10.0f, 10.0f}, 64.0f, 0, &covers, "");
    am::client::draw_cover(draw, {10.0f, 10.0f}, 64.0f, 0, nullptr, kTemplate);
    CHECK(covers.entries() == 0);

    // On screen it's asked for once however often it's drawn, and the
    // stand-in is drawn until it's there.
    const int before = draw.VtxBuffer.Size;
    am::client::draw_cover(draw, {10.0f, 10.0f}, 64.0f, 0, &covers, kTemplate);
    am::client::draw_cover(draw, {80.0f, 10.0f}, 64.0f, 1, &covers, kTemplate);
    CHECK(covers.entries() == 1);
    CHECK(draw.VtxBuffer.Size > before);

    ImGui::End();
    ImGui::EndFrame();
}
