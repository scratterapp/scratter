#pragma once

// Linking allocation_counter.cpp replaces global new and delete. Don't CHECK inside the counted
// call.

#include <cstddef>
#include <utility>

namespace am::test {

void start_counting_allocations() noexcept;

[[nodiscard]] std::size_t stop_counting_allocations() noexcept;

template <typename Call> [[nodiscard]] std::size_t allocations_during(Call&& call) {
    start_counting_allocations();
    std::forward<Call>(call)();
    return stop_counting_allocations();
}

} // namespace am::test
