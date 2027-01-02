#pragma once

// Reads a song's AAC from memory with FFmpeg (#187). Only with AM_WITH_NATIVE_PLAYER.
//
// A preview is a plain MP4 file in one piece.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace am::daemon {

enum class SongError : std::uint8_t {
    Damaged, // not a song this reads
};

struct SongPacket {
    std::vector<std::byte> data; // one AAC frame
    // Both in samples at the song's rate. 0 is the first sample to hear, and what's before it is
    // the encoder's silence.
    std::int64_t time = 0;
    std::int64_t length = 0;
};

struct SongPart {
    std::vector<std::byte> config; // the AudioSpecificConfig the decoder needs
    std::vector<SongPacket> packets;
    std::uint32_t sample_rate_hz = 0;
};

// The packets of a plain file. `head` is all of it.
[[nodiscard]] std::expected<SongPart, SongError> read_part(std::span<const std::byte> head);

} // namespace am::daemon
