#pragma once

// Test-only hooks for tests/test_wasapi_sink.cpp (unused by the daemon).

#include <cstdint>

namespace am::pal::wasapi_testing {

void reopen_all() noexcept;
[[nodiscard]] std::uint64_t streams_opened() noexcept;
[[nodiscard]] std::uint64_t wakes() noexcept;

} // namespace am::pal::wasapi_testing
