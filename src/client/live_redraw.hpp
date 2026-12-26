#pragma once

// Redraws while the window is dragged on Windows (#411), which SDL only reports to an event
// watcher. Register before any thread can call SDL_PushEvent() and destroy after they stop (#421):
// SDL changes its watcher list without enough locking.

#include <SDL3/SDL.h>

#include <functional>
#include <utility>

namespace am::client {

class LiveRedraw {
  public:
    class Armed {
      public:
        Armed(const Armed&) = delete;
        Armed& operator=(const Armed&) = delete;
        ~Armed() { owner_.redraw_ = nullptr; }

      private:
        friend class LiveRedraw;
        Armed(LiveRedraw& owner, std::function<void()> redraw) noexcept : owner_(owner) {
            owner_.redraw_ = std::move(redraw);
        }
        LiveRedraw& owner_;
    };

    LiveRedraw() : LiveRedraw(std::function<void()>{}) {}
    explicit LiveRedraw(std::function<void()> redraw) : redraw_(std::move(redraw)) {
        SDL_AddEventWatch(&LiveRedraw::on_event, this);
    }
    LiveRedraw(const LiveRedraw&) = delete;
    LiveRedraw& operator=(const LiveRedraw&) = delete;
    ~LiveRedraw() { SDL_RemoveEventWatch(&LiveRedraw::on_event, this); }

    [[nodiscard]] Armed arm(std::function<void()> redraw) noexcept {
        return Armed{*this, std::move(redraw)};
    }

  private:
    static bool SDLCALL on_event(void* self, SDL_Event* event) {
        if (event->type == SDL_EVENT_WINDOW_EXPOSED && event->window.data1 == 1) {
            static_cast<LiveRedraw*>(self)->redraw();
        }
        return true;
    }

    void redraw() {
        // Drawing can make SDL send events, which mustn't start a frame inside a frame.
        if (drawing_ || !redraw_) {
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
