#pragma once

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"

#include <cstdint>
#include <utility>

namespace am::client {

// What the window does with the sign-in page's address (#853). It opens each one in the browser,
// but can't always tell whether that worked, so the user can also ask for one to open by hand.
//
// An address works once and loading it twice ends the sign-in, so the one that may be open already
// is never copied: copy() asks the daemon for another. A new address ends the one before it, so
// while one is on its way copy() waits for that one instead.
class SignInPage {
  public:
    enum class Step : std::uint8_t { Nothing, Open, Copy };

    void copy(const DaemonState& state, DaemonLink& link) {
        if (!state.sign_in_page_due) {
            link.sign_in();
        }
        copy_next_ = true;
        copied_ = false;
    }

    // Once a frame. After Open or Copy, the address is DaemonState::sign_in_page_url. Call
    // set_copied() once it is on the clipboard.
    [[nodiscard]] Step follow(const DaemonState& state) {
        if (state.auth != common::AuthState::SigningIn) {
            copy_next_ = false;
            copied_ = false;
            seen_ = state.sign_in_page_count; // that sign-in is over, and its address dead
            return Step::Nothing;
        }
        if (state.sign_in_page_count == seen_) {
            return Step::Nothing;
        }
        seen_ = state.sign_in_page_count;
        copied_ = false;
        return std::exchange(copy_next_, false) ? Step::Copy : Step::Open;
    }

    void set_copied() { copied_ = true; }
    [[nodiscard]] bool copied() const { return copied_; }

  private:
    std::uint64_t seen_ = 0;
    bool copy_next_ = false;
    bool copied_ = false;
};

} // namespace am::client
