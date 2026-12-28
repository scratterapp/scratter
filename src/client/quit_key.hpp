#pragma once

#include <SDL3/SDL.h>

namespace am::client {

// Ctrl+Q and nothing more: on Windows, AltGr is Ctrl and Alt, and AltGr+Q types @ on a German
// keyboard.
[[nodiscard]] inline bool is_quit_key(const SDL_KeyboardEvent& key) {
    constexpr SDL_Keymod kOthers =
        SDL_KMOD_ALT | SDL_KMOD_GUI | SDL_KMOD_SHIFT | SDL_KMOD_MODE | SDL_KMOD_LEVEL5;
    return key.type == SDL_EVENT_KEY_DOWN && key.key == SDLK_Q && !key.repeat &&
           (key.mod & SDL_KMOD_CTRL) != 0 && (key.mod & kOthers) == 0;
}

} // namespace am::client
