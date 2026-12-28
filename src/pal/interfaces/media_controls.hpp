#pragma once

// Desktop media controls: MPRIS (#56) and SMTC (#9), spec 3.4.1. Everything, callback included,
// runs on the reactor thread; Windows must hand SMTC's events over to it. Optional: if open() fails
// the daemon plays on without them.

#include "common/app_name.hpp"
#include "common/telemetry_shm.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>

namespace am::pal {

class Reactor;

struct MediaRequest {
    enum class Kind : std::uint8_t {
        Play,
        Pause,
        PlayPause,
        Stop,
        Next,
        Previous,
        Seek,
        SetVolume,
        Raise, // MPRIS only; SMTC has nothing like it.
        Quit,  // MPRIS only too.
    };

    Kind kind = Kind::Play;

    // May be past the end of the track: the daemon decides what that means.
    std::chrono::microseconds position{0};

    std::uint8_t volume_percent = 0;
};

struct TrackInfo {
    std::string title;
    std::string artist;
    std::string album;
    std::string artwork_url;
    std::chrono::microseconds length{0};
};

class MediaControls {
  public:
    using Callback = std::move_only_function<void(const MediaRequest&)>;

    // The tests pass a throwaway name so they don't clash with a running daemon.
    [[nodiscard]] static std::expected<MediaControls, std::error_code>
    open(Reactor& reactor, Callback on_request, std::string_view name = common::kAppName);

    // Destroy before the reactor, not from inside its own callback.
    ~MediaControls();
    MediaControls(MediaControls&&) noexcept;
    MediaControls& operator=(MediaControls&&) noexcept;
    MediaControls(const MediaControls&) = delete;
    MediaControls& operator=(const MediaControls&) = delete;

    void set_track(const TrackInfo& track);

    void clear_track();

    void set_playback_state(common::PlaybackState state);

    // Cheap: only stores the value.
    void set_position(std::chrono::microseconds position);

    // For jumps: also tells the desktop.
    void seeked(std::chrono::microseconds position);

    void set_volume(std::uint8_t volume_percent);

  private:
    struct Impl;
    explicit MediaControls(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
