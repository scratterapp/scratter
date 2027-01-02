#pragma once

// Decodes a song's AAC with FFmpeg into stereo samples at the sink's rate, as
// AudioPath::write_planar() takes them (#187). Only with AM_WITH_NATIVE_PLAYER.

#include "daemon/native_player/song_reader.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace am::daemon {

// Puts the unlocked bytes of `sample`, which is locked, into `clear`, which is as long as
// sample.data. False if it can't.
using Unlock = std::function<bool(const SongPacket& sample, std::span<std::byte> clear)>;

// Planar stereo.
struct Pcm {
    std::vector<float> left;
    std::vector<float> right;
};

class AacDecoder {
  public:
    // For the song that `first` is a part of. It starts at the song's start.
    [[nodiscard]] static std::expected<AacDecoder, SongError>
    create(const SongPart& first, std::uint32_t sink_rate_hz, Unlock unlock);

    AacDecoder(AacDecoder&&) noexcept;
    AacDecoder& operator=(AacDecoder&&) noexcept;
    AacDecoder(const AacDecoder&) = delete;
    AacDecoder& operator=(const AacDecoder&) = delete;
    ~AacDecoder();

    // What comes out next starts at `position` in the song. Give it the packets from the part of
    // the file that holds the returned time, or from an earlier one, and on from there. The time
    // is a little before `position`: AAC needs the packet before to sound right.
    [[nodiscard]] std::chrono::microseconds seek(std::chrono::microseconds position);

    // Adds the packet's sound to `out`. A packet before the position adds none.
    [[nodiscard]] std::expected<void, SongError> decode(const SongPacket& packet, Pcm& out);

    // Adds the last bit of sound that changing the rate holds back. After the song's last packet.
    [[nodiscard]] std::expected<void, SongError> finish(Pcm& out);

  private:
    struct State;
    explicit AacDecoder(std::unique_ptr<State> state);

    std::unique_ptr<State> state_;
};

} // namespace am::daemon
