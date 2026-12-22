#pragma once

// Redraws the window while its edge or title bar is being dragged on Windows
// (#411). Windows runs a message loop of its own until the mouse button is let
// go, so SDL_WaitEventTimeout doesn't return and the main loop can't draw.
// SDL sends SDL_EVENT_WINDOW_EXPOSED with data1 set to 1 every few
// milliseconds meanwhile, and only an event watcher sees it in time. Linux
// has no such loop and never sends it.
//
// SDL sends that event on the main thread, from inside its event calls, so
// the callback can draw. A watcher is also called for events other threads
// push (the daemon connection's wake event); those are ignored.

#include <SDL3/SDL.h>

#include <functional>
#include <utility>

namespace am::client {

class LiveRedraw {
  public:
    explicit LiveRedraw(std::function<void()> redraw) : redraw_(std::move(redraw)) {
        // Failing (no memory) only means the window doesn't redraw while
        // dragged.
        SDL_AddEventWatch(&LiveRedraw::on_event, this);
    }
    LiveRedraw(const LiveRedraw&) = delete;
    LiveRedraw& operator=(const LiveRedraw&) = delete;
    ~LiveRedraw() { SDL_RemoveEventWatch(&LiveRedraw::on_event, this); }

  private:
    static bool SDLCALL on_event(void* self, SDL_Event* event) {
        if (event->type == SDL_EVENT_WINDOW_EXPOSED && event->window.data1 == 1) {
            static_cast<LiveRedraw*>(self)->redraw();
        }
        return true; // SDL ignores a watcher's answer
    }

    void redraw() {
        // Drawing can make SDL send events, which mustn't start a frame
        // inside a frame.
        if (drawing_) {
            return;
        }
        drawing_ = true;
        redraw_();
        drawing_ = false;
    }

    std::function<void()> redraw_;
    bool drawing_ = false;
};

} // namespace am::client
