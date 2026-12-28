// Long run: ./build/linux-fuzz/tests/fuzz_ipc_framing -runs=10000000

#include "common/ipc_messages.hpp"
#include "common/ipc_protocol.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>

namespace {

using namespace am::common;

void check_round_trip(std::span<const std::byte> input, const FrameHeader& header) {
    const FrameHeaderBytes again = encode_header(header);
    if (std::memcmp(again.data(), input.data(), kFrameHeaderBytes) != 0) {
        std::abort();
    }
}

template <WireBody Body> void check_body(std::span<const std::byte> payload) {
    const auto body = decode_body<Body>(payload);
    if (!body) {
        return;
    }
    const auto again = std::bit_cast<std::array<std::byte, sizeof(Body)>>(*body);
    if (std::memcmp(again.data(), payload.data(), sizeof(Body)) != 0 || !is_valid(*body)) {
        std::abort();
    }
}

void check_queue_list(Opcode opcode, std::span<const std::byte> payload) {
    const auto list = decode_queue_list(opcode, payload);
    if (!list) {
        return;
    }
    if (list->items.empty()) {
        if (opcode != Opcode::QueueListEvent || list->current_index != kNoQueueIndex) {
            std::abort();
        }
    } else if (list->items.size() > kMaxQueueItems || list->current_index >= list->items.size()) {
        std::abort();
    }
    const FrameHeader header{.magic = 0,
                             .payload_bytes = 0,
                             .seq_id = 0,
                             .timestamp_ns = 0,
                             .version = 0,
                             .opcode = opcode,
                             .flags = 0,
                             .header_crc32c = 0};
    const auto again =
        encode_queue_message(header, list->current_index, list->items, list->revision);
    if (!again || again->size() != kFrameHeaderBytes + payload.size() ||
        std::memcmp(again->data() + kFrameHeaderBytes, payload.data(),
                    offsetof(QueueListHead, reserved)) != 0 ||
        (payload.size() > sizeof(QueueListHead) &&
         std::memcmp(again->data() + kFrameHeaderBytes + sizeof(QueueListHead),
                     payload.data() + sizeof(QueueListHead),
                     payload.size() - sizeof(QueueListHead)) != 0)) {
        std::abort();
    }
}

void check_payload(Opcode opcode, std::span<const std::byte> payload) {
    switch (opcode) {
    case Opcode::HelloReq:
    case Opcode::HelloAck:
        check_body<HelloBody>(payload);
        if (const auto body = decode_body<HelloBody>(payload)) {
            if (peer_name(*body).size() > kPeerNameBytes) {
                std::abort();
            }
        }
        break;
    case Opcode::SetVolumeReq:
        check_body<SetVolumeBody>(payload);
        break;
    case Opcode::SetRepeatModeReq:
        check_body<SetRepeatModeBody>(payload);
        break;
    case Opcode::SetEqualizerReq:
    case Opcode::EqualizerEvent:
        check_body<EqualizerBody>(payload);
        break;
    case Opcode::SetAutoplayReq:
        check_body<SetAutoplayBody>(payload);
        break;
    case Opcode::PlayStationReq:
        check_body<PlayStationBody>(payload);
        if (const auto body = decode_body<PlayStationBody>(payload)) {
            if (!is_station_id(station_id(*body))) {
                std::abort();
            }
        }
        break;
    case Opcode::SeekReq:
        check_body<SeekBody>(payload);
        break;
    case Opcode::CommandAck:
    case Opcode::CommandNak:
    case Opcode::StationResultEvent:
        check_body<CommandResultBody>(payload);
        break;
    case Opcode::PlaybackStateEvent:
        check_body<PlaybackStateBody>(payload);
        break;
    case Opcode::LoadTrackReq:
        check_body<LoadTrackBody>(payload);
        break;
    case Opcode::TrackChangedEvent:
        check_body<TrackChangedBody>(payload);
        if (const auto body = decode_body<TrackChangedBody>(payload)) {
            if (track_title(*body).size() > kTrackTitleBytes ||
                track_artist(*body).size() > kTrackArtistBytes ||
                track_album(*body).size() > kTrackAlbumBytes ||
                track_artwork_url(*body).size() > kTrackArtworkUrlBytes) {
                std::abort();
            }
            if (body->source == TrackSource::None &&
                (!track_title(*body).empty() || !track_artist(*body).empty() ||
                 !track_album(*body).empty() || !track_artwork_url(*body).empty())) {
                std::abort();
            }
        }
        break;
    case Opcode::QueueReplaceReq:
    case Opcode::QueueAppendReq:
    case Opcode::QueuePlayNextReq:
    case Opcode::QueueListEvent:
        check_queue_list(opcode, payload);
        break;
    case Opcode::QueueRemoveReq:
        check_body<QueueRemoveBody>(payload);
        break;
    case Opcode::QueueMoveReq:
        check_body<QueueMoveBody>(payload);
        break;
    case Opcode::QueuePlayItemReq:
        check_body<QueuePlayItemBody>(payload);
        break;
    case Opcode::QueueShuffleReq:
        check_body<QueueShuffleBody>(payload);
        break;
    case Opcode::QueueChangedEvent:
        check_body<QueueStatusBody>(payload);
        break;
    case Opcode::AuthEscalationReq:
        check_body<AuthEscalationBody>(payload);
        break;
    case Opcode::AuthStatusEvent:
        check_body<AuthStatusBody>(payload);
        break;
    case Opcode::PlaybackProblemEvent:
        check_body<PlaybackProblemBody>(payload);
        break;
    case Opcode::SignInPageEvent:
        check_body<SignInPageBody>(payload);
        if (const auto body = decode_body<SignInPageBody>(payload)) {
            if (!is_sign_in_page_url(sign_in_page_url(*body))) {
                std::abort();
            }
        }
        break;
    case Opcode::PlayReq:
    case Opcode::PauseReq:
    case Opcode::StopReq:
    case Opcode::NextTrackReq:
    case Opcode::PreviousTrackReq:
    case Opcode::QueueGetReq:
    case Opcode::QueueClearReq:
    case Opcode::QuitReq:
    case Opcode::WindowClosingReq:
    case Opcode::QuitEvent:
        if (expect_no_body(payload).has_value() != payload.empty()) {
            std::abort();
        }
        break;
    default:
        break;
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto input = std::as_bytes(std::span(data, size));

    if (const auto header = validate_frame(input)) {
        check_round_trip(input, *header);
        check_payload(header->opcode, input.subspan(kFrameHeaderBytes));
    }

    // Random bytes rarely have a valid CRC, so also patch in magic and checksum to reach the later
    // checks.
    if (size >= kFrameHeaderBytes) {
        FrameHeaderBytes raw;
        std::memcpy(raw.data(), data, kFrameHeaderBytes);
        auto patched = std::bit_cast<FrameHeader>(raw);
        patched.magic = kProtocolMagic;
        patched.header_crc32c = header_checksum(std::bit_cast<FrameHeaderBytes>(patched));
        raw = std::bit_cast<FrameHeaderBytes>(patched);

        if (const auto header = validate_header(raw)) {
            check_round_trip(raw, *header);
        }
    }

    // Also feed bodies straight to a decoder, the first byte as the opcode.
    if (size >= 1) {
        check_payload(static_cast<Opcode>(data[0]), input.subspan(1));
    }
    return 0;
}
