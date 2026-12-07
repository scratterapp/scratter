#pragma once

// Overwrites a string's whole buffer, not just its length, and leaves it
// empty, for text that can hold a token (webview2_view.cpp's lines and
// scripts). Its own header so tests/test_webview2_view.cpp can check it.
//
// resize_and_overwrite() hands over the whole buffer, capacity() characters,
// so the bytes past size() are wiped too without writing outside the string
// (a moved-from string's short-string buffer included). SecureZeroMemory
// isn't optimised away the way a plain memset before a free can be.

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
