#pragma once

// When am-ui asks the daemon for its play queue (#359). The daemon only says
// the queue changed (QueueChangedEvent: its length and a revision); the items
// come in a QueueListEvent, to the client that sent QueueGetReq. The spec's
// rule (the QueueChangedEvent row in docs/SPECIFICATION.md), which `amctl
// watch` follows too:
//
//   - ask only when the newest revision isn't the one already shown,
//   - with at most one QueueGetReq in flight: two unread lists can fill a
//     Windows pipe, and the daemon drops a client whose pipe is full,
//   - and ask again when the list that comes back is already behind.
//
// The connection thread (daemon_link.cpp) feeds it the events and sends a
// QueueGetReq whenever it says so. Plain state, no I/O, so the tests can walk
// it through every order of events (tests/test_queue_fetch.cpp).

#include <cstdint>
#include <optional>

namespace am::client {

class QueueFetch {
  public:
    // A QueueChangedEvent said the queue is now at `revision`. True when a
    // QueueGetReq should go out now.
    [[nodiscard]] bool changed(std::uint32_t revision) noexcept {
        newest_ = revision;
        return ask_if_behind();
    }

    // A QueueListEvent arrived with `revision`. True when another QueueGetReq
    // should go out: the queue changed again while this one was on its way.
    [[nodiscard]] bool listed(std::uint32_t revision) noexcept {
        asking_ = false;
        shown_ = revision;
        return ask_if_behind();
    }

    // The daemon answered the QueueGetReq with CommandNak, so no list is
    // coming. Nothing is asked straight away, which would only be refused
    // again; the next retry() or changed() asks.
    void refused() noexcept { asking_ = false; }

    // Some other event arrived (a TrackChangedEvent, say). True when a
    // QueueGetReq should go out now: the queue is behind and nothing is in
    // flight, as after a refusal. At most one request per call.
    [[nodiscard]] bool retry() noexcept { return ask_if_behind(); }

    // The connection is gone. The next one starts again from the
    // QueueChangedEvent after its HelloAck.
    void reset() noexcept { *this = QueueFetch{}; }

    // Whether a QueueGetReq is out and its list hasn't arrived.
    [[nodiscard]] bool asking() const noexcept { return asking_; }
    // The revision of the newest list, or nothing before the first.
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

    std::optional<std::uint32_t> newest_; // from the last QueueChangedEvent
    std::optional<std::uint32_t> shown_;  // from the last QueueListEvent
    bool asking_ = false;
};

} // namespace am::client
