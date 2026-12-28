#pragma once

// Ctrl+Q quits the daemon too, and it can be pressed before the daemon has answered.

#include "client/daemon_starter.hpp"
#include "client/ui_state.hpp"

#include <cstdint>
#include <utility>

namespace am::client {

class QuitRequest {
  public:
    enum class Step : std::uint8_t {
        Nothing,
        AskDaemon,
        CloseWindow,
    };

    void ask() { asked_ = true; }

    [[nodiscard]] Step follow(const DaemonState& state, StartStatus::Phase start) {
        if (state.daemon_quits) {
            return Step::CloseWindow;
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
};

} // namespace am::client
