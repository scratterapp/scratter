#pragma once

// The daemon's side of the control IPC (the answer to each message is in spec 3.2.1's table).
// `on_change` runs before the CommandAck so the telemetry page is current.
// Everything runs on the reactor thread. A client that stops reading is disconnected, not queued
// for.

#include "common/ipc_messages.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "ipc_channel.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::daemon {

struct QueueView {
    std::size_t current_index = 0;
    std::span<const common::QueueItem> items;
    std::uint32_t revision = 0;
};

// Every hook returning CommandStatus changes nothing unless it returns Ok.
struct TrackHooks {
    std::function<bool(common::PlaybackState)> set_state;
    // The state being headed for, not the audio path's, which is held during a switch or seek.
    std::function<common::PlaybackState()> state;
    std::function<common::CommandStatus(const common::LoadTrackBody&)> load;
    std::function<common::TrackChangedBody()> current;
    std::function<common::CommandStatus(std::chrono::microseconds)> seek;
    std::function<common::CommandStatus(const common::QueueList&)> replace;
    std::function<common::CommandStatus(std::span<const common::QueueItem>)> append;
    // `remove` can change the play state too: removing the last item stops.
    std::function<common::CommandStatus(std::span<const common::QueueItem>)> play_next;
    std::function<common::CommandStatus(const common::QueueRemoveBody&)> remove;
    std::function<common::CommandStatus(const common::QueueMoveBody&)> move;
    std::function<void()> clear_queue;
    // Ok when Apple is being asked for its songs; station_result() says how that ended.
    std::function<common::CommandStatus(std::string_view id)> play_station;
    std::function<common::CommandStatus(const common::QueuePlayItemBody&)> play_item;
    struct NextAnswer {
        common::CommandStatus status = common::CommandStatus::Ok;
        bool at_end = false;
        bool stopped = false;
    };
    std::function<NextAnswer()> next;
    std::function<common::CommandStatus()> previous;
    std::function<bool(common::RepeatMode)> set_repeat;
    std::function<common::RepeatMode()> repeat;
    std::function<bool(bool)> set_autoplay;
    std::function<bool()> autoplay;
    std::function<bool(bool)> set_shuffle;
    std::function<bool()> shuffled;
    std::function<QueueView()> queue;
    std::function<common::PlaybackProblem()> problem;
};

struct AuthAnswer {
    common::CommandStatus status = common::CommandStatus::Ok;
    // True when nothing was started, so the asker gets the state right after the ack.
    bool answer_now = false;
};

// Never 0 and never reused.
using ClientId = std::uint64_t;

struct AuthHooks {
    std::function<AuthAnswer(common::AuthAction, ClientId asker)> request;
    std::function<common::AuthStatusBody()> current;
};

struct QuitHooks {
    std::function<void()> quit;
    std::function<void()> last_window_closed;
};

class ControlServer {
  public:
    // main() opens the listener first: address_in_use means another daemon is running.
    ControlServer(pal::IpcListener listener, audio::AudioPath& audio,
                  std::function<void()> on_change, TrackHooks tracks, AuthHooks auth,
                  QuitHooks quitting);

    // Its callbacks point back at this object.
    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;
    ~ControlServer() = default;

    void broadcast_state();

    void broadcast_track();

    // Only the revision is broadcast: whole queues could fill a slow client's pipe, which counts as
    // stuck.
    void broadcast_queue();

    void broadcast_auth();

    // How the last PlayStationReq that got an Ack ended, for its asker only.
    void station_result(common::CommandStatus status);

    void broadcast_problem();

    // Tells no client: main() calls it before any connects.
    void set_equalizer(const common::EqualizerBody& wanted);
    [[nodiscard]] const common::EqualizerBody& equalizer() const { return equalizer_; }

    int raise_windows();

    // Tells every client that has said hello, and answers no more hellos: a window opened just now
    // starts a daemon of its own instead of showing that this one stopped.
    void broadcast_quit();

    bool send_sign_in_page(ClientId asker, std::string_view url);

    // Windows still open for their user.
    [[nodiscard]] int window_count() const;

  private:
    struct Client {
        pal::IpcChannel channel;
        ClientId id = 0;
        std::string name = "a client (no hello yet)";
        bool greeted = false; // sent its HelloReq
        bool closed = false;
        bool window_closing = false; // still connected, but its user closed it
    };

    [[nodiscard]] static bool is_open_window(const Client& client);
    void accept_clients();
    void read_from(Client& client);
    void handle(Client& client, const common::FrameHeader& header,
                std::span<const std::byte> payload);
    // Runs a request that edits the queue, answers it, and tells everyone
    // what it changed.
    void edit_queue(Client& client, const common::FrameHeader& request,
                    const std::function<common::CommandStatus()>& edit);

    void reply(Client& client, const common::FrameHeader& request, common::CommandStatus status);
    void send_state(Client& client);
    void send_track(Client& client);
    void send_queue_status(Client& client);
    void send_queue_list(Client& client);
    void send_auth(Client& client);
    void send_problem(Client& client);
    void send_equalizer(Client& client);
    void send(Client& client, std::span<const std::byte> frame);
    void remove_closed_clients();
    [[nodiscard]] Client* find_client(ClientId id);

    common::FrameHeader next_header(common::Opcode opcode);

    pal::IpcListener listener_;
    audio::AudioPath& audio_;
    common::EqualizerBody equalizer_{}; // what audio_ plays with; it can't be asked
    std::function<void()> on_change_;
    TrackHooks tracks_;
    AuthHooks auth_;
    QuitHooks quitting_;
    bool quit_told_ = false;
    // unique_ptr because each readable callback holds a pointer to its Client.
    std::vector<std::unique_ptr<Client>> clients_;
    std::vector<std::byte> receive_buffer_;
    std::uint64_t next_seq_id_ = 1;
    ClientId next_client_id_ = 1;
    struct StationAsker {
        ClientId client;
        std::uint64_t seq_id;
    };
    std::optional<StationAsker> station_asker_;
};

} // namespace am::daemon
