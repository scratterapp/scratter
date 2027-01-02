// Cover-art texture decoding (SDL software renderer) and local HTTP fetch tests (#320).

#include "client/theme.hpp"
#include "client/views/backdrop.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/imgui_flags.hpp"

#include "http_test_server.hpp"

#include <SDL3/SDL_init.h>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_surface.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::client::CoverArt;
using am::client::CoverBytes;
using am::client::CoverFetcherOptions;
using am::client::CoverRefusal;
using am::client::fit_cover;
using am::client::kMaxTextureSide;
using am::client::SurfacePtr;
using am::client::upload_cover;
using am::test::Answer;
using am::test::TestServer;

// ThreadSanitizer aborts on every longjmp() with glibc 2.44 or newer. Clang 24
// fixes that (llvm/llvm-project#216558); no GCC release does yet (#452).
#if AM_WITH_TSAN && defined(__GLIBC__) && (!defined(__clang__) || __clang_major__ < 24)
constexpr bool kLongjmpAborts = __GLIBC__ > 2 || __GLIBC_MINOR__ >= 44;
#else
constexpr bool kLongjmpAborts = false;
#endif

std::string read_cover(std::string_view name) {
    const std::string path = std::string(AM_COVER_SAMPLES) + "/" + std::string(name);
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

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
    return url.starts_with("http://127.0.0.1:") || am::client::may_fetch_cover(url);
}

const CoverFetcherOptions kLocal{.max_in_flight = 4, .allowed = &local_or_apple};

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

TEST_CASE("JPEGs and PNGs decode to square textures", "[cover]") {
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
        REQUIRE(SDL_GetTextureSize(texture->texture.get(), &width, &height));
        const auto side = static_cast<float>(std::min(cover.info.width, cover.info.height));
        CHECK(width == side);
        CHECK(height == side);
        // A JPEG has no alpha, so SDL would leave blending off, and the soft
        // edge ImGui draws around a rounded corner would come out solid.
        SDL_BlendMode blend = SDL_BLENDMODE_NONE;
        REQUIRE(SDL_GetTextureBlendMode(texture->texture.get(), &blend));
        CHECK(blend == SDL_BLENDMODE_BLEND);
    }
}

TEST_CASE("a cover that isn't square keeps its middle, and a big one is shrunk", "[cover]") {
    struct Size {
        int width;
        int height;
        int side;
    };
    for (const Size size : {Size{300, 200, 200}, Size{1904, 3374, kMaxTextureSide},
                            Size{641, 641, kMaxTextureSide}, Size{4096, 90, 90}}) {
        INFO(size.width << " x " << size.height);
        SurfacePtr picture{SDL_CreateSurface(size.width, size.height, SDL_PIXELFORMAT_RGB24)};
        REQUIRE(picture);
        const int middle = std::min(size.width, size.height);
        const SDL_Rect square{.x = (size.width - middle) / 2,
                              .y = (size.height - middle) / 2,
                              .w = middle,
                              .h = middle};
        REQUIRE(SDL_FillSurfaceRect(picture.get(), nullptr,
                                    SDL_MapSurfaceRGB(picture.get(), 255, 0, 0)));
        REQUIRE(SDL_FillSurfaceRect(picture.get(), &square,
                                    SDL_MapSurfaceRGB(picture.get(), 0, 255, 0)));
        const SurfacePtr fitted = fit_cover(std::move(picture));
        REQUIRE(fitted);
        CHECK(fitted->w == size.side);
        CHECK(fitted->h == size.side);
        for (const int x : {0, size.side / 2, size.side - 1}) {
            for (const int y : {0, size.side / 2, size.side - 1}) {
                std::uint8_t r = 0;
                std::uint8_t g = 0;
                std::uint8_t b = 0;
                std::uint8_t a = 0;
                REQUIRE(SDL_ReadSurfacePixel(fitted.get(), x, y, &r, &g, &b, &a));
                CHECK(r == 0);
                CHECK(g == 255);
                CHECK(a == 255);
            }
        }
    }
}

TEST_CASE("shrinking a cover keeps its see-through parts", "[cover]") {
    SurfacePtr picture{SDL_CreateSurface(1300, 1300, SDL_PIXELFORMAT_RGBA32)};
    REQUIRE(picture);
    REQUIRE(SDL_FillSurfaceRect(picture.get(), nullptr,
                                SDL_MapSurfaceRGBA(picture.get(), 200, 100, 50, 128)));
    const SurfacePtr fitted = fit_cover(std::move(picture));
    REQUIRE(fitted);
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 0;
    REQUIRE(SDL_ReadSurfacePixel(fitted.get(), 320, 320, &r, &g, &b, &a));
    CHECK(r == 200);
    CHECK(g == 100);
    CHECK(b == 50);
    CHECK(a == 128);
}

TEST_CASE("a picture that isn't what its header says isn't shown", "[cover]") {
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);

    const std::string jpeg = read_cover("baseline_4x3.jpg");
    CoverBytes lying = checked(jpeg);
    lying.info.width = 8;
    CHECK(upload_cover(*soft.renderer, lying).error() == CoverRefusal::Undecodable);
}

TEST_CASE("a broken PNG isn't shown", "[cover]") {
    if (kLongjmpAborts) {
        WARN("AM_TEST_SKIPPED: longjmp() aborts with this ThreadSanitizer, and libpng uses it");
        return;
    }
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);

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
    CHECK(covers.texture_bytes() == std::size_t{4} * 3 * 3);
    CHECK(covers.failed(missing));
    const int requests = server.requests();
    frames_until(covers, *soft.renderer, {missing}, [] { return false; }, 20);
    CHECK(server.requests() == requests);
}

TEST_CASE("a cover that got no answer is fetched again (#499)", "[cover]") {
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);
    TestServer server;
    REQUIRE(server.ok());
    const std::string cover = server.url("/a.jpg");
    const Answer good{.body = read_cover("baseline_4x3.jpg")};
    const Answer none = GENERATE(Answer{.hang_up = true}, Answer{.status = 503});
    server.answer("/a.jpg", none);

    SECTION("at once, then not until the wait is over") {
        CoverArt covers{kLocal, {}, CoverArt::kMaxTextureBytes, 1h};
        frames_until(covers, *soft.renderer, {cover}, [&] { return covers.failed(cover); });
        REQUIRE(covers.failed(cover));
        CHECK(server.requests() == 2);
        frames_until(covers, *soft.renderer, {cover}, [] { return false; }, 20);
        CHECK(server.requests() == 2);
        // Keeps retry timer set so an idle window wakes up (#544).
        const auto retry = covers.next_retry();
        CHECK(retry.has_value());
        if (retry) {
            CHECK(*retry > std::chrono::steady_clock::now() + 50min);
            CHECK(*retry <= std::chrono::steady_clock::now() + 1h);
        }
        frames_until(covers, *soft.renderer, {}, [] { return false; }, 1);
        CHECK_FALSE(covers.next_retry().has_value());
    }
    SECTION("and shown once it comes") {
        CoverArt covers{kLocal, {}, CoverArt::kMaxTextureBytes, 20ms};
        frames_until(covers, *soft.renderer, {cover}, [&] { return server.requests() >= 4; });
        CHECK(server.requests() >= 4);
        server.answer("/a.jpg", good);
        frames_until(covers, *soft.renderer, {cover},
                     [&] { return covers.texture(cover) != ImTextureID{}; });
        CHECK(covers.texture(cover) != ImTextureID{});
        CHECK_FALSE(covers.failed(cover));
        CHECK_FALSE(covers.next_retry().has_value());
    }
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
    covers.update(*soft.renderer);
    covers.update(*soft.renderer);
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
    CoverArt covers{kLocal, {}, std::size_t{4} * 12};

    frames_until(covers, *soft.renderer, {old_url},
                 [&] { return covers.texture(old_url) != ImTextureID{}; });
    REQUIRE(covers.texture_bytes() == std::size_t{4} * 9);
    covers.update(*soft.renderer);

    frames_until(covers, *soft.renderer, {new_url},
                 [&] { return covers.texture(new_url) != ImTextureID{}; });
    CHECK(covers.texture(new_url) != ImTextureID{});
    CHECK(covers.texture_bytes() == std::size_t{4} * 4);
    CHECK(covers.entries() == 1);

    // Both in one frame: over the cap, but neither may go while it's drawn.
    frames_until(covers, *soft.renderer, {old_url, new_url}, [&] {
        return covers.texture(old_url) != ImTextureID{} && covers.texture(new_url) != ImTextureID{};
    });
    CHECK(covers.texture_bytes() == std::size_t{4} * 13);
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

    am::client::draw_cover(draw, {1000.0f, 1000.0f}, 64.0f, 0, &covers, kTemplate);
    CHECK(covers.entries() == 0);

    am::client::draw_cover(draw, {10.0f, 10.0f}, 64.0f, 0, &covers, "");
    am::client::draw_cover(draw, {10.0f, 10.0f}, 64.0f, 0, nullptr, kTemplate);
    CHECK(covers.entries() == 0);

    const int before = draw.VtxBuffer.Size;
    am::client::draw_cover(draw, {10.0f, 10.0f}, 64.0f, 0, &covers, kTemplate);
    am::client::draw_cover(draw, {80.0f, 10.0f}, 64.0f, 1, &covers, kTemplate);
    CHECK(covers.entries() == 1);
    CHECK(draw.VtxBuffer.Size > before);

    ImGui::End();
    ImGui::EndFrame();
}

TEST_CASE("a cover's colors come with its texture, and no sooner (#839)", "[cover]") {
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/a.jpg", Answer{.body = read_cover("baseline_4x3.jpg")});
    CoverArt covers{kLocal, {}};
    const std::string url = server.url("/a.jpg");
    CHECK_FALSE(covers.colors(url).has_value()); // and that asks for it
    frames_until(covers, *soft.renderer, {}, [&] { return covers.colors(url).has_value(); });
    CHECK(covers.colors(url).has_value());
    CHECK(server.requests() == 1);
}

TEST_CASE(
    "the backdrop fades to the next cover's colors, and keeps the last ones until then (#839)",
    "[cover]") {
    const Headless imgui{{640.0f, 400.0f}};
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/a.jpg", Answer{.body = read_cover("baseline_4x3.jpg")});
    server.answer("/b.png", Answer{.body = read_cover("rgb_3x4.png")});
    server.answer("/missing.jpg", Answer{.status = 404, .body = ""});
    CoverArt covers{kLocal, {}};
    am::client::Backdrop backdrop{covers};
    int drawn = 0; // quads, over each other
    const auto frame = [&](const std::string& url, float seconds = 0.01f) {
        ImGui::GetIO().DeltaTime = seconds;
        ImGui::NewFrame();
        backdrop.draw(*soft.renderer, url);
        drawn = ImGui::GetBackgroundDrawList()->VtxBuffer.Size / 4;
        covers.update(*soft.renderer);
        ImGui::Render();
    };
    const auto frames = [&](const std::string& url, const auto& done) {
        for (int i = 0; i < 1000 && !done(); ++i) {
            frame(url, 0.001f);
            std::this_thread::sleep_for(2ms);
        }
    };

    // Plain dark at once: there's nothing to fade from.
    frame("");
    CHECK(drawn == 1);
    CHECK_FALSE(backdrop.fading());
    CHECK_FALSE(backdrop.colors().has_value());

    const std::string first = server.url("/a.jpg");
    frames(first, [&] { return backdrop.colors().has_value(); });
    REQUIRE(backdrop.colors().has_value());
    const auto colors = backdrop.colors();
    CHECK(backdrop.fading());
    frame(first, 0.3f);
    CHECK(drawn == 2);
    frame(first, 2.0f);
    CHECK_FALSE(backdrop.fading());
    CHECK(drawn == 1);

    // Not dark in between.
    const std::string second = server.url("/b.png");
    frame(second);
    CHECK(backdrop.colors() == colors);
    CHECK_FALSE(backdrop.fading());
    frames(second, [&] { return backdrop.colors() != colors; });
    CHECK(backdrop.colors().has_value());
    CHECK(backdrop.colors() != colors);
    CHECK(backdrop.fading());
    // The first again, before the fade is over.
    frame(first, 0.3f);
    CHECK(backdrop.colors() == colors);
    frame(first, 0.3f);
    CHECK(drawn == 3);
    frame(first, 2.0f);
    CHECK(drawn == 1);

    // A cover that can't be had, and then no song.
    const std::string missing = server.url("/missing.jpg");
    frames(missing, [&] { return covers.failed(missing) && !backdrop.colors(); });
    CHECK_FALSE(backdrop.colors().has_value());
    frame("", 2.0f);
    CHECK(drawn == 1);
    CHECK_FALSE(backdrop.fading());
}

TEST_CASE("the backdrop's top edge has one color, which fades with the cover's (#920)", "[cover]") {
    const Headless imgui{{640.0f, 400.0f}};
    SoftwareRenderer soft;
    REQUIRE(soft.renderer);
    TestServer server;
    REQUIRE(server.ok());
    server.answer("/a.jpg", Answer{.body = read_cover("baseline_4x3.jpg")});
    CoverArt covers{kLocal, {}};
    am::client::Backdrop backdrop{covers};
    std::vector<ImDrawVert> eased;
    const auto frame = [&](const std::string& url, float seconds) {
        ImGui::GetIO().DeltaTime = seconds;
        ImGui::NewFrame();
        backdrop.draw(*soft.renderer, url);
        const ImVector<ImDrawVert>& drawn = ImGui::GetBackgroundDrawList()->VtxBuffer;
        const int before = drawn.Size;
        backdrop.ease_from_top();
        eased.assign(drawn.begin() + before, drawn.end());
        covers.update(*soft.renderer);
        ImGui::Render();
    };
    const auto apart = [](const ImVec4& a, const ImVec4& b) {
        return std::abs(a.x - b.x) + std::abs(a.y - b.y) + std::abs(a.z - b.z);
    };

    frame("", 0.01f);
    const ImVec4 dark = backdrop.top_color();
    CHECK(apart(dark, am::client::palette::kBackground) < 1e-5f);

    const std::string url = server.url("/a.jpg");
    for (int i = 0; i < 1000 && !backdrop.colors(); ++i) {
        frame(url, 0.001f);
        std::this_thread::sleep_for(2ms);
    }
    REQUIRE(backdrop.colors().has_value());
    frame(url, static_cast<float>(am::client::Backdrop::kFadeSeconds) / 2.0f);
    REQUIRE(backdrop.fading());
    const ImVec4 halfway = backdrop.top_color();
    frame(url, 2.0f);
    REQUIRE_FALSE(backdrop.fading());
    const ImVec4 top = backdrop.top_color();
    REQUIRE(apart(top, dark) > 0.05f);
    CHECK(apart(halfway, dark) > 0.25f * apart(top, dark));
    CHECK(apart(halfway, top) > 0.25f * apart(top, dark));

    // All of that color at the top, across the whole window, and none of it at the bottom.
    const ImU32 solid = ImGui::ColorConvertFloat4ToU32(top);
    REQUIRE_FALSE(eased.empty());
    const auto [highest, lowest] =
        std::ranges::minmax_element(eased, {}, [](const ImDrawVert& v) { return v.pos.y; });
    CHECK(highest->pos.y == 0.0f);
    CHECK(lowest->pos.y <= 200.0f);
    float right = 0.0f;
    for (const ImDrawVert& vertex : eased) {
        right = std::max(right, vertex.pos.x);
        if (vertex.pos.y == highest->pos.y) {
            CHECK(vertex.col == solid);
        }
        if (vertex.pos.y == lowest->pos.y) {
            CHECK((vertex.col & IM_COL32_A_MASK) == 0);
        }
    }
    CHECK(right == 640.0f);
}
