// What the window remembers (src/client/window_settings.hpp, #464), in a folder
// of the test's own.

#include "client/window_settings.hpp"
#include "common/app_name.hpp"

#include <catch2/catch_test_macros.hpp>

#include <expected>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>

namespace {

using am::client::kLibraryScreens;
using am::client::kTextSizes;
using am::client::kThemes;
using am::client::LibraryScreen;
using am::client::LibraryScreenKey;
using am::client::load_window_settings;
using am::client::read_window_settings_text;
using am::client::save_window_settings;
using am::client::TextSize;
using am::client::TextSizeChoice;
using am::client::Theme;
using am::client::ThemeId;
using am::client::window_settings_file;
using am::client::window_settings_folder;
using am::client::window_settings_text;
using am::client::WindowPlace;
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

// The line every file starts with, unless another theme was picked.
std::string usual_theme() { return "theme=" + std::string{kThemes[0].key}; }

} // namespace

TEST_CASE("only the usual window uses the settings folder (#542)", "[window_settings]") {
    using Found = std::expected<std::filesystem::path, std::error_code>;
    int asked = 0;
    const auto find = [&] {
        ++asked;
        return Found{"the-folder"};
    };
    const std::string usual{am::common::kDaemonName};
    CHECK(window_settings_folder(usual, find) == std::filesystem::path{"the-folder"});
    CHECK(asked == 1);
    for (const std::string& other : {std::string{"am-test-window"}, usual + "-2", std::string{}}) {
        CAPTURE(other);
        CHECK_FALSE(window_settings_folder(other, find).has_value());
    }
    CHECK(asked == 1); // asking makes the folder

    const auto none = [] {
        return Found{std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory))};
    };
    CHECK_FALSE(window_settings_folder(usual, none).has_value());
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

TEST_CASE("how albums and playlists are sorted is saved and read (#666)", "[window_settings]") {
    using am::client::ListSort;
    const Folder folder;
    const WindowSettings settings{.albums_sort = ListSort::Artist,
                                  .playlists_sort = ListSort::Added};
    CHECK(window_settings_text(settings) ==
          usual_theme() + "\nalbums_sort=artist\nplaylists_sort=added\n");
    CHECK(save_window_settings(folder.path(), settings).has_value());
    CHECK(load_window_settings(folder.path()) == settings);
    CHECK(read_window_settings_text("albums_sort=added\r\n").albums_sort == ListSort::Added);
    for (const char* unknown : {"albums_sort=", "albums_sort=size", "playlists_sort=artist"}) {
        CAPTURE(unknown);
        CHECK(read_window_settings_text(unknown) == WindowSettings{});
    }
}

TEST_CASE("where the window was survives being saved and read (#610)", "[window_settings]") {
    const Folder folder;
    WindowSettings settings{
        .theme = ThemeId::Paper,
        .place = am::client::WindowPlace{.x = -1200, .y = 40, .width = 900, .height = 700}};
    CHECK(window_settings_text(settings) == "theme=paper\nplace=-1200,40,900,700\n");
    CHECK(save_window_settings(folder.path(), settings).has_value());
    CHECK(load_window_settings(folder.path()) == settings);
    settings.place->maximized = true;
    CHECK(window_settings_text(settings) == "theme=paper\nplace=-1200,40,900,700\nmaximized=yes\n");
    CHECK(save_window_settings(folder.path(), settings).has_value());
    CHECK(load_window_settings(folder.path()) == settings);
}

TEST_CASE("a place that makes no sense is no place (#610)", "[window_settings]") {
    for (const char* bad :
         {"", "1", "1,2,3", "1,2,3,", "1,2,900,700,5", "1,2,900,700 ", "a,2,900,700", "1,2,0,700",
          "1,2,900,-700", "1;2;900;700", "1,2,900,100001", "-100001,2,900,700",
          "1,2,99999999999999999999,700"}) {
        CAPTURE(bad);
        CHECK_FALSE(am::client::read_window_place(bad).has_value());
        CHECK(read_window_settings_text("theme=rose\nmaximized=yes\nplace=" + std::string{bad}) ==
              WindowSettings{.theme = ThemeId::Rose});
    }
}

TEST_CASE("the mini player's place is kept apart from the window's (#672)", "[window_settings]") {
    const Folder folder;
    const WindowSettings settings{
        .theme = ThemeId::Paper,
        .place =
            am::client::WindowPlace{
                .x = 10, .y = 40, .width = 900, .height = 700, .maximized = true},
        .mini_place = am::client::WindowPlace{.x = 1500, .y = 40, .width = 400, .height = 160}};
    CHECK(window_settings_text(settings) ==
          "theme=paper\nplace=10,40,900,700\nmaximized=yes\nmini=1500,40,400,160\n");
    CHECK(save_window_settings(folder.path(), settings).has_value());
    CHECK(load_window_settings(folder.path()) == settings);

    // Only a mini one, and one that makes no sense.
    const auto only = read_window_settings_text("mini=1,2,400,160\nmaximized=yes\n");
    CHECK_FALSE(only.place.has_value());
    CHECK(only.mini_place == am::client::WindowPlace{.x = 1, .y = 2, .width = 400, .height = 160});
    CHECK_FALSE(read_window_settings_text("mini=1,2,0,160\n").mini_place.has_value());
}

TEST_CASE("the screen survives being saved and read (#684)", "[window_settings]") {
    const Folder folder;
    for (const LibraryScreenKey& screen : kLibraryScreens) {
        CAPTURE(screen.key);
        CHECK(save_window_settings(folder.path(), {.screen = screen.id}).has_value());
        CHECK(load_window_settings(folder.path()).screen == screen.id);
    }
    CHECK(window_settings_text({.screen = LibraryScreen::Albums}) ==
          usual_theme() + "\nscreen=albums\n");
    CHECK(window_settings_text({.screen = LibraryScreen::Playlists}) == usual_theme() + "\n");
}

TEST_CASE("the queue panel survives being saved and read (#727)", "[window_settings]") {
    const Folder folder;
    CHECK(save_window_settings(folder.path(), {.queue_open = true}).has_value());
    CHECK(load_window_settings(folder.path()).queue_open);
    CHECK(window_settings_text({.queue_open = true}) == usual_theme() + "\nqueue=open\n");
    CHECK_FALSE(read_window_settings_text("queue=closed\n").queue_open);
    CHECK_FALSE(read_window_settings_text("").queue_open);
}

TEST_CASE("an unknown screen is the usual one (#684)", "[window_settings]") {
    for (const char* bad :
         {"screen=", "screen=settings", "screen=Albums", "screen", "screen=albums "}) {
        CAPTURE(bad);
        CHECK(read_window_settings_text(bad) == WindowSettings{});
    }
    CHECK(read_window_settings_text("screen=home\r\n").screen == LibraryScreen::Home);
}

TEST_CASE("the time left is remembered, and the length is the usual one (#721)",
          "[window_settings]") {
    const Folder folder;
    CHECK(save_window_settings(folder.path(), {.time_left = true}).has_value());
    CHECK(load_window_settings(folder.path()).time_left);
    CHECK(window_settings_text({.time_left = true}) == usual_theme() + "\nclock=left\n");
    CHECK(window_settings_text({}) == usual_theme() + "\n");
    CHECK_FALSE(read_window_settings_text("clock=right\n").time_left);
    CHECK(read_window_settings_text("clock=left\r\n").time_left);
}

TEST_CASE("only what a window changed is saved over the file (#721)", "[window_settings]") {
    using am::client::save_window_changes;
    const Folder folder;
    const WindowSettings started{};
    // Another window has saved these since this one started.
    const WindowSettings theirs{.text_size = TextSize::Large, .queue_open = true};
    REQUIRE(save_window_settings(folder.path(), theirs).has_value());

    WindowSettings mine = started;
    mine.time_left = true;
    CHECK(save_window_changes(folder.path(), started, mine).has_value());
    WindowSettings both = theirs;
    both.time_left = true;
    CHECK(load_window_settings(folder.path()) == both);

    // Each setting is one that can change.
    const WindowSettings all{.theme = kThemes[1].id,
                             .text_size = TextSize::Small,
                             .time_left = false,
                             .place = WindowPlace{.x = 1, .y = 2, .width = 300, .height = 400},
                             .mini_place = WindowPlace{.x = 5, .y = 6, .width = 70, .height = 80},
                             .albums_sort = am::client::ListSort::Artist,
                             .playlists_sort = am::client::ListSort::Added,
                             .screen = LibraryScreen::Albums,
                             .queue_open = false};
    CHECK(save_window_changes(folder.path(), both, all).has_value());
    CHECK(load_window_settings(folder.path()) == all);

    // Nothing of ours changed: the file isn't touched.
    REQUIRE(save_window_settings(folder.path(), theirs).has_value());
    CHECK(save_window_changes(folder.path(), all, all).has_value());
    CHECK(load_window_settings(folder.path()) == theirs);
}

TEST_CASE("the text size survives being saved and read (#683)", "[window_settings]") {
    const Folder folder;
    for (const TextSizeChoice& size : kTextSizes) {
        CAPTURE(size.key);
        CHECK(save_window_settings(folder.path(), {.text_size = size.id}).has_value());
        CHECK(load_window_settings(folder.path()).text_size == size.id);
    }
    CHECK(window_settings_text({.text_size = TextSize::Large}) ==
          usual_theme() + "\ntext_size=large\n");
    CHECK(window_settings_text({.text_size = TextSize::Normal}) == usual_theme() + "\n");
}

TEST_CASE("an unknown text size is the normal one (#683)", "[window_settings]") {
    for (const char* bad :
         {"text_size=", "text_size=huge", "text_size=Large", "text_size", "text_size=large "}) {
        CAPTURE(bad);
        CHECK(read_window_settings_text(bad) == WindowSettings{});
    }
    CHECK(read_window_settings_text("text_size=small\r\n").text_size == TextSize::Small);
}
