// Opening the window where it was (src/client/window_place.hpp, #610). The
// screens are made up, but for one test with a real, hidden window on SDL's
// dummy driver, which has one screen and can't maximize.

#include "client/window_place.hpp"

#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <tuple>

namespace {

using am::client::fit_to_screens;
using am::client::follow_window_place;
using am::client::restore_window_place;
using am::client::show_window_at;
using am::client::WindowPlace;

constexpr SDL_Rect kMain{0, 30, 1920, 1010};
constexpr SDL_Rect kLeft{-1280, 30, 1280, 994}; // a second one, left of it
constexpr std::array kBoth{kMain, kLeft};

struct SdlVideo {
    SdlVideo() {
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
        REQUIRE(SDL_Init(SDL_INIT_VIDEO));
    }
    SdlVideo(const SdlVideo&) = delete;
    SdlVideo& operator=(const SdlVideo&) = delete;
    ~SdlVideo() { SDL_Quit(); }
};

} // namespace

TEST_CASE("a window that fits on a screen opens right where it was", "[window_place]") {
    const WindowPlace on_main{.x = 200, .y = 120, .width = 1024, .height = 600};
    const WindowPlace on_left{.x = -1200, .y = 40, .width = 900, .height = 700, .maximized = true};
    CHECK(fit_to_screens(on_main, kBoth) == on_main);
    CHECK(fit_to_screens(on_left, kBoth) == on_left);
}

TEST_CASE("a window that's partly or wholly off the screens is brought back", "[window_place]") {
    // Its screen was unplugged: onto the main one.
    CHECK(fit_to_screens({.x = -1200, .y = 40, .width = 900, .height = 700},
                         std::span{kBoth}.first(1)) ==
          WindowPlace{.x = 0, .y = 40, .width = 900, .height = 700});
    CHECK(fit_to_screens({.x = 90'000, .y = -90'000, .width = 900, .height = 700}, kBoth) ==
          WindowPlace{.x = 1020, .y = 30, .width = 900, .height = 700});
    // Its title bar was above the top.
    CHECK(fit_to_screens({.x = 200, .y = -10, .width = 900, .height = 700}, kBoth) ==
          WindowPlace{.x = 200, .y = 30, .width = 900, .height = 700});
    // Across two: the one with most of it.
    CHECK(fit_to_screens({.x = -600, .y = 100, .width = 900, .height = 700}, kBoth) ==
          WindowPlace{.x = -900, .y = 100, .width = 900, .height = 700});
}

TEST_CASE("a window bigger than the screen shrinks to it", "[window_place]") {
    CHECK(fit_to_screens({.x = 100, .y = 100, .width = 3000, .height = 2000, .maximized = true},
                         kBoth) ==
          WindowPlace{.x = 0, .y = 30, .width = 1920, .height = 1010, .maximized = true});
}

TEST_CASE("without screens nothing is moved", "[window_place]") {
    CHECK_FALSE(fit_to_screens({.x = 1, .y = 1, .width = 900, .height = 700}, {}).has_value());
}

TEST_CASE("the size from before it was maximized is kept", "[window_place]") {
    std::optional<WindowPlace> place;
    follow_window_place(place, SDL_WINDOW_MAXIMIZED, kMain);
    CHECK_FALSE(place.has_value()); // never seen any other way

    follow_window_place(place, 0, {200, 120, 1024, 600});
    const WindowPlace normal{.x = 200, .y = 120, .width = 1024, .height = 600};
    CHECK(place == normal);

    follow_window_place(place, SDL_WINDOW_MAXIMIZED, kMain);
    WindowPlace maximized = normal;
    maximized.maximized = true;
    CHECK(place == maximized);
    // Windows puts a minimized window far off every screen.
    follow_window_place(place, SDL_WINDOW_MINIMIZED, {-32000, -32000, 160, 28});
    CHECK(place == maximized);
    follow_window_place(place, SDL_WINDOW_FULLSCREEN, {0, 0, 1920, 1080});
    CHECK(place == maximized);

    // Maximized and then sent to the screen on the left: that's where it opens.
    follow_window_place(place, SDL_WINDOW_MAXIMIZED, kLeft);
    CHECK(place ==
          WindowPlace{.x = -1152, .y = 227, .width = 1024, .height = 600, .maximized = true});

    follow_window_place(place, 0, {300, 120, 1024, 600});
    CHECK(place == WindowPlace{.x = 300, .y = 120, .width = 1024, .height = 600});
}

TEST_CASE("a real window opens at the size and place saved", "[window_place]") {
    const SdlVideo sdl;
    const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window{
        SDL_CreateWindow("test", 640, 400, SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE),
        &SDL_DestroyWindow};
    REQUIRE(window);
    std::optional<WindowPlace> place;

    const WindowPlace saved{.x = 40, .y = 60, .width = 700, .height = 500};
    CHECK(restore_window_place(window.get(), saved) == saved);
    follow_window_place(place, window.get());
    CHECK(place == saved);

    show_window_at(window.get(), place);
    CHECK((SDL_GetWindowFlags(window.get()) & SDL_WINDOW_HIDDEN) == 0);
    follow_window_place(place, window.get());
    CHECK(place == saved);

    // Bigger than the dummy screen, whatever size that is.
    SDL_Rect screen{};
    REQUIRE(SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &screen));
    std::ignore = restore_window_place(
        window.get(), {.x = 5000, .y = 5000, .width = 50'000, .height = 50'000, .maximized = true});
    follow_window_place(place, window.get());
    REQUIRE(place.has_value());
    CHECK(place->x == screen.x);
    CHECK(place->width == screen.w);
    CHECK(place->height <= screen.h);
}
