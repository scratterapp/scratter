#pragma once

// Redraws while the window is dragged on Windows (#411), which SDL only reports to an event
// watcher. Register before any thread can call SDL_PushEvent() and destroy after they stop (#421):
// SDL changes its watcher list without enough locking.

#include <SDL3/SDL.h>

#include <cstdint>
#include <functional>
#include <utility>

namespace am::client {

// Which of a drag's redraws to do. A frame holds up the thread that also moves
// the window, for 50 to 100 ms on some screens (#569). So a window that's only
// being moved redraws kMovingFrameMs apart, which is enough for its clock,
// and one that changes size redraws every time.
class DragPacer {
  public:
    static constexpr std::uint64_t kMovingFrameMs = 100;

    [[nodiscard]] bool should_draw(int width, int height, std::uint64_t now_ms) noexcept {
        if (width == width_ && height == height_ && now_ms - drawn_at_ms_ < kMovingFrameMs) {
            return false;
        }
        width_ = width;
        height_ = height;
        drawn_at_ms_ = now_ms;
        return true;
    }

  private:
    int width_ = 0;
    int height_ = 0;
    std::uint64_t drawn_at_ms_ = 0;
};

// A window being dragged: which redraws to do, and the renderer not waiting for
// the screen meanwhile. That wait would hold up the drag itself, since the
// thread that draws is the one that moves the window (#569).
class WindowDrag {
  public:
    // Both must outlive this.
    WindowDrag(SDL_Window* window, SDL_Renderer* renderer) noexcept
        : window_(window), renderer_(renderer) {}

    // Whether to draw now. The first yes turns vsync off, until ended().
    [[nodiscard]] bool should_draw() noexcept {
        int width = 0;
        int height = 0;
        SDL_GetWindowSizeInPixels(window_, &width, &height);
        if (!pacer_.should_draw(width, height, SDL_GetTicks())) {
            return false;
        }
        if (!std::exchange(dragged_, true)) {
            SDL_SetRenderVSync(renderer_, 0);
        }
        return true;
    }

    // The event loop runs again, so no drag is on. Fine to call when none was.
    void ended() noexcept {
        if (std::exchange(dragged_, false)) {
            SDL_SetRenderVSync(renderer_, 1);
        }
    }

  private:
    SDL_Window* window_;
    SDL_Renderer* renderer_;
    DragPacer pacer_;
    bool dragged_ = false;
};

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
