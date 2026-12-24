// What the window remembers (src/client/window_settings.hpp, #464), in a folder
// of the test's own.

#include "client/window_settings.hpp"
#include "common/app_name.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>

namespace {

using am::client::kThemes;
using am::client::load_window_settings;
using am::client::read_window_settings_text;
using am::client::save_window_settings;
using am::client::Theme;
using am::client::ThemeId;
using am::client::uses_settings_folder;
using am::client::window_settings_file;
using am::client::window_settings_text;
using am::client::WindowSettings;

class Folder {
  public:
    Folder()
        : path_(std::filesystem::temp_directory_path() /
                ("am-window-settings-" + std::to_string(std::random_device{}()))) {
        std::error_code error;
        std::filesystem::create_directories(path_, error);
        CHECK_FALSE(error);
    }
    ~Folder() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    Folder(Folder&&) = delete;
    Folder& operator=(Folder&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

  private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("only the usual window uses the settings folder (#542)", "[window_settings]") {
    CHECK(uses_settings_folder(am::common::kDaemonName));
    CHECK_FALSE(uses_settings_folder("am-test-window"));
    CHECK_FALSE(uses_settings_folder(std::string{am::common::kDaemonName} + "-2"));
    CHECK_FALSE(uses_settings_folder(""));
}

TEST_CASE("every theme survives being saved and read", "[window_settings]") {
    const Folder folder;
    for (const Theme& theme : kThemes) {
        CAPTURE(theme.key);
        CHECK(save_window_settings(folder.path(), {.theme = theme.id}).has_value());
        CHECK(load_window_settings(folder.path()).theme == theme.id);
    }
    // Nothing is left beside the file.
    CHECK_FALSE(std::filesystem::exists(folder.path() / "window.ini.new"));
}

TEST_CASE("no file, or one that makes no sense, is the usual theme", "[window_settings]") {
    const Folder folder;
    CHECK(load_window_settings(folder.path()) == WindowSettings{});
    CHECK(read_window_settings_text("") == WindowSettings{});
    CHECK(read_window_settings_text("theme=") == WindowSettings{});
    CHECK(read_window_settings_text("theme=plaid\n") == WindowSettings{});
    CHECK(read_window_settings_text("theme") == WindowSettings{});
    std::ofstream(window_settings_file(folder.path()), std::ios::binary)
        << std::string(100'000, '\xFF');
    CHECK(load_window_settings(folder.path()) == WindowSettings{});
}

TEST_CASE("lines from a newer window and Windows line ends are fine", "[window_settings]") {
    CHECK(read_window_settings_text("size=12\r\ntheme=paper\r\nother\r\n").theme == ThemeId::Paper);
    CHECK(read_window_settings_text("theme=rose").theme == ThemeId::Rose);
    CHECK(window_settings_text({.theme = ThemeId::Midnight}) == "theme=midnight\n");
}

TEST_CASE("a folder that isn't there is an error, not a crash", "[window_settings]") {
    const Folder folder;
    CHECK_FALSE(save_window_settings(folder.path() / "gone", {}).has_value());
    CHECK(load_window_settings(folder.path() / "gone") == WindowSettings{});
}
