#include "common/app_name.hpp"
#include "settings_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <system_error>

TEST_CASE("the settings folder is there, in the app's own folder", "[settings_files]") {
    const auto dir = am::pal::settings_dir();
    REQUIRE(dir);
    CHECK(dir->is_absolute());
    CHECK(dir->filename() == "settings");
    CHECK(dir->parent_path().filename() == am::common::kAppName);
    std::error_code error;
    CHECK(std::filesystem::is_directory(*dir, error));
    CHECK(am::pal::settings_dir() == *dir);
}
