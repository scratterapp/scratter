#pragma once

// Reading and replacing the window's small text files: window.ini
// (window_settings.hpp) and recent-searches.txt (recent_searches.hpp).

#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace am::client {

// The first `most` bytes of `file`, or "" when there's nothing to read.
[[nodiscard]] inline std::string read_small_file(const std::filesystem::path& file,
                                                 std::size_t most) {
    std::ifstream in(file, std::ios::binary);
    std::string text(most, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(in.gcount()));
    return text;
}

// Into a new file that then takes the old one's place, so a crash halfway
// leaves the old one.
[[nodiscard]] inline std::expected<void, std::error_code>
replace_small_file(const std::filesystem::path& file, std::string_view text) {
    std::filesystem::path fresh = file;
    fresh += ".new";
    std::error_code error;
    {
        std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
        out << text;
        out.close();
        if (!out) {
            error = std::make_error_code(std::errc::io_error);
        }
    }
    if (!error) {
        std::filesystem::rename(fresh, file, error);
    }
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(fresh, ignored);
        return std::unexpected(error);
    }
    return {};
}

} // namespace am::client
