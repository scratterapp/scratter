#pragma once

// IPC frame format, spec 3.2.1.

#include "common/crc32c.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <type_traits>

namespace am::common {

static_assert(std::endian::native == std::endian::little,
              "the wire format assumes a little-endian CPU");

// "AMP2" in a hex dump.
inline constexpr std::uint32_t kProtocolMagic = 0x32504D41;
inline constexpr std::uint16_t kProtocolVersion = 0x0003;

inline constexpr std::size_t kFrameHeaderBytes = 32;
inline constexpr std::uint32_t kMaxPayloadBytes = 65536;
inline constexpr std::size_t kMaxFrameBytes = kFrameHeaderBytes + kMaxPayloadBytes;

inline constexpr std::uint8_t kFlagAckRequired = 1U << 0U;
inline constexpr std::uint8_t kFlagError = 1U << 1U;
static_assert(kFlagAckRequired == 0x01 && kFlagError == 0x02);

enum class Opcode : std::uint8_t {
    // Lifecycle and handshake (0x01 - 0x0F)
    HelloReq = 0x01,
    HelloAck = 0x02,
    Ping = 0x03,
    Pong = 0x04,
    AuthEscalationReq = 0x05,
    AuthStatusEvent = 0x06,
    QuitReq = 0x07,
    WindowClosingReq = 0x08,

    // Playback transport control (0x10 - 0x1F)
    LoadTrackReq = 0x10,
    PlayReq = 0x11,
    PauseReq = 0x12,
    StopReq = 0x13,
    SeekReq = 0x14,
    SetVolumeReq = 0x15,
    SetAudioModeReq = 0x16,
    NextTrackReq = 0x17,
    PreviousTrackReq = 0x18,
    SetRepeatModeReq = 0x19,
    SetEqualizerReq = 0x1A,
    SetAutoplayReq = 0x1B,
    PlayStationReq = 0x1C,

    // Queue mutation (0x20 - 0x2F)
    QueueReplaceReq = 0x20,
    QueueAppendReq = 0x21,
    QueueRemoveReq = 0x22,
    QueueShuffleReq = 0x23,
    QueueGetReq = 0x24,
    QueuePlayNextReq = 0x25,
    QueueMoveReq = 0x26,
    QueuePlayItemReq = 0x27,
    QueueClearReq = 0x28,

    // Asynchronous daemon events (0x80 - 0xFF)
    CommandAck = 0x80,
    CommandNak = 0x81,
    TrackChangedEvent = 0x82,
    PlaybackProblemEvent = 0x83,
    PlaybackStateEvent = 0x84,
    RaiseWindowEvent = 0x85,
    QueueChangedEvent = 0x86,
    QueueListEvent = 0x87,
    SignInPageEvent = 0x88,
    EqualizerEvent = 0x89,
    StationResultEvent = 0x8A,
    QuitEvent = 0x8B,
};

[[nodiscard]] constexpr bool is_known_opcode(Opcode opcode) noexcept {
    switch (opcode) {
    case Opcode::HelloReq:
    case Opcode::HelloAck:
    case Opcode::Ping:
    case Opcode::Pong:
    case Opcode::AuthEscalationReq:
    case Opcode::AuthStatusEvent:
    case Opcode::QuitReq:
    case Opcode::WindowClosingReq:
    case Opcode::LoadTrackReq:
    case Opcode::PlayReq:
    case Opcode::PauseReq:
    case Opcode::StopReq:
    case Opcode::SeekReq:
    case Opcode::SetVolumeReq:
    case Opcode::SetAudioModeReq:
    case Opcode::NextTrackReq:
    case Opcode::PreviousTrackReq:
    case Opcode::SetRepeatModeReq:
    case Opcode::SetEqualizerReq:
    case Opcode::SetAutoplayReq:
    case Opcode::PlayStationReq:
    case Opcode::QueueReplaceReq:
    case Opcode::QueueAppendReq:
    case Opcode::QueueRemoveReq:
    case Opcode::QueueShuffleReq:
    case Opcode::QueueGetReq:
    case Opcode::QueuePlayNextReq:
    case Opcode::QueueMoveReq:
    case Opcode::QueuePlayItemReq:
    case Opcode::QueueClearReq:
    case Opcode::CommandAck:
    case Opcode::CommandNak:
    case Opcode::TrackChangedEvent:
    case Opcode::PlaybackProblemEvent:
    case Opcode::PlaybackStateEvent:
    case Opcode::RaiseWindowEvent:
    case Opcode::QueueChangedEvent:
    case Opcode::QueueListEvent:
    case Opcode::SignInPageEvent:
    case Opcode::EqualizerEvent:
    case Opcode::StationResultEvent:
    case Opcode::QuitEvent:
        return true;
    }
    return false;
}

// No #pragma pack: packed structs cause unaligned loads.
struct alignas(8) FrameHeader {
    std::uint32_t magic;
    std::uint32_t payload_bytes;
    std::uint64_t seq_id;
    std::uint64_t timestamp_ns;
    std::uint16_t version;
    Opcode opcode;
    std::uint8_t flags;
    std::uint32_t header_crc32c;
};

static_assert(sizeof(FrameHeader) == kFrameHeaderBytes, "FrameHeader must be 32 bytes");
static_assert(alignof(FrameHeader) == 8, "FrameHeader must be 8-byte aligned");
static_assert(std::is_trivially_copyable_v<FrameHeader>, "FrameHeader must be trivially copyable");
static_assert(std::has_unique_object_representations_v<FrameHeader>,
              "FrameHeader must have no padding");
static_assert(offsetof(FrameHeader, header_crc32c) == 0x1C, "the CRC must be the last 4 bytes");

using FrameHeaderBytes = std::array<std::byte, kFrameHeaderBytes>;

enum class FrameError : std::uint8_t {
    TooShort,
    BadMagic,
    BadChecksum,
    BadVersion,
    UnknownOpcode,
    PayloadTooLarge,
    PayloadSizeMismatch,
};

[[nodiscard]] inline std::uint32_t header_checksum(const FrameHeaderBytes& bytes) noexcept {
    return crc32c(std::span(bytes).first<offsetof(FrameHeader, header_crc32c)>());
}

// Overwrites magic, version and header_crc32c.
[[nodiscard]] inline FrameHeaderBytes encode_header(FrameHeader header) noexcept {
    header.magic = kProtocolMagic;
    header.version = kProtocolVersion;
    header.header_crc32c = 0;
    header.header_crc32c = header_checksum(std::bit_cast<FrameHeaderBytes>(header));
    return std::bit_cast<FrameHeaderBytes>(header);
}

// The checksum is checked early so later checks only see undamaged fields.
[[nodiscard]] inline std::expected<FrameHeader, FrameError>
validate_header(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() < kFrameHeaderBytes) {
        return std::unexpected(FrameError::TooShort);
    }

    FrameHeaderBytes raw;
    std::memcpy(raw.data(), bytes.data(), kFrameHeaderBytes);
    const auto header = std::bit_cast<FrameHeader>(raw);

    if (header.magic != kProtocolMagic) {
        return std::unexpected(FrameError::BadMagic);
    }
    if (header.header_crc32c != header_checksum(raw)) {
        return std::unexpected(FrameError::BadChecksum);
    }
    if (header.version != kProtocolVersion) {
        return std::unexpected(FrameError::BadVersion);
    }
    if (!is_known_opcode(header.opcode)) {
        return std::unexpected(FrameError::UnknownOpcode);
    }
    if (header.payload_bytes > kMaxPayloadBytes) {
        return std::unexpected(FrameError::PayloadTooLarge);
    }
    return header;
}

[[nodiscard]] inline std::expected<FrameHeader, FrameError>
validate_frame(std::span<const std::byte> bytes) noexcept {
    auto header = validate_header(bytes);
    if (header && bytes.size() != kFrameHeaderBytes + header->payload_bytes) {
        return std::unexpected(FrameError::PayloadSizeMismatch);
    }
    return header;
}

} // namespace am::common
