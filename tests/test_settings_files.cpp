// Tests for the settings folder on Linux (src/pal/linux/settings_files.cpp,
// #385). Each points $XDG_STATE_HOME and $HOME at a fresh temporary folder, so
// none touches the real one. Windows has test_settings_files_win32.cpp.

#include "common/app_name.hpp"
#include "settings_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>

#include <unistd.h>

namespace {

namespace fs = std::filesystem;

// Sets (or, given nullopt, unsets) an environment variable for as long as it
// lives, then puts the old value back.
class ScopedEnv {
  public:
    ScopedEnv(const char* name, const std::optional<std::string>& value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            old_ = old;
        }
        set(value);
    }
    ~ScopedEnv() { set(old_); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

  private:
    void set(const std::optional<std::string>& value) {
        if (value) {
            setenv(name_, value->c_str(), 1);
        } else {
            unsetenv(name_);
        }
    }

    const char* name_;
    std::optional<std::string> old_;
};

// An empty temporary folder, deleted at the end.
class TempFolder {
  public:
    TempFolder()
        : root_(fs::temp_directory_path() /
                ("am_test_settings_files." + std::to_string(getpid()))) {
        std::error_code error;
        fs::remove_all(root_, error);
        fs::create_directories(root_, error);
    }
    ~TempFolder() {
        std::error_code error;
        fs::remove_all(root_, error);
    }
    TempFolder(const TempFolder&) = delete;
    TempFolder& operator=(const TempFolder&) = delete;

    [[nodiscard]] const fs::path& root() const { return root_; }

  private:
    fs::path root_;
};

// The permission bits of `path`, as in `ls -l` (0700 is rwx------).
fs::perms mode_of(const fs::path& path) {
    std::error_code error;
    return fs::status(path, error).permissions() & fs::perms::mask;
}

} // namespace

TEST_CASE("the settings folder is made under XDG_STATE_HOME, for its owner only",
          "[settings_files]") {
    const TempFolder temp;
    const fs::path state = temp.root() / "not-there-yet";
    const ScopedEnv xdg("XDG_STATE_HOME", state.string());
    const ScopedEnv home("HOME", (temp.root() / "home").string());

    const auto dir = am::pal::settings_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == state / am::common::kAppName);
    CHECK(fs::is_directory(*dir));
    CHECK(mode_of(*dir) == fs::perms::owner_all);
    CHECK_FALSE(fs::exists(temp.root() / "home"));
}

TEST_CASE("a settings folder that's there keeps its files and loses wider permissions",
          "[settings_files]") {
    const TempFolder temp;
    const ScopedEnv xdg("XDG_STATE_HOME", temp.root().string());
    const fs::path folder = temp.root() / am::common::kAppName;
    std::error_code error;
    fs::create_directory(folder, error);
    std::ofstream(folder / "settings.ini") << "volume=35\n";
    fs::permissions(folder, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read,
                    error);
    REQUIRE_FALSE(error);

    const auto dir = am::pal::settings_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == folder);
    CHECK(mode_of(folder) == fs::perms::owner_all);
    CHECK(fs::file_size(folder / "settings.ini", error) == 10);
}

TEST_CASE("without a usable XDG_STATE_HOME the settings go under ~/.local/state",
          "[settings_files]") {
    const TempFolder temp;
    const ScopedEnv home("HOME", temp.root().string());
    // Unset, empty, and relative, which the XDG spec says to ignore.
    for (const std::optional<std::string>& value :
         {std::optional<std::string>{}, std::optional<std::string>{""},
          std::optional<std::string>{"relative/state"}}) {
        INFO("XDG_STATE_HOME: " << value.value_or("(unset)"));
        const ScopedEnv xdg("XDG_STATE_HOME", value);
        const auto dir = am::pal::settings_dir();
        REQUIRE(dir.has_value());
        CHECK(*dir == temp.root() / ".local" / "state" / am::common::kAppName);
        CHECK(fs::is_directory(*dir));
    }
}

TEST_CASE("with no XDG_STATE_HOME and no usable HOME there's no settings folder",
          "[settings_files]") {
    const ScopedEnv xdg("XDG_STATE_HOME", std::nullopt);
    for (const std::optional<std::string>& value :
         {std::optional<std::string>{}, std::optional<std::string>{"relative/home"}}) {
        INFO("HOME: " << value.value_or("(unset)"));
        const ScopedEnv home("HOME", value);
        const auto dir = am::pal::settings_dir();
        REQUIRE_FALSE(dir.has_value());
        CHECK(dir.error() == std::errc::no_such_file_or_directory);
    }
}

TEST_CASE("a state folder that's really a file is reported", "[settings_files]") {
    const TempFolder temp;
    const fs::path file = temp.root() / "not-a-folder";
    std::ofstream(file) << "x";
    const ScopedEnv xdg("XDG_STATE_HOME", file.string());

    const auto dir = am::pal::settings_dir();
    REQUIRE_FALSE(dir.has_value());
    CHECK(dir.error());
}
