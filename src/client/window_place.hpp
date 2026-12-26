#pragma once

// Opens the window where it was last time (#610), and follows where the user
// puts it. What's saved is in window_settings.hpp.
//
// Wayland doesn't let a program know or pick its window's position, so there
// only the size and being maximized come back.

#include "client/window_settings.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace am::client {

// `saved`, moved and shrunk until it's all on one of `screens`: the one it covers
// most of, or the first when it's on none (the screen it was on is gone). A
// screen here is the part a window's inside can use. Nothing without screens.
[[nodiscard]] inline std::optional<WindowPlace> fit_to_screens(const WindowPlace& saved,
                                                               std::span<const SDL_Rect> screens) {
    const SDL_Rect wanted{saved.x, saved.y, saved.width, saved.height};
    const SDL_Rect* best = nullptr;
    std::int64_t most = -1;
    for (const SDL_Rect& screen : screens) {
        SDL_Rect shared{};
        const std::int64_t area = SDL_GetRectIntersection(&wanted, &screen, &shared)
                                      ? std::int64_t{shared.w} * shared.h
                                      : 0;
        if (area > most) {
            most = area;
            best = &screen;
        }
    }
    if (best == nullptr) {
        return std::nullopt;
    }
    WindowPlace place = saved;
    place.width = std::min(saved.width, best->w);
    place.height = std::min(saved.height, best->h);
    place.x = std::clamp(saved.x, best->x, best->x + best->w - place.width);
    place.y = std::clamp(saved.y, best->y, best->y + best->h - place.height);
    return place;
}

[[nodiscard]] inline int title_bar_height(SDL_Window* window) {
    int height = 0;
    return SDL_GetWindowBordersSize(window, &height, nullptr, nullptr, nullptr) ? height : 0;
}

// The part of each screen a window's inside can use, the main one first.
[[nodiscard]] inline std::vector<SDL_Rect> usable_screens(SDL_Window* window) {
    const int title_bar = title_bar_height(window); // above the inside: must stay reachable
    std::vector<SDL_Rect> screens;
    int count = 0;
    SDL_DisplayID* const displays = SDL_GetDisplays(&count);
    for (int i = 0; displays != nullptr && i < count; ++i) {
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(displays[i], &usable) && usable.h > title_bar) {
            screens.push_back({usable.x, usable.y + title_bar, usable.w, usable.h - title_bar});
        }
    }
    SDL_free(displays);
    return screens;
}

// `saved`, fitted to the screens there are now. Nothing without screens.
[[nodiscard]] inline std::optional<WindowPlace> fitted_place(SDL_Window* window,
                                                             const WindowPlace& saved) {
    return fit_to_screens(saved, usable_screens(window));
}

// Puts the still hidden `window` where `saved` says, as far as the screens there
// are now allow. A window that was maximized is again once it's shown, and goes
// back to the saved size from there. The system may refuse any of it, which only
// means the window opens somewhere else. Returns the place asked for: a hidden
// window's own size isn't up to date yet on X11. Nothing without screens.
[[nodiscard]] inline std::optional<WindowPlace> restore_window_place(SDL_Window* window,
                                                                     const WindowPlace& saved) {
    const auto place = fitted_place(window, saved);
    if (place) {
        SDL_SetWindowSize(window, place->width, place->height);
        SDL_SetWindowPosition(window, place->x, place->y);
        if (place->maximized) {
            SDL_MaximizeWindow(window);
        }
    }
    return place;
}

// Shows the window that restore_window_place() put at `place`. On X11 the window
// manager only moves, maximizes and frames it now, so this waits until it has:
// following it before would lose where it goes back to from maximized. The title
// bar's height is only known then, so a place that didn't leave room for it is
// asked for again.
inline void show_window_at(SDL_Window* window, std::optional<WindowPlace>& place) {
    SDL_ShowWindow(window);
    if (!place) {
        return;
    }
    SDL_SyncWindow(window);
    if (const auto fitted = fitted_place(window, *place); fitted && fitted != place) {
        if (place->maximized) {
            SDL_RestoreWindow(window); // a maximized window can't be moved
            SDL_SyncWindow(window);
        }
        place = restore_window_place(window, *fitted);
        SDL_SyncWindow(window);
    }
}

// Brings `place` up to date with a window whose SDL flags are `flags` and whose
// inside is at `now`. The size it had before it was maximized is kept, on the
// screen it's maximized on now, and a minimized window is where it was.
inline void follow_window_place(std::optional<WindowPlace>& place, SDL_WindowFlags flags,
                                const SDL_Rect& now) {
    if ((flags & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_FULLSCREEN)) != 0) {
        return;
    }
    if ((flags & SDL_WINDOW_MAXIMIZED) != 0) {
        if (place) {
            place->maximized = true;
            // Maximized, a window can go to another screen (Win+Shift+Right).
            const SDL_Point middle{place->x + place->width / 2, place->y + place->height / 2};
            if (!SDL_PointInRect(&middle, &now)) {
                place->x = now.x + (now.w - place->width) / 2;
                place->y = now.y + (now.h - place->height) / 2;
            }
        }
        return;
    }
    place = WindowPlace{.x = now.x, .y = now.y, .width = now.w, .height = now.h};
}

inline void follow_window_place(std::optional<WindowPlace>& place, SDL_Window* window) {
    SDL_Rect now{};
    if (SDL_GetWindowPosition(window, &now.x, &now.y) &&
        SDL_GetWindowSize(window, &now.w, &now.h)) {
        follow_window_place(place, SDL_GetWindowFlags(window), now);
    }
}

} // namespace am::client
