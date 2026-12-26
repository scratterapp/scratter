#include "common/telemetry_shm.hpp"
#include "run_child.hpp"
#include "shm_mapping.hpp"
#include "telemetry_stamp.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace {

using am::common::kTelemetryPageSize;
using am::common::TelemetryPage;
using am::pal::ShmMapping;

// Shared-memory names are machine-wide, so a random one keeps parallel and crashed runs apart.
std::string unique_name() {
    std::random_device rd;
    return "am_test_" + std::to_string(rd()) + "_" + std::to_string(rd());
}

} // namespace

TEST_CASE("create maps a zeroed, writable region", "[shm]") {
    const std::string name = unique_name();
    auto m = ShmMapping::create(name, kTelemetryPageSize);
    REQUIRE(m.has_value());

    CHECK(m->size() == kTelemetryPageSize);
    CHECK(m->writable());
    REQUIRE(m->writable_bytes().size() == kTelemetryPageSize);
    for (std::byte b : m->bytes()) {
        CHECK(b == std::byte{0});
    }
}

TEST_CASE("a read-only open sees what the creator wrote", "[shm]") {
    const std::string name = unique_name();
    auto writer = ShmMapping::create(name, kTelemetryPageSize);
    REQUIRE(writer.has_value());
    auto reader = ShmMapping::open_read_only(name, kTelemetryPageSize);
    REQUIRE(reader.has_value());

    CHECK_FALSE(reader->writable());
    CHECK(reader->writable_bytes().empty());

    CHECK(reader->bytes().data() != writer->bytes().data());
    writer->writable_bytes()[100] = std::byte{0x5A};
    CHECK(reader->bytes()[100] == std::byte{0x5A});
}

TEST_CASE("open_read_only reports a missing region", "[shm]") {
    auto m = ShmMapping::open_read_only(unique_name(), kTelemetryPageSize);
    REQUIRE_FALSE(m.has_value());
    CHECK(m.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("open_read_only refuses a region smaller than asked for", "[shm]") {
    const std::string name = unique_name();
    auto writer = ShmMapping::create(name, kTelemetryPageSize);
    REQUIRE(writer.has_value());

    auto reader = ShmMapping::open_read_only(name, 2 * kTelemetryPageSize);
    REQUIRE_FALSE(reader.has_value());
    CHECK(reader.error() == std::errc::result_out_of_range);
}

TEST_CASE("bad names and sizes are rejected", "[shm]") {
    CHECK(ShmMapping::create("", kTelemetryPageSize).error() == std::errc::invalid_argument);
    CHECK(ShmMapping::create("has/slash", kTelemetryPageSize).error() ==
          std::errc::invalid_argument);
    CHECK(ShmMapping::create(unique_name(), 0).error() == std::errc::invalid_argument);
    CHECK(ShmMapping::open_read_only("", kTelemetryPageSize).error() ==
          std::errc::invalid_argument);
}

TEST_CASE("destroying the creator removes the name", "[shm]") {
    const std::string name = unique_name();
    auto reader = [&] {
        auto writer = ShmMapping::create(name, kTelemetryPageSize);
        REQUIRE(writer.has_value());
        writer->writable_bytes()[0] = std::byte{7};
        return ShmMapping::open_read_only(name, kTelemetryPageSize);
    }();

    REQUIRE(reader.has_value());
    CHECK(reader->bytes()[0] == std::byte{7});

    auto late = ShmMapping::open_read_only(name, kTelemetryPageSize);
    REQUIRE_FALSE(late.has_value());
    CHECK(late.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("moving a mapping leaves the source empty", "[shm]") {
    const std::string name = unique_name();
    auto m = ShmMapping::create(name, kTelemetryPageSize);
    REQUIRE(m.has_value());
    const std::byte* data = m->bytes().data();

    ShmMapping moved = std::move(*m);
    CHECK(moved.bytes().data() == data);
    CHECK(moved.writable());
    CHECK(m->size() == 0);
    CHECK(m->bytes().empty());

    moved = ShmMapping{};
    CHECK(moved.size() == 0);
    CHECK(ShmMapping::open_read_only(name, kTelemetryPageSize).error() ==
          std::errc::no_such_file_or_directory);
}

TEST_CASE("another process reads the SeqLock page tear-free", "[shm][stress]") {
    const std::string name = unique_name();
    auto mapping = ShmMapping::create(name, kTelemetryPageSize);
    REQUIRE(mapping.has_value());

    TelemetryPage* page =
        std::construct_at(reinterpret_cast<TelemetryPage*>(mapping->writable_bytes().data()));

    std::atomic<bool> stop{false};
    // The writer yields, or on a slow CI machine the reader almost never gets a clean read.
    std::thread writer([page, &stop] {
        std::uint64_t n = 1;
        while (!stop.load(std::memory_order_relaxed)) {
            page->write(am::test::stamped(n++));
            std::this_thread::yield();
        }
    });

    const std::array<std::string, 1> args{name};
    const std::optional<int> status = am::test::run_child(AM_SHM_READER_CHILD, args);

    stop.store(true, std::memory_order_relaxed);
    writer.join();
    std::destroy_at(page);

    CHECK(status == 0);
}
