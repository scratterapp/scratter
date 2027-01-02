#include "browser_files.hpp"

#include "pal/linux/browser_files_internal.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

namespace am::pal {

namespace {

namespace fs = std::filesystem;

// The system keeps these current, so they come first. From the root folder.
constexpr std::array<std::string_view, 3> kSystemDirs = {
    "usr/lib/chromium/WidevineCdm",
    "opt/google/chrome/WidevineCdm",
    "usr/lib/chromium-browser/WidevineCdm",
};

// Where other browsers keep a copy. Each folder can be a copy itself, or hold one per version.
constexpr std::array<std::string_view, 3> kOtherSystemDirs = {
    "opt/microsoft/msedge/WidevineCdm",
    "opt/vivaldi/WidevineCdm",
    "usr/lib/firefox/gmp-widevinecdm",
};
constexpr std::array<std::string_view, 7> kHomeDirs = {
    ".config/google-chrome/WidevineCdm",
    ".config/chromium/WidevineCdm",
    ".config/BraveSoftware/Brave-Browser/WidevineCdm",
    ".config/microsoft-edge/WidevineCdm",
    ".config/vivaldi/WidevineCdm",
    ".config/net.imput.helium/WidevineCdm",
    ".config/helium",
};
// Firefox has one such folder in each profile.
constexpr std::array<std::string_view, 2> kFirefoxDirs = {
    ".mozilla/firefox",
    ".config/mozilla/firefox",
};

// The library of the copy in `dir`, as Chromium or Firefox lays one out, or nothing.
fs::path library_in(const fs::path& dir) {
    std::error_code error;
    if (!fs::is_regular_file(dir / "manifest.json", error)) {
        return {};
    }
    for (const std::string_view name :
         {"_platform_specific/linux_x64/libwidevinecdm.so", "libwidevinecdm.so"}) {
        if (fs::is_regular_file(dir / name, error)) {
            return dir / name;
        }
    }
    return {};
}

// The "version" of a CDM's manifest.json, such as "4.10.3050.0", or nothing.
std::string version_of(const fs::path& dir) {
    std::ifstream file(dir / "manifest.json");
    std::string manifest;
    std::getline(file, manifest, '\0'); // all of it: JSON has no NUL
    constexpr std::string_view kKey = "\"version\"";
    std::size_t at = manifest.find(kKey);
    if (at != std::string::npos) {
        at = manifest.find('"', at + kKey.size());
    }
    if (at == std::string::npos) {
        return {};
    }
    const std::size_t start = at + 1;
    return manifest.substr(start, manifest.find('"', start) - start);
}

// Keeps the newest of the copies it is shown.
struct Newest {
    fs::path library;
    std::string version{};

    void consider(const fs::path& dir) {
        const fs::path found = library_in(dir);
        if (found.empty()) {
            return;
        }
        std::string its_version = version_of(dir);
        // strverscmp compares the numbers in them as numbers.
        if (library.empty() || ::strverscmp(its_version.c_str(), version.c_str()) > 0) {
            library = found;
            version = std::move(its_version);
        }
    }

    // `dir` itself, and each folder in it.
    void consider_versions(const fs::path& dir) {
        consider(dir);
        for_each_folder(dir, [&](const fs::path& inside) { consider(inside); });
    }

    template <typename Visit> static void for_each_folder(const fs::path& dir, const Visit& visit) {
        std::error_code error;
        // increment() rather than ++, which throws on an error, and there are no exceptions.
        for (fs::directory_iterator entry(dir, error); !error && entry != fs::directory_iterator();
             entry.increment(error)) {
            if (entry->is_directory(error)) {
                visit(entry->path());
            }
        }
    }
};

} // namespace

std::expected<std::filesystem::path, std::error_code> executable_dir() {
    std::error_code error;
    auto exe = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        return std::unexpected(error);
    }
    return exe.parent_path();
}

std::expected<std::filesystem::path, std::error_code>
find_widevine_cdm(const std::filesystem::path& root, const std::filesystem::path& home) {
    for (const std::string_view dir : kSystemDirs) {
        if (fs::path library = library_in(root / dir); !library.empty()) {
            return library;
        }
    }
    Newest newest;
    for (const std::string_view dir : kOtherSystemDirs) {
        newest.consider_versions(root / dir);
    }
    if (!home.empty()) {
        for (const std::string_view dir : kHomeDirs) {
            newest.consider_versions(home / dir);
        }
        for (const std::string_view profiles : kFirefoxDirs) {
            Newest::for_each_folder(home / profiles, [&](const fs::path& profile) {
                newest.consider_versions(profile / "gmp-widevinecdm");
            });
        }
    }
    if (newest.library.empty()) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    return newest.library;
}

std::expected<std::filesystem::path, std::error_code> find_widevine_cdm() {
    const char* home = std::getenv("HOME");
    return find_widevine_cdm("/", home != nullptr ? home : "");
}

} // namespace am::pal
