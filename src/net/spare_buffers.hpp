// The body buffers HttpClient keeps between requests, so a steady stream of
// them reuses the same memory without a burst of big answers staying held.

#pragma once

#include <cstddef>
#include <utility>
#include <vector>

namespace am::net {

class SpareBuffers {
  public:
    static constexpr std::size_t kMaxCount = 2;
    // Bigger buffers are freed: most answers are well under this.
    static constexpr std::size_t kMaxCapacity = std::size_t{256} * 1024;

    // An empty buffer, with a kept one's room when there is one.
    [[nodiscard]] std::vector<std::byte> take() {
        if (buffers_.empty()) {
            return {};
        }
        std::vector<std::byte> buffer = std::move(buffers_.back());
        buffers_.pop_back();
        return buffer;
    }

    // Keeps `buffer`'s room for later, or frees it.
    void give_back(std::vector<std::byte> buffer) {
        if (buffers_.size() >= kMaxCount || buffer.capacity() > kMaxCapacity) {
            return;
        }
        buffer.clear(); // keeps its capacity
        buffers_.push_back(std::move(buffer));
    }

    [[nodiscard]] std::size_t count() const noexcept { return buffers_.size(); }

  private:
    std::vector<std::vector<std::byte>> buffers_;
};

} // namespace am::net
