// LiveRedraw (src/client/live_redraw.hpp, #411): draws on the event SDL sends
// while a window is dragged on Windows, and on nothing else. The events are
// pushed by hand, so it needs no window and runs on both platforms.

#include "client/live_redraw.hpp"

#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include <thread>

namespace {

void push(Uint32 type, Sint32 data1) {
    SDL_Event event{};
    event.type = type;
    event.window.data1 = data1;
    CHECK(SDL_PushEvent(&event));
}

struct SdlEvents {
    SdlEvents() { REQUIRE(SDL_Init(SDL_INIT_EVENTS)); }
    SdlEvents(const SdlEvents&) = delete;
    SdlEvents& operator=(const SdlEvents&) = delete;
    ~SdlEvents() { SDL_Quit(); }
};

} // namespace

TEST_CASE("the window redraws while it is dragged, before the event loop runs") {
    const SdlEvents sdl;
    int frames = 0;
    const am::client::LiveRedraw live{[&frames] { ++frames; }};

    push(SDL_EVENT_WINDOW_EXPOSED, 1);
    CHECK(frames == 1);
    push(SDL_EVENT_WINDOW_EXPOSED, 1);
    CHECK(frames == 2);
}

TEST_CASE("other events are left to the main loop") {
    const SdlEvents sdl;
    int frames = 0;
    const am::client::LiveRedraw live{[&frames] { ++frames; }};

    push(SDL_EVENT_WINDOW_EXPOSED, 0); // uncovered, not dragged
    push(SDL_EVENT_WINDOW_RESIZED, 1);
    push(SDL_EVENT_USER, 1);
    CHECK(frames == 0);
}

TEST_CASE("a redraw that causes another one doesn't nest") {
    const SdlEvents sdl;
    int frames = 0;
    const am::client::LiveRedraw live{[&frames] {
        ++frames;
        if (frames < 5) {
            push(SDL_EVENT_WINDOW_EXPOSED, 1);
        }
    }};

    push(SDL_EVENT_WINDOW_EXPOSED, 1);
    CHECK(frames == 1);
}

TEST_CASE("a window that's only moved redraws ten times a second, a resized one each time (#569)") {
    am::client::DragPacer pacer;
    CHECK(pacer.should_draw(960, 600, 5000));
    CHECK_FALSE(pacer.should_draw(960, 600, 5016));
    CHECK_FALSE(pacer.should_draw(960, 600, 5099));
    CHECK(pacer.should_draw(960, 600, 5100));
    // Either side changing size is a resize.
    CHECK(pacer.should_draw(961, 600, 5101));
    CHECK(pacer.should_draw(961, 601, 5102));
    CHECK_FALSE(pacer.should_draw(961, 601, 5103));
}

TEST_CASE("nothing is drawn once it is gone") {
    const SdlEvents sdl;
    int frames = 0;
    {
        const am::client::LiveRedraw live{[&frames] { ++frames; }};
    }

    push(SDL_EVENT_WINDOW_EXPOSED, 1);
    CHECK(frames == 0);
}

TEST_CASE("a worker thread pushing wake events while registered does not race (#421)") {
    const SdlEvents sdl;
    int frames = 0;
    am::client::LiveRedraw live;

    // Disarmed before the loop: an exposed event does nothing.
    push(SDL_EVENT_WINDOW_EXPOSED, 1);
    CHECK(frames == 0);

    std::thread worker([] {
        for (int i = 0; i < 200; ++i) {
            SDL_Event event{};
            event.type = SDL_EVENT_USER;
            SDL_PushEvent(&event);
        }
    });
    {
        const auto armed = live.arm([&frames] { ++frames; });
        push(SDL_EVENT_WINDOW_EXPOSED, 1);
        CHECK(frames == 1);
    }
    // Disarmed again after the guard ends, while the worker may still push.
    push(SDL_EVENT_WINDOW_EXPOSED, 1);
    CHECK(frames == 1);
    worker.join();
}
