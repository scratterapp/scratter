// login_start.hpp on Linux (#444): an XDG autostart entry in the user's config folder, which the
// desktop reads at login (spec 3.4.1). GLib writes and reads it, and escapes what the file format
// needs.

#include "login_start.hpp"

#include "common/app_name.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include <glib.h>

namespace am::pal {
namespace {

std::unexpected<std::error_code> failed(std::errc code) noexcept {
    return std::unexpected(std::make_error_code(code));
}

struct KeyFileDeleter {
    void operator()(GKeyFile* file) const noexcept { g_key_file_free(file); }
};
using KeyFile = std::unique_ptr<GKeyFile, KeyFileDeleter>;

// The XDG spec says to ignore a relative $XDG_CONFIG_HOME.
std::filesystem::path config_dir() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg == '/') {
        return xdg;
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home == '/') {
        return std::filesystem::path(home) / ".config";
    }
    return {};
}

std::expected<std::filesystem::path, std::error_code> entry_path() {
    const std::filesystem::path config = config_dir();
    if (config.empty()) {
        return failed(std::errc::no_such_file_or_directory);
    }
    std::filesystem::path path = config / "autostart" / common::kAppName;
    path += ".desktop";
    return path;
}

// Whether Exec= can hold `text`. Given its size, g_utf8_validate() refuses a NUL too.
bool fits_in_exec(std::string_view text) noexcept {
    return text.find_first_of("\r\n") == std::string_view::npos &&
           g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr);
}

// One word of Exec=: in double quotes, with the characters the Desktop Entry spec names escaped,
// and % doubled so it isn't read as a field code. g_key_file_set_string() escapes it once more.
std::string exec_word(std::string_view word) {
    std::string text = "\"";
    for (const char c : word) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') {
            text += '\\';
        } else if (c == '%') {
            text += '%';
        }
        text += c;
    }
    text += '"';
    return text;
}

// A desktop switches an entry off by adding one of these, and leaves the file there.
bool turned_off(GKeyFile* entry) noexcept {
    constexpr const char* kGnome = "X-GNOME-Autostart-enabled";
    return g_key_file_get_boolean(entry, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_HIDDEN,
                                  nullptr) ||
           (g_key_file_has_key(entry, G_KEY_FILE_DESKTOP_GROUP, kGnome, nullptr) &&
            !g_key_file_get_boolean(entry, G_KEY_FILE_DESKTOP_GROUP, kGnome, nullptr));
}

} // namespace

std::expected<bool, std::error_code> login_start_enabled() {
    const auto path = entry_path();
    if (!path) {
        return std::unexpected(path.error());
    }
    const KeyFile entry(g_key_file_new());
    GError* error = nullptr;
    if (g_key_file_load_from_file(entry.get(), path->c_str(), G_KEY_FILE_NONE, &error)) {
        return !turned_off(entry.get());
    }
    const bool missing = g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
    g_error_free(error);
    if (missing) {
        return false;
    }
    return failed(std::errc::io_error);
}

std::expected<void, std::error_code> enable_login_start(const std::filesystem::path& program,
                                                        std::span<const std::string> args) {
    // The Desktop Entry spec allows no = in the program's path.
    if (!program.is_absolute() || program.native().contains('=') ||
        !fits_in_exec(program.native()) || !std::ranges::all_of(args, fits_in_exec)) {
        return failed(std::errc::invalid_argument);
    }
    std::error_code error;
    if (!std::filesystem::is_regular_file(program, error)) {
        return failed(std::errc::no_such_file_or_directory);
    }
    const auto path = entry_path();
    if (!path) {
        return std::unexpected(path.error());
    }
    std::filesystem::create_directories(path->parent_path(), error);
    if (error) {
        return std::unexpected(error);
    }

    std::string exec = exec_word(program.native());
    for (const std::string& arg : args) {
        exec += ' ';
        exec += exec_word(arg);
    }
    std::string name{common::kAppName};
    name.front() = g_ascii_toupper(name.front());
    const KeyFile entry(g_key_file_new());
    g_key_file_set_string(entry.get(), G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_TYPE,
                          G_KEY_FILE_DESKTOP_TYPE_APPLICATION);
    g_key_file_set_string(entry.get(), G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NAME,
                          name.c_str());
    g_key_file_set_string(entry.get(), G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_EXEC,
                          exec.c_str());
    // Writes a new file and renames it over the old one.
    if (!g_key_file_save_to_file(entry.get(), path->c_str(), nullptr)) {
        return failed(std::errc::io_error);
    }
    return {};
}

std::expected<void, std::error_code> disable_login_start() {
    const auto path = entry_path();
    if (!path) {
        return std::unexpected(path.error());
    }
    std::error_code error;
    std::filesystem::remove(*path, error);
    if (error) {
        return std::unexpected(error);
    }
    return {};
}

} // namespace am::pal
