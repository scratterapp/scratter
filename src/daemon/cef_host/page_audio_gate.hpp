#pragma once

// Keeps the silence CEF sends while the player page plays nothing out of AudioPath. Chromium goes
// on sending it while a song loads or a seek loads the song again, and writing it moves the
// position ahead of what is heard (#712). The other web views send nothing then
// (web_audio_tap.hpp).
//
// Only silence is kept out. Sound can come before the page says it plays, or after it says it
// stopped, and whether it's the old song's is up to let_page_write_after_silence() (#329, #534).
//
// silence() runs on CEF's audio thread, the rest on its UI thread.

#include "common/nonblocking.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/cef_host/page_events.hpp"

#include <atomic>

namespace am::daemon {

class PageAudioGate {
  public:
    // The daemon sends the browser to another page. The one it leaves plays on until that shows.
    void page_leaves() noexcept { open_.store(false, std::memory_order_relaxed); }

    // The test films never say am:state, so all they send is let in.
    void page_shows(bool film) noexcept { open_.store(film, std::memory_order_relaxed); }

    // am:ended changes nothing: the next song can follow without a gap.
    void on_event(const PageEvent& event) noexcept {
        if (event.kind == PageEventKind::State) {
            open_.store(event.state == common::PlaybackState::Playing, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] audio::Silence silence() const noexcept AM_NONBLOCKING {
        return open_.load(std::memory_order_relaxed) ? audio::Silence::Keep : audio::Silence::Skip;
    }

  private:
    std::atomic<bool> open_{false};
};

} // namespace am::daemon
