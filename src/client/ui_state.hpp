#pragma once

// Rule: if missing it would be a bug, it's a message; if only the newest value matters, it goes in
// the telemetry page.

#include "common/ipc_messages.hpp"
#include "common/telemetry_shm.hpp"
#include "shm_mapping.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <system_error>

namespace am::client {

enum class LinkStatus : std::uint8_t {
    NotRunning,
    Connecting,
    Connected,
    Failed,
};

// GetQueue is the link's own (#359), never the window's.
enum class Command : std::uint8_t {
    Play,
    Pause,
    Stop,
    Toggle,
    SetVolume,
    LoadTrack,
    ReplaceQueue,
    AppendQueue,
    PlayNext,
    RemoveFromQueue,
    MoveInQueue,
    ClearQueue,
    PlayFromQueue,
    Seek,
    SignIn,
    SignOut,
    CheckSignIn,
    Next,
    Previous,
    SetRepeatMode,
    SetShuffle,
    SetAutoplay,
    SetEqualizer,
    PlayStation,
    Quit,
    WindowClosing,
    GetQueue,
};

enum class CommandOutcome : std::uint8_t {
    Ok,
    BadRequest,
    NotSupported,
    Failed,
    NotConnected,
    ConnectionLost,
    TimedOut,
};

// Also the request's seq_id.
using RequestId = std::uint64_t;

struct CommandResult {
    RequestId id = 0;
    Command command = Command::Play;
    CommandOutcome outcome = CommandOutcome::Ok;

    bool operator==(const CommandResult&) const = default;
};

struct DaemonState {
    LinkStatus status = LinkStatus::NotRunning;
    std::error_code error;
    // Until then NotRunning only means it hasn't looked yet.
    bool looked = false;

    std::uint64_t connection_count = 0;
    std::string daemon_name;

    // Kept after the daemon goes away, so it can be shown greyed out.
    bool has_playback = false;
    std::chrono::steady_clock::time_point state_arrived_at{};
    common::PlaybackState playback = common::PlaybackState::Stopped;
    std::uint8_t volume_percent = 0;
    common::RepeatMode repeat_mode = common::RepeatMode::Off;
    bool shuffle = false;
    common::AutoplayState autoplay = common::AutoplayState::Unsupported;
    std::uint64_t position_micros = 0;

    bool has_track = false;
    common::TrackSource track_source = common::TrackSource::None;
    std::string track_title;
    std::string track_artist;
    std::string track_album;
    std::string track_artwork_url;
    std::uint64_t track_duration_micros = 0;
    std::uint64_t track_catalog_id = 0;
    std::uint32_t track_queue_index = common::kNoQueueIndex;
    // A list of another revision isn't the queue the index counts in.
    std::uint32_t track_queue_revision = 0;

    bool has_queue = false;
    std::uint32_t queue_revision = 0;
    // Never changed once made, so copying the state is cheap and == compares the pointer.
    std::shared_ptr<const common::QueueList> queue_list;

    // Stays false with a daemon that has no equalizer.
    bool has_equalizer = false;
    common::EqualizerBody equalizer{};

    bool has_auth = false;
    common::AuthState auth = common::AuthState::Checking;
    common::AuthProblem auth_problem = common::AuthProblem::None;

    common::PlaybackProblem playback_problem = common::PlaybackProblem::None;

    // Only the newest: don't count on seeing every id.
    std::optional<CommandResult> last_result;
    // How the newest finished DaemonLink::play_station() ended. Its Ok in last_result only means
    // the daemon is asking for the songs.
    std::optional<CommandResult> station_result;
    bool station_refused = false; // it failed before Apple was asked

    // A count, not a flag, so clicks between frames aren't lost.
    std::uint64_t raise_count = 0;

    // Someone asked to quit Scratter, here or in the desktop's media controls.
    bool daemon_quits = false;

    // The address works once, so never show or log it (spec 3.3.3).
    std::string sign_in_page_url;
    std::uint64_t sign_in_page_count = 0;
    // This window asked for an address that hasn't come yet.
    bool sign_in_page_due = false;

    bool operator==(const DaemonState&) const = default;
};

// The page belongs to one run of the daemon, so it's remapped after each HelloAck. One try_read()
// per frame: a daemon that died mid-write leaves the page busy forever.
class TelemetryReader {
  public:
    explicit TelemetryReader(std::string daemon_name);

    const common::TelemetrySnapshot& update(const DaemonState& state);

    [[nodiscard]] const common::TelemetrySnapshot& snapshot() const { return last_; }

    [[nodiscard]] bool fresh() const;

    [[nodiscard]] bool mapped() const { return mapping_.size() != 0; }

    [[nodiscard]] std::optional<std::chrono::steady_clock::duration> open_took() const {
        return open_took_;
    }

  private:
    using Clock = std::chrono::steady_clock;

    std::string shm_name_;
    pal::ShmMapping mapping_;
    std::uint64_t mapped_for_ = 0;
    std::optional<Clock::time_point> open_failed_at_;
    std::optional<Clock::time_point> last_good_at_;
    std::optional<Clock::duration> open_took_;
    common::TelemetrySnapshot last_{};
};

} // namespace am::client
