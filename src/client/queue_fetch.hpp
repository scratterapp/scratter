#pragma once

// When to send QueueGetReq (#359, the QueueChangedEvent row of the spec): at most one in flight,
// since two unread lists can fill a Windows pipe and get the client dropped.

#include <cstdint>
#include <optional>

namespace am::client {

class QueueFetch {
  public:
    [[nodiscard]] bool changed(std::uint32_t revision) noexcept {
        newest_ = revision;
        return ask_if_behind();
    }

    [[nodiscard]] bool listed(std::uint32_t revision) noexcept {
        asking_ = false;
        shown_ = revision;
        return ask_if_behind();
    }

    // Nothing is asked straight away, which would only be refused again.
    void refused() noexcept { asking_ = false; }

    [[nodiscard]] bool retry() noexcept { return ask_if_behind(); }

    void reset() noexcept { *this = QueueFetch{}; }

    [[nodiscard]] bool asking() const noexcept { return asking_; }
    [[nodiscard]] std::optional<std::uint32_t> shown() const noexcept { return shown_; }

  private:
    // The revision wraps, so "behind" means "not the newest", never "smaller".
    [[nodiscard]] bool ask_if_behind() noexcept {
        if (asking_ || !newest_ || newest_ == shown_) {
            return false;
        }
        asking_ = true;
        return true;
    }

    std::optional<std::uint32_t> newest_;
    std::optional<std::uint32_t> shown_;
    bool asking_ = false;
};

} // namespace am::client
