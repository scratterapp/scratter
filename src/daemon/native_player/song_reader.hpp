#pragma once

// Reads a song's AAC from memory with FFmpeg (#187). Only with AM_WITH_NATIVE_PLAYER.
//
// A song from Apple is an MP4 file in parts: a start that describes it, then parts of a few
// seconds, each read on its own. A preview is a plain file in one piece. Locked samples stay
// locked here, with what it takes to unlock them.

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

namespace am::daemon {

enum class SongError : std::uint8_t {
    Damaged, // not a song this reads, or not all of it is there
    Unlock,  // a locked sample didn't unlock
};

// The silence Apple's AAC encoder puts before a song. A song in parts that doesn't say how much
// it has loses this much.
inline constexpr std::int64_t kAppleEncoderDelay = 2112;

struct Subsample {
    std::uint32_t clear_bytes = 0;
    std::uint32_t locked_bytes = 0;
};

// How a sample is locked: CENC's "cenc" scheme, which is AES-CTR.
struct SampleLock {
    std::vector<Subsample> subsamples; // empty: all of the sample is locked
    std::array<std::byte, 16> key_id{};
    std::array<std::byte, 16> iv{};
};

struct SongPacket {
    std::vector<std::byte> data; // one AAC frame
    std::optional<SampleLock> lock;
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

// The packets of one part. `head` is the file's start, up to its first part. For a plain file,
// `head` is all of it and `part` is empty.
[[nodiscard]] std::expected<SongPart, SongError> read_part(std::span<const std::byte> head,
                                                           std::span<const std::byte> part = {});

} // namespace am::daemon
