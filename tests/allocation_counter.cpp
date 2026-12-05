// Replaces the global operator new and delete with ones that count, for
// allocation_counter.hpp. Every form of new goes through count_and_allocate();
// every delete frees what it got. Aligned forms use _aligned_malloc on MSVC,
// whose free() can't release aligned blocks.

#include "allocation_counter.hpp"

#include <cstddef>
#include <cstdlib>
#include <new>

#if defined(_MSC_VER)
#include <malloc.h> // _aligned_malloc, _aligned_free
#endif

namespace {

thread_local bool counting = false;
thread_local std::size_t allocations = 0;

void* count_and_allocate(std::size_t bytes) noexcept {
    if (counting) {
        ++allocations;
    }
    // malloc(0) may return null; new must return a unique pointer.
    void* block = std::malloc(bytes == 0 ? 1 : bytes);
    if (block == nullptr) {
        std::abort(); // exceptions are off, so there's no bad_alloc to throw
    }
    return block;
}

void* count_and_allocate_aligned(std::size_t bytes, std::align_val_t align) noexcept {
    if (counting) {
        ++allocations;
    }
    const auto alignment = static_cast<std::size_t>(align);
    bytes = (bytes + alignment - 1) / alignment * alignment; // aligned_alloc wants a multiple
#if defined(_MSC_VER)
    void* block = _aligned_malloc(bytes == 0 ? alignment : bytes, alignment);
#else
    void* block = std::aligned_alloc(alignment, bytes == 0 ? alignment : bytes);
#endif
    if (block == nullptr) {
        std::abort();
    }
    return block;
}

void release(void* block) noexcept { std::free(block); }

void release_aligned(void* block) noexcept {
#if defined(_MSC_VER)
    _aligned_free(block);
#else
    std::free(block);
#endif
}

} // namespace

namespace am::test {

void start_counting_allocations() noexcept {
    allocations = 0;
    counting = true;
}

std::size_t stop_counting_allocations() noexcept {
    counting = false;
    return allocations;
}

} // namespace am::test

void* operator new(std::size_t bytes) { return count_and_allocate(bytes); }
void* operator new[](std::size_t bytes) { return count_and_allocate(bytes); }
void* operator new(std::size_t bytes, const std::nothrow_t& /*unused*/) noexcept {
    return count_and_allocate(bytes);
}
void* operator new[](std::size_t bytes, const std::nothrow_t& /*unused*/) noexcept {
    return count_and_allocate(bytes);
}
void* operator new(std::size_t bytes, std::align_val_t align) {
    return count_and_allocate_aligned(bytes, align);
}
void* operator new[](std::size_t bytes, std::align_val_t align) {
    return count_and_allocate_aligned(bytes, align);
}

void operator delete(void* block) noexcept { release(block); }
void operator delete[](void* block) noexcept { release(block); }
void operator delete(void* block, std::size_t /*bytes*/) noexcept { release(block); }
void operator delete[](void* block, std::size_t /*bytes*/) noexcept { release(block); }
void operator delete(void* block, std::align_val_t /*align*/) noexcept { release_aligned(block); }
void operator delete[](void* block, std::align_val_t /*align*/) noexcept { release_aligned(block); }
void operator delete(void* block, std::size_t /*bytes*/, std::align_val_t /*align*/) noexcept {
    release_aligned(block);
}
void operator delete[](void* block, std::size_t /*bytes*/, std::align_val_t /*align*/) noexcept {
    release_aligned(block);
}
