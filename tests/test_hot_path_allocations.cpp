#include "allocation_counter.hpp"
#include "common/ipc_messages.hpp"
#include "common/spsc_ring_buffer.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/browser_host/page_events.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <vector>

namespace {

using am::daemon::parse_page_event;
using am::test::allocations_during;
using namespace am::common;

FrameHeader header_for(Opcode opcode) {
    return FrameHeader{.magic = 0,
                       .payload_bytes = 0,
                       .seq_id = 42,
                       .timestamp_ns = 0,
                       .version = 0,
                       .opcode = opcode,
                       .flags = 0,
                       .header_crc32c = 0};
}

} // namespace

TEST_CASE("the counter sees an allocation, and only inside the call", "[allocations]") {
    // A direct call: the optimizer may drop an unused new-expression but not a call to operator
    // new.
    void* block = nullptr;
    CHECK(allocations_during([&] { block = ::operator new(16); }) == 1);
    ::operator delete(block);
    const std::string outside(100, 'x');
    CHECK(allocations_during([] {}) == 0);
    std::string copy;
    CHECK(allocations_during([&] { copy = outside; }) == 1);
}

TEST_CASE("encoding, validating and decoding a frame allocates nothing", "[allocations]") {
    bool decoded = false;
    const auto count = allocations_during([&] {
        const auto frame =
            encode_message(header_for(Opcode::SetVolumeReq), SetVolumeBody{.volume_percent = 40});
        const auto header = validate_frame(frame);
        const auto body = decode_body<SetVolumeBody>(std::span(frame).subspan(kFrameHeaderBytes));
        decoded = header.has_value() && body.has_value() && body->volume_percent == 40;
    });
    CHECK(decoded);
    CHECK(count == 0);
}

TEST_CASE("publishing and reading telemetry allocates nothing", "[allocations]") {
    auto page = std::make_unique<TelemetryPage>();
    TelemetrySnapshot snapshot{};
    snapshot.track_catalog_id = 7;
    bool read_back = false;
    const auto count = allocations_during([&] {
        for (int i = 0; i < 100; ++i) {
            page->write(snapshot);
        }
        read_back = page->read().track_catalog_id == 7;
    });
    CHECK(read_back);
    CHECK(count == 0);
}

TEST_CASE("the page events of a playing song parse without allocating", "[allocations]") {
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    // MSVC's checked containers allocate for every std::string, even an empty one.
    std::puts("AM_TEST_SKIPPED: checked iterators allocate for empty strings");
#else
    for (const char* line : {"am:state playing", "am:state paused", "am:ended 3", "am:ready"}) {
        bool parsed = false;
        const auto count = allocations_during([&] { parsed = parse_page_event(line).has_value(); });
        CAPTURE(line);
        CHECK(parsed);
        CHECK(count == 0);
    }
#endif
}

TEST_CASE("writing and reading the audio ring buffer allocates nothing", "[allocations]") {
    auto ring = std::make_unique<LockFreeSpscAudioBuffer<float, 1024, 2>>();
    std::size_t moved = 0;
    const auto count = allocations_during([&] {
        for (int i = 0; i < 64; ++i) {
            const auto write = ring->reserve_write(100);
            std::ranges::fill(write.first, 0.5F);
            std::ranges::fill(write.second, 0.5F);
            ring->commit_write(write.frames_reserved);
            const auto read = ring->reserve_read(100);
            moved += read.frames_reserved;
            ring->commit_read(read.frames_reserved);
        }
    });
    CHECK(moved == 6400);
    CHECK(count == 0);
}

TEST_CASE("AudioPath write_planar and render allocate nothing at 48 kHz and 96 kHz",
          "[allocations]") {
    using am::audio::AudioPath;
    for (const std::uint32_t rate : {48'000u, 96'000u}) {
        CAPTURE(rate);
        auto audio = std::make_unique<AudioPath>(rate, std::chrono::milliseconds{170});
        const std::vector<float> plane(audio->target_frames(), 0.25F);
        const float* channels[2] = {plane.data(), plane.data()};
        std::vector<float> out(256 * AudioPath::kChannels);

        const auto count = allocations_during([&] {
            audio->write_planar(channels, audio->target_frames());
            for (int i = 0; i < 8; ++i) {
                audio->render(out);
                audio->write_planar(channels, 256);
            }
        });
        CHECK(audio->position_frames() == 8 * 256);
        CHECK(count == 0);
    }
}
