#pragma once

// Wipes full capacity (including past size() and SSO bytes) via SecureZeroMemory
// so token strings aren't left behind or optimized away.

#include <windows.h>

#include <cstddef>
#include <string>

namespace am::pal {

inline void wipe(std::string& text) noexcept {
    text.resize_and_overwrite(text.capacity(), [](char* buffer, std::size_t size) noexcept {
        ::SecureZeroMemory(buffer, size);
        return std::size_t{0};
    });
}

inline void wipe(std::wstring& text) noexcept {
    text.resize_and_overwrite(text.capacity(), [](wchar_t* buffer, std::size_t size) noexcept {
        ::SecureZeroMemory(buffer, size * sizeof(wchar_t));
        return std::size_t{0};
    });
}

} // namespace am::pal
