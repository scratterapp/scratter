// login_start.hpp on Windows (#444): a value under the user's Run key, which Windows starts at
// login.
//
// Task Manager and Settings leave that value alone when the user turns it off there. They keep
// their switch in a value of the same name under StartupApproved, which Microsoft doesn't document:
// an odd first byte is off, and no value is on.

#include "login_start.hpp"

#include "child_process.hpp"
#include "common/app_name.hpp"

#include <windows.h>

#include <array>
#include <string>
#include <string_view>

namespace am::pal {
namespace {

constexpr const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kSwitchKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

// What Windows takes in a Run value.
constexpr std::size_t kLongestCommand = 260;

std::unexpected<std::error_code> invalid_argument() {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
}

std::expected<std::wstring, std::error_code> value_name() {
    return child_process::widen(common::kAppName);
}

// Removing a value that isn't there is fine.
std::expected<void, std::error_code> remove_value(const wchar_t* key, const std::wstring& name) {
    const LSTATUS removed = ::RegDeleteKeyValueW(HKEY_CURRENT_USER, key, name.c_str());
    if (removed != ERROR_SUCCESS && removed != ERROR_FILE_NOT_FOUND) {
        return std::unexpected(child_process::os_error(static_cast<DWORD>(removed)));
    }
    return {};
}

bool is_utf16(std::wstring_view text) {
    return text.empty() ||
           ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                                 static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr) > 0;
}

} // namespace

std::expected<bool, std::error_code> login_start_enabled() {
    const auto name = value_name();
    if (!name) {
        return std::unexpected(name.error());
    }
    const LSTATUS entry = ::RegGetValueW(HKEY_CURRENT_USER, kRunKey, name->c_str(), RRF_RT_REG_SZ,
                                         nullptr, nullptr, nullptr);
    if (entry == ERROR_FILE_NOT_FOUND) {
        return false;
    }
    if (entry != ERROR_SUCCESS) {
        return std::unexpected(child_process::os_error(static_cast<DWORD>(entry)));
    }
    std::array<unsigned char, 64> turned{}; // 12 bytes in what's been seen
    DWORD size = static_cast<DWORD>(turned.size());
    const LSTATUS found = ::RegGetValueW(HKEY_CURRENT_USER, kSwitchKey, name->c_str(),
                                         RRF_RT_REG_BINARY, nullptr, turned.data(), &size);
    if (found == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (found != ERROR_SUCCESS) {
        return std::unexpected(child_process::os_error(static_cast<DWORD>(found)));
    }
    return size == 0 || turned[0] % 2 == 0;
}

std::expected<void, std::error_code> enable_login_start(const std::filesystem::path& program,
                                                        std::span<const std::string> args) {
    constexpr std::wstring_view kNotInALine{L"\0\r\n", 3};
    const auto name = value_name();
    const auto line = child_process::command_line(program, args);
    if (!name || !line || !program.is_absolute() || !is_utf16(program.native()) ||
        line->find_first_of(kNotInALine) != std::wstring::npos || line->size() > kLongestCommand) {
        return invalid_argument();
    }
    std::error_code error;
    if (!std::filesystem::is_regular_file(program, error)) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    const LSTATUS written =
        ::RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, name->c_str(), REG_SZ, line->c_str(),
                          static_cast<DWORD>((line->size() + 1) * sizeof(wchar_t)));
    if (written != ERROR_SUCCESS) {
        return std::unexpected(child_process::os_error(static_cast<DWORD>(written)));
    }
    return remove_value(kSwitchKey, *name);
}

std::expected<void, std::error_code> disable_login_start() {
    const auto name = value_name();
    if (!name) {
        return std::unexpected(name.error());
    }
    if (const auto removed = remove_value(kRunKey, *name); !removed) {
        return removed;
    }
    return remove_value(kSwitchKey, *name);
}

} // namespace am::pal
