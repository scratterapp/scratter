// The AppUserModelID both programs give themselves (issue #353).
//
// Windows names and draws a program by its AppUserModelID: the media flyout
// (SMTC) shows "Unknown app" with no icon for a process that has none, and the
// taskbar groups windows by it. It finds the name and icon in the Start Menu
// shortcut that carries the same System.AppUserModel.ID, which
// packaging/windows/make-shortcut.ps1 writes (packaging/windows/CMakeLists.txt
// spells the same ID, so change both together).
//
// scratterd sets it when it opens the media controls, before SMTC exists.
// am-ui sets it before main() (app_user_model_id_startup.cpp), so its window
// stays grouped with the shortcut on the taskbar.

#pragma once

#include <windows.h>

#include <shobjidl.h>

#include <string>
#include <string_view>

namespace am::pal {

// "<app name>.app". At most 128 characters and no spaces, as Windows requires.
inline constexpr std::string_view kAppUserModelId = AM_APP_NAME ".app";

static_assert(kAppUserModelId.size() <= 128, "an AppUserModelID is at most 128 characters");

// Makes this process's AppUserModelID kAppUserModelId. Call it before the
// process makes a window or SMTC session.
[[nodiscard]] inline HRESULT set_process_app_user_model_id() {
    // The ID is ASCII, so widening is a character-by-character copy.
    const std::wstring wide(kAppUserModelId.begin(), kAppUserModelId.end());
    return ::SetCurrentProcessExplicitAppUserModelID(wide.c_str());
}

} // namespace am::pal
