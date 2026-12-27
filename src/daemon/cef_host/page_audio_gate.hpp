#pragma once

// Lets CEF's audio stream into AudioPath only while the page says it is playing.
// Chromium keeps sending silent packets while the player page loads or reloads a song. Writing
// those advances the position ahead of the sound (#712). The other web views already stop sending
// while nothing plays (web_audio_tap.hpp). The test films do not send am:state, so they stay open.
//
// packet() runs on CEF's audio thread (no allocations, locks or syscalls). The other calls run on
// CEF's UI thread.

#include "common/nonblocking.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/cef_host/page_events.hpp"

#include <atomic>
#include <cstdint>

namespace am::daemon {

class PageAudioGate {
  public:
    enum class Packet : std::uint8_t {
        Drop,
        Write,
        WriteFresh, // First packet after opening. Clears a stale silence wait (#329).
    };

    void on_page(bool is_player) noexcept { set_playing(!is_player); }

    void on_event(const PageEvent& event) noexcept {
        if (event.kind != PageEventKind::State) {
            return;
        }
        set_playing(event.state == common::PlaybackState::Playing);
    }

    [[nodiscard]] Packet packet() noexcept AM_NONBLOCKING {
        if (!playing_.load(std::memory_order_acquire)) {
            return Packet::Drop;
        }
        if (fresh_.exchange(false, std::memory_order_acq_rel)) {
            return Packet::WriteFresh;
        }
        return Packet::Write;
    }

  private:
    void set_playing(bool playing) noexcept {
        if (playing) {
            if (!playing_.load(std::memory_order_relaxed)) {
                // Publish fresh_ before playing_ so the first open packet always sees it.
                fresh_.store(true, std::memory_order_relaxed);
                playing_.store(true, std::memory_order_release);
            }
        } else {
            playing_.store(false, std::memory_order_release);
        }
    }

    std::atomic<bool> playing_{false};
    std::atomic<bool> fresh_{false};
};

} // namespace am::daemon
