#pragma once

// Plays a song from Apple without a browser (#187): one thread that asks Apple for it, has
// Widevine unlock it, decodes it and writes it into the AudioPath. It says what happens with the
// player page's events, so the daemon treats it as it does the page.
//
// No part, licence, token or address reaches the disk or a log.

#include "cdm_host.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/browser_host/page_events.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace am::daemon {

struct SongWorkerOptions {
    // Called when there's an event to take, from any thread. Must not block.
    std::function<void()> on_event{};
    // Changes an address just before it's asked. Only the tests set it, to reach their own server.
    std::function<void(std::string& url)> route{};
};

class SongWorker {
  public:
    // Nothing else may write to `audio` while a song plays, and it must outlive the worker.
    [[nodiscard]] static std::expected<SongWorker, std::string>
    start(audio::AudioPath& audio, pal::CdmHost cdm, SongWorkerOptions options);

    SongWorker(SongWorker&&) noexcept;
    SongWorker& operator=(SongWorker&&) noexcept;
    SongWorker(const SongWorker&) = delete;
    SongWorker& operator=(const SongWorker&) = delete;
    ~SongWorker();

    // The tokens are moved from, and wiped. An empty developer token forgets it.
    void set_developer_token(std::string&& token);
    [[nodiscard]] bool has_developer_token() const;
    // Empty: signed out. A song waits until this is called once.
    void set_user_token(std::string&& token);

    // Plays that song from its start, in place of the one before. The song before writes nothing
    // after this returns.
    void load(std::uint64_t song_id, std::uint64_t load);
    // Only Stopped matters here: the song goes back to its start. The AudioPath takes nothing
    // while it isn't Playing.
    void set_state(common::PlaybackState state);

    // For take_events(), with the song's own.
    void push(PageEvent event);
    [[nodiscard]] std::vector<PageEvent> take_events();

  private:
    struct State;
    explicit SongWorker(std::unique_ptr<State> state) noexcept;

    std::unique_ptr<State> state_;
};

} // namespace am::daemon
