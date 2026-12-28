#include "client/quit_key.hpp"

#include <catch2/catch_test_macros.hpp>

namespace {

SDL_KeyboardEvent key_down(SDL_Keycode key, SDL_Keymod mod) {
    SDL_KeyboardEvent event{};
    event.type = SDL_EVENT_KEY_DOWN;
    event.key = key;
    event.mod = mod;
    return event;
}

} // namespace

TEST_CASE("only a plain Ctrl+Q quits", "[quit_key]") {
    using am::client::is_quit_key;
    CHECK(is_quit_key(key_down(SDLK_Q, SDL_KMOD_LCTRL)));
    CHECK(is_quit_key(key_down(SDLK_Q, SDL_KMOD_RCTRL)));
    CHECK(is_quit_key(key_down(SDLK_Q, SDL_KMOD_LCTRL | SDL_KMOD_CAPS | SDL_KMOD_NUM)));

    CHECK_FALSE(is_quit_key(key_down(SDLK_Q, SDL_KMOD_NONE)));
    CHECK_FALSE(is_quit_key(key_down(SDLK_W, SDL_KMOD_LCTRL)));
    // AltGr+Q, as Windows and Linux report it.
    CHECK_FALSE(is_quit_key(key_down(SDLK_Q, SDL_KMOD_LCTRL | SDL_KMOD_RALT)));
    CHECK_FALSE(is_quit_key(key_down(SDLK_Q, SDL_KMOD_MODE)));
    CHECK_FALSE(is_quit_key(key_down(SDLK_Q, SDL_KMOD_LCTRL | SDL_KMOD_LSHIFT)));
    CHECK_FALSE(is_quit_key(key_down(SDLK_Q, SDL_KMOD_LCTRL | SDL_KMOD_LGUI)));

    SDL_KeyboardEvent held = key_down(SDLK_Q, SDL_KMOD_LCTRL);
    held.repeat = true;
    CHECK_FALSE(is_quit_key(held));
}
