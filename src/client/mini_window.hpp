#pragma once

// The mini player's window (#672): the same window, made small and kept on top,
// and the way back to where the big one was. What it draws is
// views/mini_view.hpp.
//
// A system may refuse any of it (Wayland places windows itself and keeps none on
// top), which only leaves the window where or how the system wants it.

#include "client/window_place.hpp"
#include "client/window_settings.hpp"

#include <SDL3/SDL.h>

#include <optional>
#include <span>

namespace am::client {

// Sizes of a window's inside at a display scale of 1.
struct WindowSize {
    int width = 0;
    int height = 0;

    friend bool operator==(const WindowSize&, const WindowSize&) = default;
};

inline constexpr WindowSize kDefaultWindowSize{.width = 1024, .height = 600};
inline constexpr WindowSize kSmallestWindowSize{.width = 640, .height = 400};
inline constexpr WindowSize kDefaultMiniSize{.width = 400, .height = 160};
inline constexpr WindowSize kSmallestMiniSize{.width = 320, .height = 140};

[[nodiscard]] constexpr WindowSize scaled(WindowSize size, float scale) {
    return {.width = static_cast<int>(static_cast<float>(size.width) * scale),
            .height = static_cast<int>(static_cast<float>(size.height) * scale)};
}

// Where the mini player opens: where it was, or else in the top right corner of
// the big window, which is at `big` now.
[[nodiscard]] constexpr WindowPlace mini_start_place(const std::optional<WindowPlace>& saved,
                                                     const SDL_Rect& big, float scale) {
    if (saved) {
        WindowPlace place = *saved;
        place.maximized = false;
        return place;
    }
    const WindowSize size = scaled(kDefaultMiniSize, scale);
    return {
        .x = big.x + big.w - size.width, .y = big.y, .width = size.width, .height = size.height};
}

// Where the big window goes back to: exactly `saved`, even hanging off an edge as
// the user may have had it, unless its screen is gone.
[[nodiscard]] inline WindowPlace way_back(const WindowPlace& saved,
                                          std::span<const SDL_Rect> screens) {
    const SDL_Rect wanted{saved.x, saved.y, saved.width, saved.height};
    for (const SDL_Rect& screen : screens) {
        if (SDL_HasRectIntersection(&wanted, &screen)) {
            return saved;
        }
    }
    return fit_to_screens(saved, screens).value_or(saved);
}

// Turns the window into the mini player and back. The big window's place is the
// caller's, the one follow_window_place() keeps: it's left alone while the
// window is mini, so it's what gets saved even when the app is closed then.
class MiniWindow {
  public:
    MiniWindow(std::optional<WindowPlace> saved, float scale) : mini_(saved), scale_(scale) {}

    [[nodiscard]] bool on() const { return on_; }
    // Where the mini player is, or was last. None before it's first opened.
    [[nodiscard]] const std::optional<WindowPlace>& place() const { return mini_; }

    void toggle(SDL_Window* window, std::optional<WindowPlace>& big) {
        if (on_) {
            leave(window, big);
        } else {
            enter(window, big);
        }
    }

    // Call where follow_window_place() was: it follows whichever window this is.
    void follow(SDL_Window* window, std::optional<WindowPlace>& big) {
        if (on_) {
            follow_mini(window);
        } else {
            follow_window_place(big, window);
        }
    }

  private:
    void follow_mini(SDL_Window* window) {
        follow_window_place(mini_, window);
        if (mini_) {
            mini_->maximized = false;
        }
    }

    // Out of full screen and maximized, where a size and a place can be set.
    static void make_normal(SDL_Window* window) {
        if ((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0) {
            SDL_SetWindowFullscreen(window, false);
            SDL_SyncWindow(window);
        }
        if ((SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0) {
            SDL_RestoreWindow(window);
            SDL_SyncWindow(window);
        }
    }

    void enter(SDL_Window* window, std::optional<WindowPlace>& big) {
        follow_window_place(big, window);
        const SDL_WindowFlags was = SDL_GetWindowFlags(window);
        fullscreen_ = (was & SDL_WINDOW_FULLSCREEN) != 0;
        maximized_ = (was & SDL_WINDOW_MAXIMIZED) != 0 || (big && big->maximized);
        SDL_Rect now{};
        SDL_GetWindowPosition(window, &now.x, &now.y);
        SDL_GetWindowSize(window, &now.w, &now.h);
        make_normal(window);
        on_ = true;

        const WindowSize smallest = scaled(kSmallestMiniSize, scale_);
        SDL_SetWindowMinimumSize(window, smallest.width, smallest.height);
        const WindowPlace wanted = mini_start_place(mini_, now, scale_);
        mini_ = fitted_place(window, wanted).value_or(wanted);
        SDL_SetWindowSize(window, mini_->width, mini_->height);
        SDL_SetWindowPosition(window, mini_->x, mini_->y);
        SDL_SetWindowAlwaysOnTop(window, true);
        SDL_SyncWindow(window);
    }

    void leave(SDL_Window* window, const std::optional<WindowPlace>& big) {
        follow_mini(window);
        SDL_SetWindowAlwaysOnTop(window, false);
        make_normal(window);
        on_ = false;

        const WindowSize smallest = scaled(kSmallestWindowSize, scale_);
        SDL_SetWindowMinimumSize(window, smallest.width, smallest.height);
        if (big) {
            const WindowPlace back = way_back(*big, usable_screens(window));
            SDL_SetWindowSize(window, back.width, back.height);
            SDL_SetWindowPosition(window, back.x, back.y);
        } else {
            const WindowSize size = scaled(kDefaultWindowSize, scale_);
            SDL_SetWindowSize(window, size.width, size.height);
        }
        if (maximized_) {
            SDL_MaximizeWindow(window);
        }
        if (fullscreen_) {
            SDL_SetWindowFullscreen(window, true);
        }
        // Or the next follow() could still see the mini player's size.
        SDL_SyncWindow(window);
    }

    std::optional<WindowPlace> mini_;
    float scale_;
    bool on_ = false;
    bool maximized_ = false; // how the big window was, to be again
    bool fullscreen_ = false;
};

} // namespace am::client
