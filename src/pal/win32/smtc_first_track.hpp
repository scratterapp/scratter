// Tracks whether the next SMTC resend needs the Changing status bounce (#323):
// first track after open or clear (daemon clears before first load, #251).
// No Windows types so tests run on every platform.

#pragma once

#include <utility>

namespace am::pal {

class SmtcFirstTrack {
  public:
    void track_changed(bool present) noexcept {
        due_ = present && (due_ || !present_);
        present_ = present;
    }

    [[nodiscard]] bool take() noexcept { return std::exchange(due_, false); }

  private:
    bool present_ = false;
    bool due_ = false;
};

} // namespace am::pal
