#pragma once

// Counts heap allocations on the calling thread, for tests that check a hot
// path allocates nothing in its steady state. Linking allocation_counter.cpp
// replaces the global operator new and delete for the whole test program.
//
//   CHECK(am::test::allocations_during([&] { parse(line); }) == 0);
//
// Only allocations made inside the call, on this thread, count, so Catch2's
// own allocations between calls don't. Don't CHECK inside the call.

#include <cstddef>
#include <utility>

namespace am::test {

// Starts counting this thread's allocations from zero.
void start_counting_allocations() noexcept;

// Stops counting, and returns how many allocations were made since the start.
[[nodiscard]] std::size_t stop_counting_allocations() noexcept;

// How many times `call` allocated on this thread.
template <typename Call> [[nodiscard]] std::size_t allocations_during(Call&& call) {
    start_counting_allocations();
    std::forward<Call>(call)();
    return stop_counting_allocations();
}

} // namespace am::test
