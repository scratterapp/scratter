#include "realtime.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <memory>
#include <span>

TEST_CASE("a ring-buffer-sized block can be locked and unlocked", "[realtime]") {
    constexpr std::size_t kBytes = 16384 * 2 * sizeof(float);
    auto block = std::make_unique<std::byte[]>(kBytes);
    const std::span<const std::byte> memory(block.get(), kBytes);

    REQUIRE(am::pal::lock_memory(memory));
    REQUIRE(am::pal::unlock_memory(memory));
}

TEST_CASE("locking an empty span does nothing and succeeds", "[realtime]") {
    CHECK(am::pal::lock_memory({}));
    CHECK(am::pal::unlock_memory({}));
}
