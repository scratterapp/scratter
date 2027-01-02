// Decoding a song's AAC (daemon/native_player/aac_decoder.hpp).

#include "daemon/native_player/aac_decoder.hpp"

#include "song_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <utility>
#include <vector>

using am::daemon::AacDecoder;
using am::daemon::Pcm;
using am::daemon::read_part;
using am::daemon::SongError;
using am::daemon::SongPart;
using am::test::Bytes;

namespace {

constexpr int kRate = 44100;
constexpr std::size_t kSamples = 3 * kRate;
// Where a song in parts ends when its writer doesn't say how much of the last packet of 1024
// samples is sound. FFmpeg 8's does, FFmpeg 9's doesn't.
constexpr std::size_t kInParts = (kSamples + 1023) / 1024 * 1024;

// A song as the daemon gets it: each part read on its own.
struct Read {
    std::vector<SongPart> parts;
};

Read read_all(std::span<const std::byte> file, bool in_parts) {
    Read song;
    if (!in_parts) {
        auto whole = read_part(file);
        REQUIRE(whole.has_value());
        song.parts.push_back(std::move(*whole));
        return song;
    }
    const auto split = am::test::split(file);
    for (const auto& bytes : split.parts) {
        auto part = read_part(split.head, bytes);
        REQUIRE(part.has_value());
        song.parts.push_back(std::move(*part));
    }
    return song;
}

AacDecoder decoder_for(const Read& song, std::uint32_t sink_rate = kRate) {
    REQUIRE_FALSE(song.parts.empty());
    auto decoder = AacDecoder::create(song.parts.front(), sink_rate, am::test::unlock);
    REQUIRE(decoder.has_value());
    return std::move(*decoder);
}

// All of the song from the part `first` on.
Pcm play(AacDecoder& decoder, const Read& song, std::size_t first = 0) {
    Pcm out;
    for (std::size_t i = first; i < song.parts.size(); ++i) {
        for (const auto& packet : song.parts[i].packets) {
            REQUIRE(decoder.decode(packet, out).has_value());
        }
    }
    REQUIRE(decoder.finish(out).has_value());
    REQUIRE(out.left.size() == out.right.size());
    return out;
}

Pcm decode(std::span<const std::byte> file, bool in_parts, std::uint32_t sink_rate = kRate) {
    const auto song = read_all(file, in_parts);
    auto decoder = decoder_for(song, sink_rate);
    return play(decoder, song);
}

// How far `out` is from `source` from its sample `at` on, at the worst place in the first
// `samples`.
float error_at(std::span<const float> out, std::span<const float> source, std::size_t at,
               std::size_t samples = 4000) {
    REQUIRE(at < source.size());
    samples = std::min({samples, out.size(), source.size() - at});
    float worst = 0.0f;
    for (std::size_t i = 0; i < samples; ++i) {
        worst = std::max(worst, std::abs(out[i] - source[at + i]));
    }
    return worst;
}

// A lossy codec is this close to a sweep; one sample off is more than four times as far.
constexpr float kClose = 0.045f;

// AAC's program config element for one front channel at 44.1 kHz, last byte first.
constexpr std::array<std::uint8_t, 7> kMonoConfig{0x00, 0x00, 0x00, 0x00, 0x80, 0xa0, 0xa0};

// The pitch, from how often the sound goes up through zero, away from its ends.
double pitch(std::span<const float> sound, std::uint32_t rate) {
    const auto middle = sound.subspan(sound.size() / 10, sound.size() * 8 / 10);
    std::size_t first = 0;
    std::size_t last = 0;
    int ups = 0;
    for (std::size_t i = 1; i < middle.size(); ++i) {
        if (middle[i - 1] < 0.0f && middle[i] >= 0.0f) {
            if (ups == 0) {
                first = i;
            }
            last = i;
            ++ups;
        }
    }
    REQUIRE(ups > 1);
    return static_cast<double>(ups - 1) * rate / static_cast<double>(last - first);
}

constexpr float peak(std::span<const float> sound) {
    float worst = 0.0f;
    for (const float sample : sound) {
        worst = std::max({worst, sample, -sample}); // std::abs can't run at compile time yet
    }
    return worst;
}
static_assert(peak(std::array{0.25f, -0.5f}) == 0.5f);

constexpr std::chrono::microseconds time_of(std::size_t sample) {
    return std::chrono::microseconds((static_cast<std::int64_t>(sample) * 1'000'000 + kRate / 2) /
                                     kRate);
}
static_assert(time_of(kRate) == std::chrono::seconds{1});

struct Sweeps {
    std::vector<float> left = am::test::sweep(kSamples, kRate, 200, 3000);
    std::vector<float> right = am::test::sweep(kSamples, kRate, 3500, 300);
};

} // namespace

TEST_CASE("a tone comes back with the right length and pitch, plain and locked") {
    const auto left = am::test::tone(kSamples, kRate, 440);
    const auto right = am::test::tone(kSamples, kRate, 660);
    for (const bool locked : {false, true}) {
        for (const bool in_parts : {false, true}) {
            CAPTURE(locked, in_parts);
            const auto out =
                decode(am::test::make_song({.locked = locked, .in_parts = in_parts}, left, right),
                       in_parts);
            CHECK((out.left.size() == kSamples || (in_parts && out.left.size() == kInParts)));
            CHECK(std::abs(pitch(out.left, kRate) - 440) < 1);
            CHECK(std::abs(pitch(out.right, kRate) - 660) < 1);
            CHECK(std::abs(peak(out.left) - 0.5f) < 0.05f);
        }
    }
}

TEST_CASE("the encoder's silence is gone: the song starts on its first sample") {
    const Sweeps source;
    const auto out = decode(
        am::test::make_song({.locked = true, .in_parts = true}, source.left, source.right), true);
    CHECK(error_at(out.left, source.left, 0, kSamples) < kClose);
    CHECK(error_at(out.right, source.right, 0, kSamples) < kClose);
    // One sample off would show.
    CHECK(error_at(out.left, source.left, 1, kSamples) > 4 * kClose);
}

TEST_CASE("a song in parts that doesn't say its silence starts 2112 samples in") {
    const Sweeps source;
    const auto out =
        decode(am::test::make_song({.locked = true, .in_parts = true, .edit_list = false},
                                   source.left, source.right),
               true);
    // This writer's silence is 1024 samples, not Apple's 2112, so that much of the song goes too.
    CHECK(error_at(out.left, source.left, 2112 - 1024) < kClose);
    // It does say where it ends.
    CHECK(out.left.size() == kSamples - (2112 - 1024));
}

TEST_CASE("a mono song is as loud on both sides") {
    const auto mono = am::test::tone(kSamples, kRate, 440);
    const auto out = decode(am::test::make_song({}, mono), false);
    CHECK(out.left.size() == kSamples);
    CHECK(out.left == out.right);
    CHECK(std::abs(peak(out.left) - 0.5f) < 0.05f);
}

TEST_CASE("songs at 44.1 and 48 kHz come out at the sink's rate") {
    for (const int rate : {44100, 48000}) {
        const std::size_t samples = 3 * static_cast<std::size_t>(rate);
        const auto file =
            am::test::make_song({.rate = rate, .locked = true}, am::test::tone(samples, rate, 440),
                                am::test::tone(samples, rate, 660));
        for (const std::uint32_t sink : {44100U, 48000U, 96000U}) {
            CAPTURE(rate, sink);
            const auto out = decode(file, false, sink);
            CHECK(std::abs(static_cast<double>(out.left.size()) - 3.0 * sink) <= 1);
            CHECK(std::abs(pitch(out.left, sink) - 440) < 1);
            CHECK(std::abs(pitch(out.right, sink) - 660) < 1);
        }
    }
}

TEST_CASE("a seek starts on the sample it asked for") {
    const Sweeps source;
    const auto song = read_all(
        am::test::make_song({.locked = true, .in_parts = true}, source.left, source.right), true);
    REQUIRE(song.parts.size() >= 3);
    const auto second_part = static_cast<std::size_t>(song.parts[1].packets.front().time);
    const auto& last = song.parts.back().packets.back();
    const auto end = static_cast<std::size_t>(last.time + last.length);

    // One decoder for all of them, forwards and back, as a player does it.
    auto decoder = decoder_for(song);
    for (const std::size_t sample :
         {second_part + 20000, std::size_t{0}, std::size_t{1}, kSamples - 441, second_part,
          second_part + 1, second_part - 1, std::size_t{100}}) {
        CAPTURE(sample);
        const auto from = decoder.seek(time_of(sample));
        CHECK(from >= std::chrono::microseconds{0});
        CHECK(from <= time_of(sample));
        CHECK(time_of(sample) - from < std::chrono::milliseconds{60});
        // At least the packet before, except at the song's start.
        CHECK((from == std::chrono::microseconds{0} || time_of(sample) - from >= time_of(1024)));
        // The last part that starts no later, as the caller finds it in the playlist.
        std::size_t part = 0;
        while (part + 1 < song.parts.size() &&
               time_of(static_cast<std::size_t>(song.parts[part + 1].packets.front().time +
                                                1024)) <= from) {
            ++part;
        }
        const auto out = play(decoder, song, part);
        CHECK(out.left.size() == end - sample);
        if (sample < kSamples) {
            CHECK(error_at(out.left, source.left, sample) < kClose);
            CHECK(error_at(out.right, source.right, sample) < kClose);
        }
    }
}

TEST_CASE("a seek to the end or past it gives no sound") {
    const auto tone = am::test::tone(kSamples, kRate, 440);
    const auto song = read_all(am::test::make_song({.in_parts = true}, tone, tone), true);
    auto decoder = decoder_for(song);
    for (const std::size_t sample : {kInParts, kInParts + 100'000}) {
        static_cast<void>(decoder.seek(time_of(sample)));
        CHECK(play(decoder, song, song.parts.size() - 1).left.empty());
    }
}

TEST_CASE("a sample that doesn't unlock is an error") {
    const auto tone = am::test::tone(kSamples, kRate, 440);
    const auto song =
        read_all(am::test::make_song({.locked = true, .in_parts = true}, tone, tone), true);
    auto decoder = AacDecoder::create(
        song.parts.front(), kRate,
        [](const am::daemon::SongPacket&, std::span<std::byte>) { return false; });
    REQUIRE(decoder.has_value());
    Pcm out;
    const auto decoded = decoder->decode(song.parts.front().packets.front(), out);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == SongError::Unlock);
    CHECK(out.left.empty());
}

TEST_CASE("a damaged sample is an error") {
    const auto tone = am::test::tone(kSamples, kRate, 440);
    const auto song = read_all(am::test::make_song({}, tone, tone), false);
    auto decoder = decoder_for(song);
    auto packet = song.parts.front().packets.front();
    Pcm out;
    for (auto bytes : {Bytes(packet.data.size(), std::byte{0xff}), Bytes{}}) {
        packet.data = std::move(bytes);
        const auto decoded = decoder.decode(packet, out);
        REQUIRE_FALSE(decoded.has_value());
        CHECK(decoded.error() == SongError::Damaged);
    }
}

// Damage can put a new channel layout in the middle of a song.
TEST_CASE("a sample that changes the number of channels is an error") {
    const auto tone = am::test::tone(kSamples, kRate, 440);
    const auto stereo = read_all(am::test::make_song({}, tone, tone), false);
    const auto mono = read_all(am::test::make_song({}, tone), false);
    auto decoder = decoder_for(stereo);
    Pcm out;
    for (std::size_t i = 0; i < 10; ++i) {
        REQUIRE(decoder.decode(stereo.parts.front().packets[i], out).has_value());
    }
    // The new layout, then a mono sample.
    auto packet = mono.parts.front().packets[10];
    for (const std::uint8_t byte : kMonoConfig) {
        packet.data.insert(packet.data.begin(), static_cast<std::byte>(byte));
    }
    const auto decoded = decoder.decode(packet, out);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == SongError::Damaged);
}

// For linux-asan: whatever the damage, an answer and no crash.
TEST_CASE("damaged samples don't crash the decoder") {
    const auto tone = am::test::tone(kSamples, kRate, 440);
    const auto song = read_all(am::test::make_song({}, tone, tone), false);
    auto decoder = decoder_for(song, 48000);
    std::mt19937 random(1); // NOLINT(bugprone-random-generator-seed) the same damage every run
    Pcm out;
    for (auto packet : song.parts.front().packets) {
        for (int i = 0; i < 20; ++i) {
            packet.data[random() % packet.data.size()] = static_cast<std::byte>(random());
        }
        const auto decoded = decoder.decode(packet, out);
        if (!decoded) {
            CHECK(decoded.error() == SongError::Damaged);
        }
    }
}

TEST_CASE("a song with a config the decoder can't use is damaged") {
    SongPart song;
    song.sample_rate_hz = kRate;
    song.config = Bytes{std::byte{0xff}, std::byte{0xff}};
    const auto decoder = AacDecoder::create(song, kRate, am::test::unlock);
    REQUIRE_FALSE(decoder.has_value());
    CHECK(decoder.error() == SongError::Damaged);
}
