// Tests for the ring the Windows web view's audio comes over
// (src/pal/win32/web_audio_ring.hpp, #200 step 4). The header has no Windows
// types, so these run on every platform. The writer here does what the page's
// script (web_audio_bridge.hpp) does; tests/web_audio_bridge.test.js checks
// the script itself against the same layout.

#include "pal/win32/web_audio_ring.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

namespace web_audio = am::pal::web_audio;
using web_audio::RingReader;

namespace {

// The shared memory: aligned like a mapped view, and zeroed.
class Memory {
  public:
    Memory() : bytes_(new std::byte[web_audio::kRingBytes + 64]()) {}
    [[nodiscard]] std::span<std::byte> span() const {
        return {bytes_.get(), web_audio::kRingBytes};
    }
    [[nodiscard]] std::uint32_t word(std::size_t index) const {
        return std::atomic_ref<std::uint32_t>(words()[index]).load();
    }
    void set_word(std::size_t index, std::uint32_t value) const {
        std::atomic_ref<std::uint32_t>(words()[index]).store(value);
    }
    [[nodiscard]] float* channel(std::size_t channel) const {
        return reinterpret_cast<float*>(bytes_.get() + web_audio::kHeaderBytes) +
               channel * web_audio::kCapacityFrames;
    }

  private:
    [[nodiscard]] std::uint32_t* words() const {
        return reinterpret_cast<std::uint32_t*>(bytes_.get());
    }
    std::unique_ptr<std::byte[]> bytes_;
};

// The page's side, as web_audio_bridge.hpp writes it, counting its pokes.
struct Writer {
    const Memory& memory;
    std::uint32_t generation = 0;
    int pokes = 0;

    // Writes `frames` frames, left = base + i, right = -(base + i), scaled
    // into -1..1 so the reader passes them through untouched.
    bool write(std::uint32_t frames, std::uint32_t base) {
        if (memory.word(web_audio::kGenerationWord) != generation) {
            return false; // not ours any more: the writer stops
        }
        const std::uint32_t capacity = memory.word(web_audio::kCapacityWord);
        const std::uint32_t head = memory.word(web_audio::kWriteWord);
        const std::uint32_t tail = memory.word(web_audio::kReadWord);
        const std::uint32_t used = head - tail;
        if (used > capacity || frames > capacity - used) {
            memory.set_word(web_audio::kDroppedWord, memory.word(web_audio::kDroppedWord) + frames);
            poke(true);
            return false;
        }
        for (std::uint32_t i = 0; i < frames; ++i) {
            const std::uint32_t slot = (head + i) & (capacity - 1);
            memory.channel(0)[slot] = sample(base + i);
            memory.channel(1)[slot] = -sample(base + i);
        }
        memory.set_word(web_audio::kWriteWord, head + frames);
        poke(used + frames > capacity / 2);
        return true;
    }

    void poke(bool anyway) {
        if (memory.word(web_audio::kPokeWord) == 0 || anyway) {
            memory.set_word(web_audio::kPokeWord, 1);
            ++pokes;
        }
    }

    static float sample(std::uint32_t n) { return static_cast<float>(n % 1000) / 1000.0f; }
};

// What drain() handed over. drain() is AM_NONBLOCKING, so under linux-rtsan
// `deliver` mustn't allocate either: the room is made up front, more than
// any case here takes (the two-thread one reserves its own).
struct Got {
    Got() {
        left.reserve(kRoom);
        right.reserve(kRoom);
    }
    static constexpr std::size_t kRoom = 3 * std::size_t{web_audio::kCapacityFrames};
    std::vector<float> left;
    std::vector<float> right;
    std::size_t calls = 0;
    bool two_channels = true;
    bool chunks_fit = true;

    auto deliver() {
        return [this](std::span<const float* const> channels, std::size_t frames) noexcept {
            ++calls;
            two_channels = two_channels && channels.size() == 2;
            chunks_fit = chunks_fit && frames > 0 && frames <= RingReader::kChunkFrames;
            left.insert(left.end(), channels[0], channels[0] + frames);
            right.insert(right.end(), channels[1], channels[1] + frames);
        };
    }

    // Whether frames [from, from + count) of the writer's sequence are what
    // came, in order, from `offset` on.
    [[nodiscard]] bool matches(std::size_t offset, std::uint32_t from, std::uint32_t count) const {
        if (left.size() < offset + count) {
            return false;
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            if (left[offset + i] != Writer::sample(from + i) ||
                right[offset + i] != -Writer::sample(from + i)) {
                return false;
            }
        }
        return true;
    }
};

} // namespace

TEST_CASE("the web audio ring lays out its header for the page") {
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 7, 44100);
    REQUIRE(reader);
    CHECK(reader->generation() == 7);
    CHECK(memory.word(web_audio::kMagicWord) == web_audio::kMagic);
    CHECK(memory.word(web_audio::kGenerationWord) == 7);
    CHECK(memory.word(web_audio::kChannelsWord) == 2);
    CHECK(memory.word(web_audio::kCapacityWord) == web_audio::kCapacityFrames);
    CHECK(memory.word(web_audio::kSampleRateWord) == 44100);
    CHECK(memory.word(web_audio::kDataOffsetWord) == web_audio::kHeaderBytes);
    CHECK(memory.word(web_audio::kWriteWord) == 0);
    CHECK(memory.word(web_audio::kReadWord) == 0);
    CHECK(memory.word(web_audio::kPokeWord) == 0);
    CHECK(memory.word(web_audio::kDroppedWord) == 0);
    // "AMRG" in memory order, so the page can spot a ring that isn't one.
    CHECK(std::memcmp(memory.span().data(), "AMRG", 4) == 0);
    // The indexes each have a cache line of their own.
    CHECK(web_audio::kWriteWord * 4 % 64 == 0);
    CHECK(web_audio::kReadWord * 4 % 64 == 0);
    CHECK(web_audio::kPokeWord * 4 % 64 == 0);
}

// What the page relies on: it checks the magic first, and the rest of the
// header is in place once it's there.
TEST_CASE("a page that sees the web audio ring's magic sees the whole header") {
    const Memory memory;
    std::vector<std::uint32_t> seen;
    std::thread page([&] {
        while (memory.word(web_audio::kMagicWord) != web_audio::kMagic) {
            std::this_thread::yield();
        }
        for (const std::size_t index :
             {web_audio::kGenerationWord, web_audio::kChannelsWord, web_audio::kCapacityWord,
              web_audio::kSampleRateWord, web_audio::kDataOffsetWord}) {
            seen.push_back(memory.word(index));
        }
    });
    const auto reader = RingReader::create(memory.span(), 3, 44100);
    if (!reader) {
        memory.set_word(web_audio::kMagicWord, web_audio::kMagic); // let the thread end
    }
    page.join();
    REQUIRE(reader);
    CHECK(seen == std::vector<std::uint32_t>{3, 2, web_audio::kCapacityFrames, 44100,
                                             std::uint32_t{web_audio::kHeaderBytes}});
}

TEST_CASE("the web audio ring refuses memory that won't do") {
    const Memory memory;
    CHECK(!RingReader::create(memory.span().first(web_audio::kRingBytes - 1), 1, 48000));
    // Memory has room past the ring, so this is the same size, one byte on.
    CHECK(!RingReader::create(std::span<std::byte>(memory.span().data() + 1, web_audio::kRingBytes),
                              1, 48000));
    CHECK(!RingReader::create({}, 1, 48000));
}

TEST_CASE("the web audio ring hands over what was written, in order") {
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(reader);
    Writer writer{memory, 1};
    Got got;

    SECTION("an empty ring hands over nothing (an underrun)") {
        CHECK(reader->drain(got.deliver()) == 0);
        CHECK(got.calls == 0);
        CHECK(memory.word(web_audio::kReadWord) == 0);
    }

    SECTION("blocks, in chunks of at most kChunkFrames") {
        CHECK(writer.write(128, 0));
        CHECK(writer.write(128, 128));
        CHECK(writer.write(300, 256));
        CHECK(reader->drain(got.deliver()) == 556);
        CHECK(got.matches(0, 0, 556));
        CHECK(got.left.size() == 556);
        CHECK(got.two_channels);
        CHECK(got.chunks_fit);
        CHECK(memory.word(web_audio::kReadWord) == 556);
        // Nothing twice.
        CHECK(reader->drain(got.deliver()) == 0);
        CHECK(got.left.size() == 556);
    }

    SECTION("across the end of the ring") {
        std::uint32_t at = 0;
        // Fill and drain to just short of the end.
        while (at + 512 <= web_audio::kCapacityFrames - 100) {
            CHECK(writer.write(512, at));
            at += 512;
        }
        CHECK(reader->drain(got.deliver()) == at);
        const std::size_t before = got.left.size();
        CHECK(writer.write(512, at)); // wraps
        CHECK(reader->drain(got.deliver()) == 512);
        CHECK(got.matches(before, at, 512));
        CHECK(got.chunks_fit);
    }

    SECTION("across the wrap of the 32-bit indexes") {
        const std::uint32_t near = std::numeric_limits<std::uint32_t>::max() - 50;
        // As if the page had been writing for a long time: both indexes there.
        auto fresh = RingReader::create(memory.span(), 2, 48000);
        REQUIRE(fresh);
        memory.set_word(web_audio::kWriteWord, near);
        memory.set_word(web_audio::kReadWord, near);
        // The reader keeps its own read index, so drain once to catch up:
        // that's a reset, as a writer that jumps ahead is.
        CHECK(fresh->drain(got.deliver()) == 0);
        CHECK(fresh->resets() == 1);
        Writer late{memory, 2};
        CHECK(late.write(200, 0));
        CHECK(fresh->drain(got.deliver()) == 200);
        CHECK(got.matches(0, 0, 200));
        CHECK(memory.word(web_audio::kReadWord) == near + 200); // wrapped
        CHECK(fresh->resets() == 1);
    }
}

TEST_CASE("the web audio ring drops what doesn't fit, and counts it") {
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(reader);
    Writer writer{memory, 1};
    Got got;

    std::uint32_t at = 0;
    while (at < web_audio::kCapacityFrames) {
        CHECK(writer.write(128, at));
        at += 128;
    }
    // Full: the next block is dropped whole, and counted.
    CHECK(!writer.write(128, at));
    CHECK(memory.word(web_audio::kDroppedWord) == 128);
    CHECK(memory.word(web_audio::kWriteWord) == web_audio::kCapacityFrames);

    // A full ring is still read in full, and then there's room again.
    CHECK(reader->drain(got.deliver()) == web_audio::kCapacityFrames);
    CHECK(got.matches(0, 0, web_audio::kCapacityFrames));
    CHECK(writer.write(128, at + 128));
    CHECK(reader->drain(got.deliver()) == 128);
    CHECK(got.matches(web_audio::kCapacityFrames, at + 128, 128));
    CHECK(reader->resets() == 0);
}

TEST_CASE("the web audio ring reads the page's dropped count, and a new ring starts at 0") {
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(reader);
    CHECK(reader->dropped() == 0);
    Writer writer{memory, 1};
    while (writer.write(128, 0)) {
    }
    CHECK(reader->dropped() == 128);
    CHECK(!writer.write(256, 0));
    CHECK(reader->dropped() == 384);
    Got got;
    CHECK(reader->drain(got.deliver()) == web_audio::kCapacityFrames);
    CHECK(reader->dropped() == 384); // draining leaves the count alone

    // The next page's ring, retired or not, counts from 0.
    reader->retire();
    auto next = RingReader::create(memory.span(), 2, 48000);
    REQUIRE(next);
    CHECK(next->dropped() == 0);
    CHECK(memory.word(web_audio::kDroppedWord) == 0);
}

TEST_CASE(
    "the page's dropped frames are added up across rings and reported at most once a second") {
    using namespace std::chrono_literals;
    using Clock = web_audio::DropReport::Clock;
    const Clock::time_point start{};
    web_audio::DropReport report;

    // Nothing dropped: nothing to say.
    CHECK(!report.update(0, start));
    CHECK(report.total() == 0);

    // The first drops are reported at once.
    CHECK(report.update(128, start + 10ms) == 128u);
    // More within the second wait; the same count says nothing.
    CHECK(!report.update(256, start + 500ms));
    CHECK(report.total() == 256);
    // Grown since the last report, and a second on: reported, even with no
    // new drops since.
    CHECK(report.update(256, start + 2s) == 256u);
    CHECK(!report.update(384, start + 2500ms));
    CHECK(report.update(384, start + 3500ms) == 384u);
    CHECK(!report.update(384, start + 5s));

    // A new ring's count starts at 0 again; the total carries on.
    report.new_ring();
    CHECK(!report.update(0, start + 6s));
    CHECK(report.total() == 384);
    CHECK(report.update(100, start + 6s) == 484u);

    // A count near 2^32 adds up in 64 bits. Going back down from it (a
    // wrap, or the page rewriting its word) is a restart: nothing is added,
    // and counting goes on from the new value.
    report.new_ring();
    constexpr std::uint32_t kMax = std::numeric_limits<std::uint32_t>::max();
    CHECK(report.update(kMax, start + 8s) == std::uint64_t{484} + kMax);
    CHECK(!report.update(9, start + 10s));
    CHECK(report.total() == std::uint64_t{484} + kMax);
    CHECK(report.update(20, start + 12s) == std::uint64_t{484} + kMax + 11u);
}

TEST_CASE("a page that rewinds its dropped count adds nothing") {
    using namespace std::chrono_literals;
    const web_audio::DropReport::Clock::time_point start{};
    web_audio::DropReport report;
    CHECK(report.update(1000, start) == 1000u);
    // Back by one: not ~4.3 billion new drops, just a new baseline.
    CHECK(!report.update(999, start + 2s));
    CHECK(report.total() == 1000);
    CHECK(!report.flush(0, start + 4s));
    CHECK(report.total() == 1000);
    // Counting goes on from where it went back to.
    CHECK(report.update(50, start + 6s) == 1050u);
}

TEST_CASE("a ring's last dropped count is reported as it goes, even within the second") {
    using namespace std::chrono_literals;
    const web_audio::DropReport::Clock::time_point start{};
    web_audio::DropReport report;
    CHECK(report.update(128, start) == 128u);
    CHECK(!report.update(192, start + 100ms)); // too soon for update()
    CHECK(report.flush(192, start + 200ms) == 192u);
    // flush() says nothing when nothing grew since the last line.
    CHECK(!report.flush(192, start + 300ms));
    // And it counts as a line: update() waits a second from it.
    report.new_ring();
    CHECK(!report.update(10, start + 900ms));
    CHECK(report.update(10, start + 1200ms) == 202u);
}

TEST_CASE("the page's drops on a real ring reach the report, and its next ring counts afresh") {
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(reader);
    Writer writer{memory, 1};
    while (writer.write(128, 0)) {
    }
    web_audio::DropReport report;
    const web_audio::DropReport::Clock::time_point start{};
    CHECK(report.update(reader->dropped(), start) == 128u);

    // What the web view does when a page goes: the last count is flushed,
    // within the second or not, then the ring is retired and the next one
    // starts from 0.
    CHECK(!writer.write(64, 0));
    CHECK(!report.update(reader->dropped(), start)); // too soon to say again
    CHECK(report.flush(reader->dropped(), start) == 192u);
    reader->retire();
    report.new_ring();
    auto next = RingReader::create(memory.span(), 2, 48000);
    REQUIRE(next);
    CHECK(next->dropped() == 0);
    CHECK(!report.update(next->dropped(), start + std::chrono::seconds(1)));
    CHECK(report.total() == 192);
}

TEST_CASE("the web audio ring pokes once until it's drained") {
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(reader);
    Writer writer{memory, 1};
    Got got;

    CHECK(writer.write(128, 0));
    CHECK(writer.pokes == 1);
    CHECK(writer.write(128, 128)); // a poke is on its way already
    CHECK(writer.pokes == 1);
    CHECK(memory.word(web_audio::kPokeWord) == 1);

    // drain() clears the poke, so the next block pokes again.
    CHECK(reader->drain(got.deliver()) == 256);
    CHECK(memory.word(web_audio::kPokeWord) == 0);
    CHECK(writer.write(128, 256));
    CHECK(writer.pokes == 2);

    // Over half full, every block pokes, in case a poke went missing.
    std::uint32_t at = 384;
    auto fill = [&] {
        return memory.word(web_audio::kWriteWord) - memory.word(web_audio::kReadWord);
    };
    while (fill() + 128 <= web_audio::kCapacityFrames / 2) {
        CHECK(writer.write(128, at));
        at += 128;
    }
    CHECK(memory.word(web_audio::kPokeWord) == 1);
    const int before = writer.pokes;
    CHECK(writer.write(128, at));
    CHECK(writer.write(128, at + 128));
    CHECK(writer.pokes == before + 2);
}

TEST_CASE("the web audio ring starts over when the writer breaks the rules") {
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(reader);
    Writer writer{memory, 1};
    Got got;

    CHECK(writer.write(128, 0));
    // A write index more than a ring ahead: nothing is read, the ring starts
    // over from there, and the page's next block comes through.
    memory.set_word(web_audio::kWriteWord, web_audio::kCapacityFrames + 129);
    CHECK(reader->drain(got.deliver()) == 0);
    CHECK(got.calls == 0);
    CHECK(reader->resets() == 1);
    CHECK(memory.word(web_audio::kReadWord) == web_audio::kCapacityFrames + 129);
    CHECK(writer.write(64, 500));
    CHECK(reader->drain(got.deliver()) == 64);
    CHECK(got.matches(0, 500, 64));

    // Behind the read index counts the same (it wraps to a huge distance).
    memory.set_word(web_audio::kWriteWord, 3);
    CHECK(reader->drain(got.deliver()) == 0);
    CHECK(reader->resets() == 2);
}

TEST_CASE("the web audio ring keeps samples to -1..1 and silences what isn't a number") {
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(reader);
    const float in[] = {0.5f,
                        -0.25f,
                        1.0f,
                        -1.0f,
                        3.0f,
                        -7.0f,
                        std::numeric_limits<float>::infinity(),
                        -std::numeric_limits<float>::infinity(),
                        std::numeric_limits<float>::quiet_NaN()};
    const float out[] = {0.5f, -0.25f, 1.0f, -1.0f, 1.0f, -1.0f, 1.0f, -1.0f, 0.0f};
    constexpr std::uint32_t kCount = sizeof(in) / sizeof(in[0]);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        memory.channel(0)[i] = in[i];
        memory.channel(1)[i] = in[i];
    }
    memory.set_word(web_audio::kWriteWord, kCount);
    Got got;
    CHECK(reader->drain(got.deliver()) == kCount);
    REQUIRE(got.left.size() == kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        CHECK(got.left[i] == out[i]);
        CHECK(got.right[i] == out[i]);
    }
}

TEST_CASE("a new web audio ring leaves the old page's writer out") {
    const Memory memory;
    auto first = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(first);
    Writer old_page{memory, 1};
    CHECK(old_page.write(128, 0));

    // The next page's ring, on the same memory (the web view makes new memory
    // for each page, but a ring has to stand on its own either way): empty,
    // with the new number, and the old writer stops writing into it.
    auto second = RingReader::create(memory.span(), 2, 48000);
    REQUIRE(second);
    CHECK(memory.word(web_audio::kGenerationWord) == 2);
    CHECK(!old_page.write(128, 128));
    Got got;
    CHECK(second->drain(got.deliver()) == 0);

    Writer new_page{memory, 2};
    CHECK(new_page.write(128, 1000));
    CHECK(second->drain(got.deliver()) == 128);
    CHECK(got.matches(0, 1000, 128));
}

TEST_CASE("a retired web audio ring stops the page's writer") {
    // What the web view does when a page goes: the page keeps its own
    // mapping, so the header is what tells its writer to stop.
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 5, 48000);
    REQUIRE(reader);
    Writer page{memory, 5};
    CHECK(page.write(128, 0));
    const int pokes = page.pokes;
    reader->retire();
    CHECK(memory.word(web_audio::kMagicWord) == 0);
    CHECK(memory.word(web_audio::kGenerationWord) == 0);
    CHECK(!page.write(128, 128));
    CHECK(memory.word(web_audio::kWriteWord) == 128);
    CHECK(page.pokes == pokes); // and no more pokes
}

TEST_CASE("a poke names its ring's generation, and nothing else is a poke") {
    using web_audio::poke_generation;
    CHECK(poke_generation(std::string_view("1")) == 1u);
    CHECK(poke_generation(std::string_view("42")) == 42u);
    CHECK(poke_generation(std::string_view("4294967295")) == 4294967295u);
    CHECK(poke_generation(std::wstring_view(L"7")) == 7u);
    CHECK(!poke_generation(std::string_view("")));
    CHECK(!poke_generation(std::string_view("0")));
    CHECK(!poke_generation(std::string_view("07")));
    CHECK(!poke_generation(std::string_view("4294967296")));
    CHECK(!poke_generation(std::string_view("99999999999")));
    CHECK(!poke_generation(std::string_view("-1")));
    CHECK(!poke_generation(std::string_view("1.5")));
    CHECK(!poke_generation(std::string_view("\"1\"")));
    CHECK(!poke_generation(std::string_view("{\"a\":1}")));
    CHECK(!poke_generation(std::wstring_view(L"\"am:state playing\"")));
}

TEST_CASE("the web audio ring carries a stream from one thread to another intact") {
    // The page and the web view's thread, as two threads: every frame
    // arrives once, in order, whatever the timing.
    const Memory memory;
    auto reader = RingReader::create(memory.span(), 1, 48000);
    REQUIRE(reader);
    constexpr std::uint32_t kTotal = 1600 * 128;
    std::atomic<bool> done = false;
    std::uint32_t written = 0;
    std::thread page([&] {
        Writer writer{memory, 1};
        while (written < kTotal) {
            if (writer.write(128, written)) {
                written += 128;
            } else {
                std::this_thread::yield(); // full: a real page drops it, this one waits
                memory.set_word(web_audio::kDroppedWord, 0);
            }
        }
        done = true;
    });
    Got got;
    got.left.reserve(kTotal);
    got.right.reserve(kTotal);
    while (!done.load() ||
           memory.word(web_audio::kWriteWord) != memory.word(web_audio::kReadWord)) {
        if (reader->drain(got.deliver()) == 0) {
            std::this_thread::yield();
        }
    }
    page.join();
    CHECK(got.left.size() == kTotal);
    CHECK(got.matches(0, 0, kTotal));
    CHECK(reader->resets() == 0);
}

TEST_CASE(
    "the drain timer keeps running without pokes while audio comes, and stops when it doesn't") {
    using web_audio::DrainSchedule;
    // At most ~85 ms between drains, what the daemon's ring keeps ahead, on
    // Windows' ~15.6 ms timer tick.
    STATIC_REQUIRE(DrainSchedule::kEveryMs >= 10);
    STATIC_REQUIRE(DrainSchedule::kEveryMs <= 20);
    // Stops only after a second or more of nothing (~1.5 s on Windows' timer
    // tick), so a page busy for a
    // quarter of a second (#316) never stops it.
    STATIC_REQUIRE(DrainSchedule::kIdleTicks * DrainSchedule::kEveryMs >= 1000);

    DrainSchedule schedule;
    schedule.poked();
    // The page's main thread is busy, so no pokes; the worklet writes on.
    for (int tick = 0; tick < 1000; ++tick) {
        REQUIRE(schedule.keep_running(tick % 2 == 0 ? 480 : 0));
    }
    REQUIRE(schedule.keep_running(480)); // the last of it
    // Nothing comes: it runs on for kIdleTicks drains, then stops.
    for (std::uint32_t tick = 1; tick < DrainSchedule::kIdleTicks; ++tick) {
        CHECK(schedule.keep_running(0));
    }
    CHECK_FALSE(schedule.keep_running(0));
    // A poke starts it again, with the count from 0.
    schedule.poked();
    for (std::uint32_t tick = 1; tick < DrainSchedule::kIdleTicks; ++tick) {
        CHECK(schedule.keep_running(0));
    }
    CHECK(schedule.keep_running(1)); // audio again
    CHECK(schedule.keep_running(0));
}
