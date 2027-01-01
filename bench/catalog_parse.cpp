// A 500-track playlist must parse in under 1.5 ms without allocating outside the arena (#105). Only
// meaningful in an optimized build.

#include "bench_args.hpp"
#include "net/catalog_parser.hpp"

#include "catalog_samples.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace {

std::atomic<bool> counting{false};
std::atomic<long> allocations{0};

void* counted_new(std::size_t size) noexcept {
    if (counting.load(std::memory_order_relaxed)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
    }
    return std::malloc(size == 0 ? 1 : size);
}

using Clock = std::chrono::steady_clock;
constexpr std::size_t kTracks = 500;
constexpr double kBudgetMillis = 1.5;

} // namespace

void* operator new(std::size_t size) {
    void* p = counted_new(size);
    if (p == nullptr) {
        std::abort();
    }
    return p;
}
void* operator new[](std::size_t size) {
    void* p = counted_new(size);
    if (p == nullptr) {
        std::abort();
    }
    return p;
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return counted_new(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return counted_new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

int main(int argc, char** argv) {
    const std::optional<long> arg = am::bench::positive_arg_or(argc, argv, 2000L);
    if (!arg) {
        std::fprintf(stderr, "usage: %s [parses]\n", argv[0]);
        return 2;
    }
    const long parses = *arg;

    const std::string json = am::test::make_playlist_json(kTracks);
    const am::test::PaddedBody body(json);
    auto parser = am::net::CatalogParser::create_for(json.size());
    auto arena = am::common::LinearArena::create(std::size_t{1} << 20U);
    if (!parser || !arena) {
        std::fprintf(stderr, "couldn't make the parser or the arena\n");
        return 1;
    }

    counting.store(true);
    const auto first = parser->parse_playlist(body.span(), *arena);
    counting.store(false);
    const long first_allocations = allocations.exchange(0);
    if (!first || first->tracks.size() != kTracks) {
        std::fprintf(stderr, "the playlist didn't parse\n");
        return 1;
    }
    const std::size_t arena_bytes = arena->used();

    // Check the counting itself works, so a 0 below means something.
    counting.store(true);
    ::operator delete(::operator new(16));
    counting.store(false);
    if (allocations.exchange(0) != 1) {
        std::fprintf(stderr, "the allocation counter doesn't count\n");
        return 1;
    }

    std::vector<double> millis(static_cast<std::size_t>(parses));
    std::size_t tracks = 0; // printed, so the parses can't be optimized away
    counting.store(true);
    for (double& took : millis) {
        arena->reset();
        const auto started = Clock::now();
        const auto playlist = parser->parse_playlist(body.span(), *arena);
        took = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        tracks += playlist ? playlist->tracks.size() : 0;
    }
    counting.store(false);

    std::ranges::sort(millis);
    const double median = millis[millis.size() / 2];
    const double slowest = millis.back();
    const double megabytes_per_second = static_cast<double>(json.size()) / (median * 1000.0);
    std::printf("%zu tracks, %zu KB of JSON, %zu KB in the arena\n", kTracks, json.size() / 1024,
                arena_bytes / 1024);
    std::printf("%ld parses: median %.3f ms (%.0f MB/s), slowest %.3f ms\n", parses, median,
                megabytes_per_second, slowest);
    allocations.fetch_add(first_allocations); // the app parses once with each parser
    std::printf("allocations during the parses: %ld\n", allocations.load());
    std::printf("tracks read: %zu\n", tracks);

    const bool fast = median < kBudgetMillis;
    const bool no_heap = allocations.load() == 0;
    std::printf("%s: median under %.1f ms %s, no allocation outside the arena %s\n",
                fast && no_heap ? "PASS" : "FAIL", kBudgetMillis, fast ? "yes" : "NO",
                no_heap ? "yes" : "NO");
    return fast && no_heap ? 0 : 1;
}
