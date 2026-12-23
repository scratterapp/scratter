// Which track the Windows media controls (smtc_controls.cpp) take the extra
// status step for (#323): the first one after the controls opened, or after
// they were cleared. The daemon opens them with nothing loaded and clears them
// first (#251), so that is not the first update the window thread shows.
//
// No Windows types, so the tests check it on every platform.

#pragma once

#include <utility>

namespace am::pal {

class SmtcFirstTrack {
  public:
    // The shown track changed; `present` is false when it was cleared.
    void track_changed(bool present) noexcept {
        due_ = present && (due_ || !present_);
        present_ = present;
    }

    // Whether the resend about to happen is for such a track. Says yes once.
    [[nodiscard]] bool take() noexcept { return std::exchange(due_, false); }

  private:
    bool present_ = false;
    bool due_ = false;
};

} // namespace am::pal
