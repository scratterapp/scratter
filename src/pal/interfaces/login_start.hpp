#pragma once

// Starting the daemon at login, without opening the window (#444). On Windows that goes through
// am-ui. One entry per user, named after common::kAppName. The user can also turn it off outside
// the app; spec 3.4.1 says where each platform keeps that. Calls may touch the disk or the
// registry. Never call them from the audio thread.
//
//   std::errc::function_not_supported   this platform's version isn't written yet

#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>

namespace am::pal {

// Whether the login entry is there and the system will run it: false if the user turned it off in
// Task Manager or their desktop's settings. Doesn't look at which program it starts.
[[nodiscard]] std::expected<bool, std::error_code> login_start_enabled();

// Adds the login entry, or replaces it, so `program` runs with `args` at login. On Windows it has
// to be a window program: Windows gives a console program a console window. So there the entry
// starts `am-ui` with an option, not written yet, that starts the daemon hidden with its log and
// quits without opening a window. Linux can start `scratterd` directly. Also turns the entry back
// on if the user turned it off outside the app, so call it only when the user asks for it.
//
// `program` is a full path, on Windows with the .exe. `program` gets each argument exactly as
// given here, spaces, quotes and % included. It can start in any folder, so an argument that names
// a file needs its full path too.
//
// With one of these, nothing has changed:
//   std::errc::invalid_argument            `program` is empty or relative, it or an argument has a
//                                          NUL, \r or \n in it or isn't UTF-8, or the entry can't
//                                          hold the command (spec 3.4.1)
//   std::errc::no_such_file_or_directory   there's no file at `program`
[[nodiscard]] std::expected<void, std::error_code>
enable_login_start(const std::filesystem::path& program, std::span<const std::string> args = {});

// Removes the login entry, and any mark that it was turned off. Removing one that isn't there
// succeeds.
[[nodiscard]] std::expected<void, std::error_code> disable_login_start();

} // namespace am::pal
