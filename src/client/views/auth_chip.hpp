#pragma once

// The Apple ID chip (#127) and the question it asks before signing out, in the
// full-screen player and in the settings (#464).

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"

namespace am::client {

// How wide auth_chip() is in the font pushed now.
[[nodiscard]] float auth_chip_width(const DaemonState& state);

// At the cursor: "Sign in" while nobody is, lit "Signed in" once someone is (a
// click asks, then signs out), and a word for the states in between. Only while
// `state.has_auth`.
void auth_chip(const DaemonState& state, DaemonLink& link);

// The question the Signed in chip asks first (#261): signing out removes the
// saved sign-in and empties the library, too much for one stray click.
// Cancel or Escape closes it with nothing sent, and so does the Apple ID no
// longer being signed in (signed out with amctl, say) while it's up. So does
// a new connection: ImGui keeps an open popup it isn't drawing, so one left
// up when the daemon went away would otherwise come back with it.
//
// Call it last in the view's window: the shade it draws over the window goes
// in that window's draw list, over everything drawn there before it.
void confirm_sign_out(const DaemonState& state, DaemonLink& link, bool new_connection);

} // namespace am::client
