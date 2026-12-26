// Reuses body buffers without keeping big ones.

#pragma once

#include <cstddef>
#include <utility>
#include <vector>

namespace am::net {

class SpareBuffers {
  public:
    static constexpr std::size_t kMaxCount = 2;
    static constexpr std::size_t kMaxCapacity = std::size_t{256} * 1024;

    [[nodiscard]] std::vector<std::byte> take() {
        if (buffers_.empty()) {
            return {};
        }
        std::vector<std::byte> buffer = std::move(buffers_.back());
        buffers_.pop_back();
        return buffer;
    }

    void give_back(std::vector<std::byte> buffer) {
        if (buffers_.size() >= kMaxCount || buffer.capacity() > kMaxCapacity) {
            return;
        }
        buffer.clear();
        buffers_.push_back(std::move(buffer));
    }

    [[nodiscard]] std::size_t count() const noexcept { return buffers_.size(); }

  private:
    std::vector<std::vector<std::byte>> buffers_;
};

} // namespace am::net
