// Reading a song's AAC from memory (daemon/native_player/song_reader.hpp).

#include "daemon/native_player/song_reader.hpp"

#include "song_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string_view>

using am::daemon::read_part;
using am::daemon::SongError;
using am::daemon::SongPart;
using am::test::Bytes;

namespace {

constexpr std::size_t kSamples = 3 * 44100;
// Where a song in parts ends when its writer doesn't say how much of the last packet of 1024
// samples is sound. FFmpeg 8's does, FFmpeg 9's doesn't.
constexpr std::size_t kInParts = (kSamples + 1023) / 1024 * 1024;

Bytes song(const am::test::SongFile& shape) {
    return am::test::make_song(shape, am::test::tone(kSamples, shape.rate, 440),
                               am::test::tone(kSamples, shape.rate, 660));
}

bool damaged(std::span<const std::byte> head, std::span<const std::byte> part = {}) {
    const auto read = read_part(head, part);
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
        CHECK_FALSE(packet.lock.has_value());
        CHECK_FALSE(packet.data.empty());
    }
}

TEST_CASE("a locked song in parts gives each part's packets with their locks") {
    const auto file = song({.locked = true, .in_parts = true});
    const auto split = am::test::split(file);
    REQUIRE(split.parts.size() >= 3);

    std::int64_t at = -1024;
    for (const auto& bytes : split.parts) {
        const auto read = read_part(split.head, bytes);
        REQUIRE(read.has_value());
        CHECK(read->sample_rate_hz == 44100);
        REQUIRE_FALSE(read->packets.empty());
        const auto end = read->packets.back().time + read->packets.back().length;
        check_times(*read, at, end);
        at = end;
        const auto& first = read->packets.front();
        REQUIRE(first.lock.has_value());
        CHECK(first.lock->key_id == am::test::counting_from(0x10));
        CHECK(first.lock->subsamples.empty());
        CHECK(first.lock->iv != read->packets.back().lock->iv);
    }
    CHECK((at == kSamples || at == kInParts));
}

TEST_CASE("a song in parts that doesn't say its silence loses what Apple's encoder adds") {
    const auto file = song({.locked = true, .in_parts = true, .edit_list = false});
    const auto split = am::test::split(file);
    REQUIRE(split.parts.size() >= 3);
    const auto first = read_part(split.head, split.parts.front());
    REQUIRE(first.has_value());
    CHECK(first->packets.front().time == -am::daemon::kAppleEncoderDelay);
    const auto second = read_part(split.head, split.parts[1]);
    REQUIRE(second.has_value());
    CHECK(second->packets.front().time ==
          first->packets.back().time + first->packets.back().length);
}

TEST_CASE("a file or a part that is cut short is damaged") {
    const auto plain = song({});
    for (std::size_t length = 0; length < plain.size(); length += 997) {
        CHECK(damaged(std::span(plain).first(length)));
    }
    CHECK(damaged(std::span(plain).first(plain.size() - 1)));

    const auto split = am::test::split(song({.locked = true, .in_parts = true}));
    REQUIRE(split.parts.size() >= 3);
    const std::span<const std::byte> head = split.head;
    const std::span<const std::byte> part = split.parts[1];
    for (std::size_t length = 1; length < part.size(); length += 499) {
        CHECK(damaged(head, part.first(length)));
    }
    CHECK(damaged(head, part.first(part.size() - 1)));
    CHECK(damaged(head.first(head.size() - 1), part));
    // The start of a song in parts has no sound of its own.
    CHECK(damaged(head));
}

TEST_CASE("bytes that aren't a song are damaged") {
    CHECK(damaged({}));
    CHECK(damaged(Bytes(4096, std::byte{0x5a})));
    CHECK(damaged(Bytes(4096, std::byte{0})));
}

TEST_CASE("a song locked in another way is damaged") {
    const auto file = song({.locked = true, .in_parts = true});
    auto split = am::test::split(file);
    REQUIRE_FALSE(split.parts.empty());
    constexpr std::string_view kOther = "cbcs";
    std::ranges::copy(std::as_bytes(std::span(kOther)),
                      split.head.begin() +
                          static_cast<std::ptrdiff_t>(am::test::find(split.head, "cenc")));
    CHECK(damaged(split.head, split.parts.front()));
}

TEST_CASE("a part that says a time no song has is damaged") {
    const auto split = am::test::split(song({.locked = true, .in_parts = true}));
    REQUIRE(split.parts.size() >= 2);
    for (const int top : {0x7f, 0x80, 0xff, 0x01}) {
        Bytes part = split.parts[1];
        // "tfdt", its version and flags, then the part's time in eight bytes.
        part[am::test::find(part, "tfdt") + 8] = static_cast<std::byte>(top);
        CAPTURE(top);
        CHECK(damaged(split.head, part));
    }
}

// For linux-asan: whatever the damage, an answer and no crash.
TEST_CASE("damaged bytes don't crash the reader") {
    const auto split = am::test::split(song({.locked = true, .in_parts = true}));
    REQUIRE(split.parts.size() >= 2);
    std::mt19937 random(1); // NOLINT(bugprone-random-generator-seed) the same damage every run
    for (int round = 0; round < 2000; ++round) {
        Bytes head = split.head;
        Bytes part = split.parts[1];
        Bytes& hit = round % 4 == 0 ? head : part;
        // Mostly the boxes at the front, which say where everything else is.
        const std::size_t reach =
            round % 3 == 0 ? hit.size() : std::min<std::size_t>(hit.size(), 700);
        for (int i = 0; i <= round % 5; ++i) {
            hit[random() % reach] = static_cast<std::byte>(random());
        }
        const auto read = read_part(head, part);
        if (!read) {
            CHECK(read.error() == SongError::Damaged);
        }
    }
}
