#pragma once

// Linear arena for catalog data (spec 3.3.2). No destructors run, everything handed out is valid
// until reset(), and it isn't thread safe.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace am::common {

[[nodiscard]] constexpr std::optional<std::size_t> align_up(std::size_t offset,
                                                            std::size_t align) noexcept {
    const std::size_t mask = align - 1;
    if (offset > SIZE_MAX - mask) {
        return std::nullopt;
    }
    return (offset + mask) & ~mask;
}

static_assert(align_up(0, 8) == 0);
static_assert(align_up(1, 8) == 8);
static_assert(align_up(8, 8) == 8);
static_assert(align_up(9, 1) == 9);
static_assert(align_up(65, 64) == 128);
static_assert(!align_up(SIZE_MAX, 2).has_value());

class LinearArena {
  public:
    [[nodiscard]] static std::expected<LinearArena, std::errc>
    create(std::size_t capacity) noexcept {
        if (capacity == 0) {
            return std::unexpected(std::errc::invalid_argument);
        }
        std::unique_ptr<std::byte[]> block(new (std::nothrow) std::byte[capacity]());
        if (!block) {
            return std::unexpected(std::errc::not_enough_memory);
        }
        return LinearArena(std::move(block), capacity);
    }

    LinearArena(LinearArena&& other) noexcept
        : block_(std::move(other.block_)), capacity_(std::exchange(other.capacity_, 0)),
          used_(std::exchange(other.used_, 0)) {}
    LinearArena& operator=(LinearArena&& other) noexcept {
        if (this != &other) {
            block_ = std::move(other.block_);
            capacity_ = std::exchange(other.capacity_, 0);
            used_ = std::exchange(other.used_, 0);
        }
        return *this;
    }
    LinearArena(const LinearArena&) = delete;
    LinearArena& operator=(const LinearArena&) = delete;
    ~LinearArena() = default;

    [[nodiscard]] std::optional<std::span<std::byte>> allocate(std::size_t bytes,
                                                               std::size_t align) noexcept {
        if (capacity_ == 0 || !std::has_single_bit(align)) {
            return std::nullopt;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(block_.get());
        const std::optional<std::size_t> aligned = align_up(base + used_, align);
        if (!aligned) {
            return std::nullopt;
        }
        const std::size_t start = *aligned - base;
        if (start > capacity_ || bytes > capacity_ - start) {
            return std::nullopt;
        }
        used_ = start + bytes;
        return std::span<std::byte>(block_.get() + start, bytes);
    }

    template <typename T>
        requires std::is_trivially_destructible_v<T> && std::is_default_constructible_v<T>
    [[nodiscard]] std::optional<std::span<T>> make_array(std::size_t count) noexcept {
        if (count > SIZE_MAX / sizeof(T)) {
            return std::nullopt;
        }
        const auto bytes = allocate(count * sizeof(T), alignof(T));
        if (!bytes) {
            return std::nullopt;
        }
        T* first = reinterpret_cast<T*>(bytes->data());
        std::uninitialized_value_construct_n(first, count);
        return std::span<T>(first, count);
    }

    template <typename T, typename... Args>
        requires std::is_trivially_destructible_v<T>
    [[nodiscard]] T* make(Args&&... args) noexcept {
        const auto bytes = allocate(sizeof(T), alignof(T));
        if (!bytes) {
            return nullptr;
        }
        return std::construct_at(reinterpret_cast<T*>(bytes->data()), std::forward<Args>(args)...);
    }

    [[nodiscard]] std::optional<std::string_view> copy_string(std::string_view text) noexcept {
        const auto bytes = allocate(text.size(), 1);
        if (!bytes) {
            return std::nullopt;
        }
        if (!text.empty()) {
            std::memcpy(bytes->data(), text.data(), text.size());
        }
        return std::string_view(reinterpret_cast<const char*>(bytes->data()), text.size());
    }

    void reset() noexcept { used_ = 0; }

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::size_t used() const noexcept { return used_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return capacity_ - used_; }

  private:
    LinearArena(std::unique_ptr<std::byte[]> block, std::size_t capacity) noexcept
        : block_(std::move(block)), capacity_(capacity) {}

    std::unique_ptr<std::byte[]> block_;
    std::size_t capacity_ = 0;
    std::size_t used_ = 0;
};

} // namespace am::common
