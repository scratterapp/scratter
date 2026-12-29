// Memory locking for realtime.hpp; thread priority is handled via MMCSS in wasapi_sink.cpp.

#include "realtime.hpp"

#include <windows.h>

namespace am::pal {

namespace {

std::unexpected<std::error_code> last_error() {
    return std::unexpected(
        std::error_code(static_cast<int>(::GetLastError()), std::system_category()));
}

} // namespace

std::expected<void, std::error_code> lock_memory(std::span<const std::byte> memory) {
    if (memory.empty()) {
        return {};
    }
    // VirtualLock takes non-const void* but only reads/faults pages in.
    void* const start = const_cast<std::byte*>(memory.data());
    if (::VirtualLock(start, memory.size())) {
        return {};
    }
    if (::GetLastError() != ERROR_WORKING_SET_QUOTA) {
        return last_error();
    }

    const HANDLE process = ::GetCurrentProcess();
    SIZE_T minimum = 0;
    SIZE_T maximum = 0;
    DWORD flags = 0;
    if (!::GetProcessWorkingSetSizeEx(process, &minimum, &maximum, &flags)) {
        return last_error();
    }
    // Include two extra pages in case the range isn't page-aligned.
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    const SIZE_T grow = memory.size() + 2 * static_cast<SIZE_T>(info.dwPageSize);
    if (!::SetProcessWorkingSetSizeEx(process, minimum + grow, maximum + grow, flags)) {
        return last_error();
    }
    if (!::VirtualLock(start, memory.size())) {
        return last_error();
    }
    return {};
}

std::expected<void, std::error_code> unlock_memory(std::span<const std::byte> memory) {
    if (memory.empty()) {
        return {};
    }
    if (!::VirtualUnlock(const_cast<std::byte*>(memory.data()), memory.size())) {
        return last_error();
    }
    return {};
}

} // namespace am::pal
