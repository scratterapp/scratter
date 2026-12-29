#include "daemon/control_server.hpp"

#include "common/app_name.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <utility>

namespace am::daemon {

using common::CommandResultBody;
using common::CommandStatus;
using common::FrameHeader;
using common::Opcode;
using common::PlaybackState;

ControlServer::ControlServer(pal::IpcListener listener, audio::AudioPath& audio,
                             std::function<void()> on_change, TrackHooks tracks, AuthHooks auth,
                             QuitHooks quitting)
    : listener_(std::move(listener)), audio_(audio), on_change_(std::move(on_change)),
      tracks_(std::move(tracks)), auth_(std::move(auth)), quitting_(std::move(quitting)),
      receive_buffer_(common::kMaxFrameBytes) {
    listener_.set_accept_callback([this] { accept_clients(); });
}

void ControlServer::accept_clients() {
    for (;;) {
        auto accepted = listener_.accept();
        if (!accepted) {
            if (accepted.error() == std::errc::permission_denied) {
                std::fprintf(stderr, "turned away a client running as another user\n");
                continue;
            }
            std::fprintf(stderr, "accepting a client failed: %s\n",
                         accepted.error().message().c_str());
            return;
        }
        if (!*accepted) {
            return;
        }
        auto client = std::make_unique<Client>(std::move(**accepted));
        client->id = next_client_id_++;
        Client* raw = client.get();
        raw->channel.set_readable_callback([this, raw] {
            read_from(*raw);
            remove_closed_clients(); // May destroy *raw; nothing touches it after this.
        });
        clients_.push_back(std::move(client));
    }
}

void ControlServer::read_from(Client& client) {
    while (!client.closed) {
        auto received = client.channel.receive(receive_buffer_);
        if (!received) {
            std::fprintf(stderr, "%s: receive failed: %s\n", client.name.c_str(),
                         received.error().message().c_str());
            client.closed = true;
            return;
        }
        if (received->status == pal::IoStatus::WouldBlock) {
            return;
        }
        if (received->status == pal::IoStatus::PeerClosed) {
            std::fprintf(stderr, "%s disconnected\n", client.name.c_str());
            client.closed = true;
            return;
        }

        const std::span<const std::byte> frame(receive_buffer_.data(), received->bytes);
        auto header = common::validate_frame(frame);
        if (!header) {
            // Not our protocol or damaged: hang up.
            std::fprintf(stderr, "%s sent a broken frame (error %d), disconnecting\n",
                         client.name.c_str(), static_cast<int>(header.error()));
            client.closed = true;
            return;
        }
        handle(client, *header, frame.subspan(common::kFrameHeaderBytes));
    }
}

void ControlServer::handle(Client& client, const FrameHeader& header,
                           std::span<const std::byte> payload) {
    switch (header.opcode) {
    case Opcode::HelloReq: {
        const auto hello = common::decode_body<common::HelloBody>(payload);
        if (!hello) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        if (quit_told_) {
            client.closed = true;
            return;
        }
        client.name = common::peer_name(*hello);
        client.greeted = true;
        std::fprintf(stderr, "%s connected\n", client.name.c_str());
        const auto ack = common::encode_message(
            next_header(Opcode::HelloAck),
            common::HelloBody{.name = common::make_peer_name(common::kDaemonName)});
        send(client, ack);
        send_state(client);
        send_track(client);
        send_queue_status(client);
        send_equalizer(client);
        send_problem(client);
        send_auth(client);
        return;
    }
    case Opcode::Ping: {
        if (!common::expect_no_body(payload)) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        FrameHeader pong = next_header(Opcode::Pong);
        pong.seq_id = header.seq_id;
        send(client, common::encode_header(pong));
        return;
    }
    case Opcode::PlayReq:
    case Opcode::PauseReq:
    case Opcode::StopReq: {
        if (!common::expect_no_body(payload)) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        const PlaybackState wanted = header.opcode == Opcode::PlayReq    ? PlaybackState::Playing
                                     : header.opcode == Opcode::PauseReq ? PlaybackState::Paused
                                                                         : PlaybackState::Stopped;
        const bool changed = tracks_.set_state(wanted);
        if (changed) {
            on_change_(); // Before the ack, so the telemetry page is current when it arrives.
        }
        reply(client, header, CommandStatus::Ok);
        if (changed) {
            broadcast_state();
        }
        return;
    }
    case Opcode::SetVolumeReq: {
        const auto body = common::decode_body<common::SetVolumeBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        const bool changed = audio_.volume() != body->volume_percent;
        audio_.set_volume(body->volume_percent);
        if (changed) {
            on_change_();
        }
        reply(client, header, CommandStatus::Ok);
        if (changed) {
            broadcast_state();
        }
        return;
    }
    case Opcode::SetRepeatModeReq: {
        const auto body = common::decode_body<common::SetRepeatModeBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        const bool changed = tracks_.set_repeat(body->mode);
        if (changed) {
            on_change_();
        }
        reply(client, header, CommandStatus::Ok);
        if (changed) {
            broadcast_state();
        }
        return;
    }
    case Opcode::SetAutoplayReq: {
        const auto body = common::decode_body<common::SetAutoplayBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest); // wrong size, or not 0 or 1
            return;
        }
        const bool changed = tracks_.set_autoplay(body->on == 1);
        if (changed) {
            on_change_(); // it isn't on the telemetry page, but a tick may have songs to ask for
        }
        reply(client, header, CommandStatus::Ok);
        if (changed) {
            broadcast_state();
        }
        return;
    }
    case Opcode::SetEqualizerReq: {
        const auto body = common::decode_body<common::EqualizerBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest); // wrong size, or a gain past 12 dB
            return;
        }
        const common::EqualizerBody before = equalizer_;
        set_equalizer(*body);
        reply(client, header, CommandStatus::Ok);
        if (equalizer_ != before) {
            for (auto& each : clients_) {
                if (!each->closed) {
                    send_equalizer(*each);
                }
            }
        }
        return;
    }
    case Opcode::LoadTrackReq: {
        const auto body = common::decode_body<common::LoadTrackBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        const CommandStatus status = tracks_.load(*body);
        reply(client, header, status);
        if (status == CommandStatus::Ok) {
            broadcast_queue();
        }
        return;
    }
    case Opcode::QueueReplaceReq:
    case Opcode::QueueAppendReq: {
        const auto list = common::decode_queue_list(header.opcode, payload);
        if (!list) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        const CommandStatus status = header.opcode == Opcode::QueueReplaceReq
                                         ? tracks_.replace(*list)
                                         : tracks_.append(list->items);
        reply(client, header, status);
        if (status == CommandStatus::Ok) {
            broadcast_queue();
        }
        return;
    }
    case Opcode::QueuePlayNextReq: {
        const auto list = common::decode_queue_list(header.opcode, payload);
        if (!list) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        edit_queue(client, header, [&] { return tracks_.play_next(list->items); });
        return;
    }
    case Opcode::QueueRemoveReq: {
        const auto body = common::decode_body<common::QueueRemoveBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest); // wrong size, or no queue is so long
            return;
        }
        edit_queue(client, header, [&] { return tracks_.remove(*body); });
        return;
    }
    case Opcode::QueueMoveReq: {
        const auto body = common::decode_body<common::QueueMoveBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        edit_queue(client, header, [&] { return tracks_.move(*body); });
        return;
    }
    case Opcode::QueueClearReq:
        edit_queue(client, header, [&] {
            tracks_.clear_queue();
            return CommandStatus::Ok;
        });
        return;
    case Opcode::PlayStationReq: {
        const auto body = common::decode_body<common::PlayStationBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest); // wrong size, or not a station's id
            return;
        }
        // Tells the asker before this one, if it's still waiting, that it failed.
        const CommandStatus status = tracks_.play_station(common::station_id(*body));
        reply(client, header, status);
        if (status == CommandStatus::Ok) {
            station_asker_ = {.client = client.id, .seq_id = header.seq_id};
        }
        return;
    }
    case Opcode::QueuePlayItemReq: {
        const auto body = common::decode_body<common::QueuePlayItemBody>(payload);
        // main() broadcasts the TrackChangedEvent once the switch is done.
        reply(client, header, body ? tracks_.play_item(*body) : CommandStatus::BadRequest);
        return;
    }
    case Opcode::QueueShuffleReq: {
        const auto body = common::decode_body<common::QueueShuffleBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest); // wrong size, or not 0 or 1
            return;
        }
        const bool changed = tracks_.set_shuffle(body->on == 1);
        if (changed) {
            on_change_();
        }
        reply(client, header, CommandStatus::Ok);
        if (changed) {
            broadcast_state();
            broadcast_queue();
        }
        return;
    }
    case Opcode::NextTrackReq:
    case Opcode::PreviousTrackReq: {
        if (!common::expect_no_body(payload)) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        if (header.opcode == Opcode::PreviousTrackReq) {
            reply(client, header, tracks_.previous());
            return;
        }
        const TrackHooks::NextAnswer next = tracks_.next();
        if (next.stopped) {
            on_change_();
        }
        reply(client, header, next.status);
        if (next.stopped) {
            broadcast_state();
        } else if (next.at_end) {
            // The asker waits for a state after its Next's ack, as after a switch (amctl does).
            send_state(client);
        }
        return;
    }
    case Opcode::QueueGetReq: {
        if (!common::expect_no_body(payload)) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        reply(client, header, CommandStatus::Ok);
        send_queue_list(client);
        return;
    }
    case Opcode::SeekReq: {
        const auto body = common::decode_body<common::SeekBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        reply(client, header,
              tracks_.seek(
                  std::chrono::microseconds{static_cast<std::int64_t>(body->position_micros)}));
        return;
    }
    case Opcode::AuthEscalationReq: {
        const auto body = common::decode_body<common::AuthEscalationBody>(payload);
        if (!body) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        const AuthAnswer answer = auth_.request(body->action, client.id);
        reply(client, header, answer.status);
        if (answer.status == CommandStatus::Ok && answer.answer_now) {
            send_auth(client);
        }
        return;
    }
    case Opcode::QuitReq:
        if (!common::expect_no_body(payload)) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        reply(client, header, CommandStatus::Ok);
        quitting_.quit();
        return;
    case Opcode::WindowClosingReq: {
        if (!common::expect_no_body(payload)) {
            reply(client, header, CommandStatus::BadRequest);
            return;
        }
        // Before the reply, which finds out that a window which didn't wait is gone.
        const bool was_open = is_open_window(client);
        client.window_closing = was_open;
        reply(client, header, CommandStatus::Ok);
        if (was_open && window_count() == 0) {
            quitting_.last_window_closed();
        }
        return;
    }
    default:
        reply(client, header, CommandStatus::NotSupported);
        return;
    }
}

void ControlServer::edit_queue(Client& client, const FrameHeader& request,
                               const std::function<CommandStatus()>& edit) {
    const PlaybackState state = tracks_.state();
    const std::uint32_t revision = tracks_.queue().revision;
    const CommandStatus status = edit();
    // Removing the last item stops, published like a StopReq.
    const bool stopped =
        state != PlaybackState::Stopped && tracks_.state() == PlaybackState::Stopped;
    if (stopped) {
        on_change_();
    }
    reply(client, request, status);
    if (stopped) {
        broadcast_state();
    }
    if (tracks_.queue().revision != revision) { // not a move to where it was
        broadcast_queue();
    }
}

void ControlServer::reply(Client& client, const FrameHeader& request, CommandStatus status) {
    const auto frame = common::encode_message(
        next_header(status == CommandStatus::Ok ? Opcode::CommandAck : Opcode::CommandNak),
        CommandResultBody{.request_seq_id = request.seq_id,
                          .request_opcode = request.opcode,
                          .status = status,
                          .reserved = {}});
    send(client, frame);
}

void ControlServer::send_state(Client& client) {
    // The state a switch or a seek under way ends in, not the audio path's,
    // which it holds at Stopped or Paused until it's done.
    const auto frame = common::encode_message(
        next_header(Opcode::PlaybackStateEvent),
        common::PlaybackStateBody{
            .position_micros = audio_.position_micros(),
            .state = tracks_.state(),
            .volume_percent = audio_.volume(),
            .repeat_mode = tracks_.repeat(),
            .shuffle = static_cast<std::uint8_t>(tracks_.shuffled() ? 1 : 0),
            .autoplay = tracks_.autoplay() ? common::AutoplayState::On : common::AutoplayState::Off,
            .reserved = {},
        });
    send(client, frame);
}

void ControlServer::send_track(Client& client) {
    send(client, common::encode_message(next_header(Opcode::TrackChangedEvent), tracks_.current()));
}

void ControlServer::send_queue_status(Client& client) {
    const QueueView view = tracks_.queue();
    send(client, common::encode_message(
                     next_header(Opcode::QueueChangedEvent),
                     common::QueueStatusBody{.count = static_cast<std::uint32_t>(view.items.size()),
                                             .revision = view.revision,
                                             .reserved = {}}));
}

void ControlServer::send_queue_list(Client& client) {
    const QueueView view = tracks_.queue();
    const auto frame = common::encode_queue_message(next_header(Opcode::QueueListEvent),
                                                    view.current_index, view.items, view.revision);
    if (!frame) {
        std::fprintf(stderr, "the play queue can't be sent (error %d)\n",
                     static_cast<int>(frame.error()));
        return;
    }
    send(client, *frame);
}

void ControlServer::broadcast_queue() {
    for (auto& client : clients_) {
        if (!client->closed) {
            send_queue_status(*client);
        }
    }
}

void ControlServer::send_auth(Client& client) {
    send(client, common::encode_message(next_header(Opcode::AuthStatusEvent), auth_.current()));
}

void ControlServer::send_problem(Client& client) {
    send(client, common::encode_message(
                     next_header(Opcode::PlaybackProblemEvent),
                     common::PlaybackProblemBody{.problem = tracks_.problem(), .reserved = {}}));
}

void ControlServer::send_equalizer(Client& client) {
    send(client, common::encode_message(next_header(Opcode::EqualizerEvent), equalizer_));
}

void ControlServer::set_equalizer(const common::EqualizerBody& wanted) {
    static_assert(common::kEqualizerBands == audio::kEqualizerBands);
    static_assert(common::kMaxEqualizerGain == audio::kEqualizerMaxDb * 10.0);
    equalizer_ = {.on = wanted.on, .reserved = 0, .gains = wanted.gains, .reserved_tail = {}};
    std::optional<std::array<double, audio::kEqualizerBands>> gains_db;
    if (equalizer_.on != 0) {
        std::ranges::transform(equalizer_.gains, gains_db.emplace().begin(),
                               [](std::int16_t tenths) { return tenths / 10.0; });
    }
    audio_.set_equalizer(gains_db);
}

void ControlServer::broadcast_auth() {
    for (auto& client : clients_) {
        if (!client->closed) {
            send_auth(*client);
        }
    }
}

void ControlServer::broadcast_problem() {
    for (auto& client : clients_) {
        if (!client->closed) {
            send_problem(*client);
        }
    }
}

void ControlServer::broadcast_track() {
    for (auto& client : clients_) {
        if (!client->closed) {
            send_track(*client);
        }
    }
}

void ControlServer::broadcast_state() {
    for (auto& client : clients_) {
        if (!client->closed) {
            send_state(*client);
        }
    }
}

int ControlServer::raise_windows() {
    int raised = 0;
    for (auto& client : clients_) {
        if (!is_open_window(*client)) {
            continue;
        }
        send(*client, common::encode_header(next_header(Opcode::RaiseWindowEvent)));
        if (!client->closed) {
            ++raised;
        }
    }
    return raised;
}

void ControlServer::broadcast_quit() {
    quit_told_ = true;
    for (auto& client : clients_) {
        if (!client->closed && client->greeted) {
            send(*client, common::encode_header(next_header(Opcode::QuitEvent)));
        }
    }
}

bool ControlServer::send_sign_in_page(ClientId asker, std::string_view url) {
    const auto body = common::make_sign_in_page(url);
    if (!body) {
        std::fprintf(stderr, "the sign-in page's address isn't one a client may open; not sent\n");
        return false;
    }
    Client* client = find_client(asker);
    if (client == nullptr) {
        return false;
    }
    // Clients look for the address only once they've heard SigningIn, and the daemon may not have
    // told them yet: the page can be ready in the pass that answered them (#849).
    send_auth(*client);
    send(*client, common::encode_message(next_header(Opcode::SignInPageEvent), *body));
    return !client->closed;
}

void ControlServer::station_result(CommandStatus status) {
    const auto asker = std::exchange(station_asker_, std::nullopt);
    Client* client = asker ? find_client(asker->client) : nullptr;
    if (client == nullptr) {
        return;
    }
    send(*client, common::encode_message(next_header(Opcode::StationResultEvent),
                                         CommandResultBody{.request_seq_id = asker->seq_id,
                                                           .request_opcode = Opcode::PlayStationReq,
                                                           .status = status,
                                                           .reserved = {}}));
}

ControlServer::Client* ControlServer::find_client(ClientId id) {
    const auto client = std::ranges::find_if(
        clients_, [&](const auto& each) { return each->id == id && !each->closed; });
    return client != clients_.end() ? client->get() : nullptr;
}

int ControlServer::window_count() const {
    return static_cast<int>(std::ranges::count_if(
        clients_, [](const auto& client) { return is_open_window(*client); }));
}

bool ControlServer::is_open_window(const Client& client) {
    return !client.closed && !client.window_closing && client.name == common::kWindowPeerName;
}

void ControlServer::send(Client& client, std::span<const std::byte> frame) {
    if (client.closed) {
        return;
    }
    auto sent = client.channel.send(frame);
    if (!sent) {
        std::fprintf(stderr, "%s: send failed: %s\n", client.name.c_str(),
                     sent.error().message().c_str());
        client.closed = true;
    } else if (*sent == pal::IoStatus::WouldBlock) {
        std::fprintf(stderr, "%s isn't reading its messages, disconnecting\n", client.name.c_str());
        client.closed = true;
    } else if (*sent == pal::IoStatus::PeerClosed) {
        client.closed = true;
    }
}

void ControlServer::remove_closed_clients() {
    std::erase_if(clients_, [](const auto& client) { return client->closed; });
}

FrameHeader ControlServer::next_header(Opcode opcode) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return FrameHeader{.magic = 0,
                       .payload_bytes = 0,
                       .seq_id = next_seq_id_++,
                       .timestamp_ns = static_cast<std::uint64_t>(
                           std::chrono::duration_cast<std::chrono::nanoseconds>(now).count()),
                       .version = 0,
                       .opcode = opcode,
                       .flags = 0,
                       .header_crc32c = 0};
}

} // namespace am::daemon
