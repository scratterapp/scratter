#pragma once

#include <cstddef>
#include <expected>
#include <span>
#include <system_error>

namespace am::pal {

// Call before starting the sink, so the audio thread never takes a page fault.
std::expected<void, std::error_code> lock_memory(std::span<const std::byte> memory);

std::expected<void, std::error_code> unlock_memory(std::span<const std::byte> memory);

} // namespace am::pal
