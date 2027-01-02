// Reading a song's AAC from memory (daemon/native_player/song_reader.hpp).

#include "daemon/native_player/song_reader.hpp"

#include "song_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <span>

using am::daemon::read_part;
using am::daemon::SongError;
using am::daemon::SongPart;
using am::test::Bytes;

namespace {

constexpr std::size_t kSamples = 3 * 44100;

Bytes song(const am::test::SongFile& shape) {
    return am::test::make_song(shape, am::test::tone(kSamples, shape.rate, 440),
                               am::test::tone(kSamples, shape.rate, 660));
}

bool damaged(std::span<const std::byte> file) {
    const auto read = read_part(file);
    return !read && read.error() == SongError::Damaged;
}

// The packets follow each other with no hole, and end where the song does.
void check_times(const SongPart& part, std::int64_t from, std::int64_t to) {
    REQUIRE_FALSE(part.packets.empty());
    std::int64_t at = from;
    for (const auto& packet : part.packets) {
        CHECK(packet.time == at);
        at += packet.length;
    }
    CHECK(at == to);
}

} // namespace

TEST_CASE("a plain file gives its AAC packets, with the encoder's silence before 0") {
    const auto file = song({});
    const auto read = read_part(file);
    REQUIRE(read.has_value());
    CHECK(read->sample_rate_hz == 44100);
    CHECK_FALSE(read->config.empty());
    // FFmpeg's encoder adds 1024 samples, and the file says so.
    check_times(*read, -1024, kSamples);
    for (const auto& packet : read->packets) {
        CHECK_FALSE(packet.data.empty());
    }
}

TEST_CASE("bytes that aren't a song are damaged") {
    CHECK(damaged({}));
    CHECK(damaged(Bytes(4096, std::byte{0x5a})));
    CHECK(damaged(Bytes(4096, std::byte{0})));
}
