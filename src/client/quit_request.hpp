#pragma once

// Ctrl+Q quits the daemon too, and it can be pressed before the daemon has answered.

#include "client/daemon_link.hpp"
#include "client/daemon_starter.hpp"
#include "client/ui_state.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <thread>

namespace am::client {

class QuitRequest {
  public:
    enum class Step : std::uint8_t {
        Nothing,
        AskDaemon,
        CloseWindow,
    };

    void ask() { asked_ = true; }

    // What the daemon was asked with, after AskDaemon.
    void asked_with(RequestId id) { sent_ = id; }

    [[nodiscard]] Step follow(const DaemonState& state, StartStatus::Phase start) {
        if (state.daemon_quits) {
            return Step::CloseWindow;
        }
        if (sent_) {
            const bool refused = state.last_result && state.last_result->id == *sent_ &&
                                 state.last_result->outcome != CommandOutcome::Ok;
            if (refused || state.status != LinkStatus::Connected) {
                sent_.reset();
                return Step::CloseWindow;
            }
        }
        if (!asked_) {
            return Step::Nothing;
        }
        const bool may_still_answer = !state.looked || state.status == LinkStatus::Connecting ||
                                      start == StartStatus::Phase::Starting;
        if (state.status != LinkStatus::Connected && may_still_answer) {
            return Step::Nothing;
        }
        asked_ = false;
        return state.status == LinkStatus::Connected ? Step::AskDaemon : Step::CloseWindow;
    }

  private:
    bool asked_ = false;
    std::optional<RequestId> sent_;
};

// The daemon may be starting, or stuck, so this gives up after `limit`.
inline void tell_daemon_window_closed(DaemonLink& link, DaemonStarter& starter,
                                      std::chrono::milliseconds limit) {
    starter.start_no_more();
    QuitRequest closing;
    closing.ask();
    std::optional<RequestId> sent;
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        const DaemonState state = link.state();
        starter.follow(state);
        const QuitRequest::Step step = closing.follow(state, starter.status().phase);
        if (step == QuitRequest::Step::CloseWindow) {
            return;
        }
        if (step == QuitRequest::Step::AskDaemon) {
            sent = link.window_closing();
            closing.asked_with(*sent);
        } else if (sent && state.last_result && state.last_result->id == *sent) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
}

} // namespace am::client
