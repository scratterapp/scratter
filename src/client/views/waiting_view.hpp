#pragma once

#include "client/daemon_starter.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"

namespace am::client {

void draw_waiting_view(const Fonts& fonts, const DaemonState& state, DaemonStarter& starter);

} // namespace am::client
