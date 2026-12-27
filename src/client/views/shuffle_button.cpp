#include "client/views/shuffle_button.hpp"

#include "client/views/drawing.hpp"

namespace am::client {

void ShuffleButton::follow(const DaemonState& state) {
    if (asked_) {
        const bool answered = state.last_result && state.last_result->id >= asked_id_;
        const bool failed = answered && state.last_result->id == asked_id_ &&
                            state.last_result->outcome != CommandOutcome::Ok;
        const bool newer = answered && state.last_result->id > asked_id_;
        if (state.shuffle == *asked_ || failed || newer) {
            asked_.reset();
        }
    }
    shown_ = asked_.value_or(state.shuffle);
}

void ShuffleButton::turn_on(DaemonLink& link) {
    if (!shown_) {
        asked_ = true;
        asked_id_ = link.set_shuffle(true);
        sent_ = asked_id_;
        shown_ = true;
    }
}

void ShuffleButton::draw(const char* id, float radius, DaemonLink& link) {
    if (round_button(id,
                     shown_ ? "Shuffle: on (click for the original order)"
                            : "Shuffle: off (click to shuffle what comes next)",
                     shown_ ? Icon::ShuffleOn : Icon::ShuffleOff, radius, shown_, true)) {
        asked_ = !shown_;
        asked_id_ = link.set_shuffle(*asked_);
        sent_ = asked_id_;
        shown_ = *asked_;
    }
}

} // namespace am::client
