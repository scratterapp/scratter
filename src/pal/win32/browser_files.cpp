// Windows implementation of src/pal/interfaces/browser_files.hpp.

#include "browser_files.hpp"

#include <windows.h>

#include <string>

namespace am::pal {

namespace {

constexpr DWORD kMaxPathChars = 32768;

std::error_code os_error(DWORD code) { return {static_cast<int>(code), std::system_category()}; }

} // namespace

std::expected<std::filesystem::path, std::error_code> executable_dir() {
    std::wstring exe(MAX_PATH, L'\0');
    for (;;) {
        const DWORD size = static_cast<DWORD>(exe.size());
        const DWORD written = GetModuleFileNameW(nullptr, exe.data(), size);
        if (written == 0) {
            return std::unexpected(os_error(GetLastError()));
        }
        if (written < size) {
            exe.resize(written);
            return std::filesystem::path(exe).parent_path();
        }
        if (size >= kMaxPathChars) {
            return std::unexpected(std::make_error_code(std::errc::filename_too_long));
        }
        exe.resize(size * 2 > kMaxPathChars ? kMaxPathChars : size * 2);
    }
}

} // namespace am::pal
