#include "client/views/repeat_button.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/drawing.hpp"

namespace am::client {

void RepeatButton::follow(const DaemonState& state) {
    if (asked_) {
        const bool answered = state.last_result && state.last_result->id >= asked_id_;
        const bool failed = answered && state.last_result->id == asked_id_ &&
                            state.last_result->outcome != CommandOutcome::Ok;
        const bool newer = answered && state.last_result->id > asked_id_;
        if (state.repeat_mode == *asked_ || failed || newer) {
            asked_.reset();
        }
    }
    shown_ = asked_.value_or(state.repeat_mode);
}

void RepeatButton::press(DaemonLink& link) {
    asked_ = next_repeat_mode(shown_);
    asked_id_ = link.set_repeat_mode(*asked_);
    shown_ = *asked_;
}

void RepeatButton::draw(const char* id, float radius, DaemonLink& link) {
    const Icon icon = shown_ == common::RepeatMode::One   ? Icon::RepeatOne
                      : shown_ == common::RepeatMode::All ? Icon::RepeatAll
                                                          : Icon::RepeatOff;
    if (round_button(id, repeat_tooltip(shown_), icon, radius, shown_ != common::RepeatMode::Off,
                     true)) {
        press(link);
    }
}

} // namespace am::client
