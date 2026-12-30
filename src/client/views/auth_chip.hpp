#pragma once

#include "client/daemon_link.hpp"
#include "client/sign_in_page.hpp"
#include "client/ui_state.hpp"

namespace am::client {

[[nodiscard]] float auth_chip_width(const DaemonState& state);

void auth_chip(const DaemonState& state, DaemonLink& link);

// While signing in: what to do in the browser, and a way on if it didn't open (#853).
void sign_in_help(SignInPage& page, const DaemonState& state, DaemonLink& link);

// Call last in the view's window, so its shade covers what was drawn before.
void confirm_sign_out(const DaemonState& state, DaemonLink& link, bool new_connection);

} // namespace am::client
