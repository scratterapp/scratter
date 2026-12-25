// Windows implementation of src/pal/interfaces/settings_files.hpp.

#include "settings_files.hpp"

#include "common/app_name.hpp"

#include <windows.h>

#include <objbase.h>
#include <shlobj.h>

namespace am::pal {

std::expected<std::filesystem::path, std::error_code> settings_dir() {
    PWSTR raw = nullptr;
    const HRESULT found =
        ::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw);
    if (FAILED(found)) {
        ::CoTaskMemFree(raw); // the docs say to free it even on failure
        return std::unexpected(std::error_code(HRESULT_CODE(found), std::system_category()));
    }
    const auto dir = std::filesystem::path(raw) / common::kAppName / "settings";
    ::CoTaskMemFree(raw);
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return std::unexpected(error);
    }
    return dir;
}

} // namespace am::pal
