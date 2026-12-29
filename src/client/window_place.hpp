#pragma once

// Restores and tracks window position/size (#610).
// Wayland restricts window positioning, so only size and maximized state apply there.

#include "client/window_settings.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace am::client {

// Clamps saved rect to the screen with the largest overlap (or the first if none).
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

[[nodiscard]] inline std::optional<WindowPlace> fitted_place(SDL_Window* window,
                                                             const WindowPlace& saved) {
    return fit_to_screens(saved, usable_screens(window));
}

// Returns requested place because X11 doesn't update a hidden window's geometry yet.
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

// SDL_SyncWindow ensures X11 finishes placing/framing before follow() reads geometry or title bar
// height.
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

// Preserves pre-maximize size; ignores minimized/fullscreen windows.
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
