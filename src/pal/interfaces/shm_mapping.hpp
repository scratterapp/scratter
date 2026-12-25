#pragma once

// Named shared memory (spec 3.2.2): the daemon creates the telemetry page read-write, the UI opens
// it read-only. Errors: no_such_file_or_directory, permission_denied (another user's),
// result_out_of_range (smaller than `size`).

#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace am::pal {

// Each platform turns it into a name only the current user can see.
inline constexpr std::string_view kTelemetryShmName = AM_APP_NAME "d_telemetry_v2";

class ShmMapping {
  public:
    // Reuses a leftover region. The mapping returned by create() owns the name. A Windows region
    // can't grow, and its name lasts only while a handle is open, so create() keeps one.
    [[nodiscard]] static std::expected<ShmMapping, std::error_code>
    create(std::string_view name, std::size_t size) noexcept;

    // Writing through this mapping crashes the process, so only use bytes().
    [[nodiscard]] static std::expected<ShmMapping, std::error_code>
    open_read_only(std::string_view name, std::size_t size) noexcept;

    ShmMapping() noexcept = default;

    ~ShmMapping() { reset(); }

    ShmMapping(const ShmMapping&) = delete;
    ShmMapping& operator=(const ShmMapping&) = delete;

    ShmMapping(ShmMapping&& other) noexcept
        : data_(other.data_), size_(other.size_), writable_(other.writable_),
          owned_name_(std::move(other.owned_name_)), native_handle_(other.native_handle_) {
        other.data_ = nullptr;
        other.size_ = 0;
        other.writable_ = false;
        other.owned_name_.clear();
        other.native_handle_ = nullptr;
    }

    ShmMapping& operator=(ShmMapping&& other) noexcept {
        if (this != &other) {
            reset();
            data_ = other.data_;
            size_ = other.size_;
            writable_ = other.writable_;
            owned_name_ = std::move(other.owned_name_);
            native_handle_ = other.native_handle_;
            other.data_ = nullptr;
            other.size_ = 0;
            other.writable_ = false;
            other.owned_name_.clear();
            other.native_handle_ = nullptr;
        }
        return *this;
    }

    [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
        return {static_cast<const std::byte*>(data_), size_};
    }

    [[nodiscard]] std::span<std::byte> writable_bytes() noexcept {
        if (!writable_) {
            return {};
        }
        return {static_cast<std::byte*>(data_), size_};
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool writable() const noexcept { return writable_; }

  private:
    ShmMapping(void* data, std::size_t size, bool writable, std::string owned_name,
               void* native_handle = nullptr) noexcept
        : data_(data), size_(size), writable_(writable), owned_name_(std::move(owned_name)),
          native_handle_(native_handle) {}

    void reset() noexcept;

    void* data_ = nullptr;
    std::size_t size_ = 0;
    bool writable_ = false;
    std::string owned_name_;
    void* native_handle_ = nullptr;
};

} // namespace am::pal
