#include "client/views/autoplay_button.hpp"

#include "client/views/drawing.hpp"
#include "common/ipc_messages.hpp"

namespace am::client {

void AutoplayButton::follow(const DaemonState& state) {
    const bool on = state.autoplay == common::AutoplayState::On;
    if (asked_) {
        const bool answered = state.last_result && state.last_result->id >= asked_id_;
        const bool failed = answered && state.last_result->id == asked_id_ &&
                            state.last_result->outcome != CommandOutcome::Ok;
        const bool newer = answered && state.last_result->id > asked_id_;
        if (on == *asked_ || failed || newer) {
            asked_.reset();
        }
    }
    on_ = asked_.value_or(on);
    offered_ = state.autoplay != common::AutoplayState::Unsupported;
    signed_in_ = state.has_auth && state.auth == common::AuthState::SignedIn;
    repeats_ = state.repeat_mode != common::RepeatMode::Off;
}

void AutoplayButton::draw(const char* id, float radius, DaemonLink& link) {
    const char* tooltip = "Autoplay: off (click to go on with similar songs)";
    if (!signed_in_) {
        tooltip = "Autoplay needs an Apple ID sign-in";
    } else if (on_ && repeats_) {
        tooltip = "Autoplay: on, but nothing is added while repeat is on";
    } else if (on_) {
        tooltip = "Autoplay: on (click to stop when the queue ends)";
    }
    if (round_button(id, tooltip, shown() ? Icon::AutoplayOn : Icon::AutoplayOff, radius, shown(),
                     signed_in_)) {
        asked_ = !on_;
        asked_id_ = link.set_autoplay(*asked_);
        on_ = *asked_;
    }
}

} // namespace am::client
