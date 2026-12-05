// The hot paths allocate nothing in their steady state: IPC framing, the
// telemetry page, the page events the player sends while a song plays, and
// the audio ring buffer. allocation_counter.cpp counts every operator new in
// this program. RealtimeSanitizer (#214) covers the audio callback itself.

#include "allocation_counter.hpp"
#include "common/ipc_messages.hpp"
#include "common/spsc_ring_buffer.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/cef_host/page_events.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <new>
#include <span>
#include <string>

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
    // A direct call: the optimizer may drop a new-expression whose memory it
    // can see is unused, but not a call to operator new.
    void* block = nullptr;
    CHECK(allocations_during([&] { block = ::operator new(16); }) == 1);
    ::operator delete(block);
    const std::string outside(100, 'x'); // allocates, but outside any call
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
    // am:track carries the song's text and allocates for it; it comes once a
    // song. These come while one plays.
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    // MSVC's checked containers allocate a proxy for every std::string, even an
    // empty one, and a PageEvent holds six. The release build has none.
    std::puts("AM_TEST_SKIPPED: checked iterators allocate for empty strings");
    return;
#endif
    for (const char* line : {"am:state playing", "am:state paused", "am:ended 3", "am:ready"}) {
        bool parsed = false;
        const auto count = allocations_during([&] { parsed = parse_page_event(line).has_value(); });
        CAPTURE(line);
        CHECK(parsed);
        CHECK(count == 0);
    }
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
