// Shared AppUserModelID for SMTC flyout branding and taskbar grouping (#353).
// Must match packaging/windows/make-shortcut.ps1 and CMakeLists.txt.

#pragma once

#include <windows.h>

#include <shobjidl.h>

#include <string>
#include <string_view>

namespace am::pal {

inline constexpr std::string_view kAppUserModelId = AM_APP_NAME ".app";

static_assert(kAppUserModelId.size() <= 128, "an AppUserModelID is at most 128 characters");

// Call before creating a window or SMTC session.
[[nodiscard]] inline HRESULT set_process_app_user_model_id() {
    const std::wstring wide(kAppUserModelId.begin(), kAppUserModelId.end());
    return ::SetCurrentProcessExplicitAppUserModelID(wide.c_str());
}

} // namespace am::pal
