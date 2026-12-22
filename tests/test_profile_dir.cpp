// Which browser profile folder each daemon name gets
// (src/daemon/cef_host/profile_dir.hpp, #308). The daemon test starts two real
// CEFs side by side ("[daemon][cef]" in test_daemon.cpp).

#include "common/app_name.hpp"
#include "daemon/cef_host/profile_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

#include <sys/stat.h>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;

using am::common::kDaemonName;
using am::daemon::profile_dir_for;

// A folder of its own under the system temp folder, with the default daemon's
// profile in it, deleted at the end.
class TempProfiles {
  public:
    TempProfiles()
        : root_(fs::temp_directory_path() / ("am_test_profile_dir." + std::to_string(::getpid()))) {
        std::error_code error;
        fs::remove_all(root_, error);
        fs::create_directories(standard(), error);
    }
    ~TempProfiles() {
        std::error_code error;
        fs::remove_all(root_, error);
    }
    TempProfiles(const TempProfiles&) = delete;
    TempProfiles& operator=(const TempProfiles&) = delete;

    [[nodiscard]] fs::path parent() const { return root_ / "app"; }
    [[nodiscard]] fs::path standard() const { return parent() / "browser"; }
    [[nodiscard]] fs::path outside() const { return root_; }

  private:
    fs::path root_;
};

void write_file(const fs::path& file) {
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    std::ofstream(file) << "x";
    REQUIRE(fs::exists(file));
}

} // namespace

TEST_CASE("the default daemon keeps the profile it always had", "[profile_dir]") {
    const TempProfiles temp;
    write_file(temp.standard() / "Default" / "Cookies");
    const auto dir = profile_dir_for(temp.standard(), kDaemonName);
    REQUIRE(dir.has_value());
    CHECK(*dir == temp.standard());
    // What to clear there is pal::browser_profile_dir()'s to say (#266).
    CHECK(fs::exists(temp.standard() / "Default" / "Cookies"));
}

TEST_CASE("each other name gets a folder of its own, only its owner's", "[profile_dir]") {
    const TempProfiles temp;
    const auto one = profile_dir_for(temp.standard(), "one");
    const auto two = profile_dir_for(temp.standard(), "two");
    REQUIRE(one.has_value());
    REQUIRE(two.has_value());
    CHECK(*one == temp.parent() / "browser-one");
    CHECK(*two == temp.parent() / "browser-two");
    for (const auto& dir : {*one, *two}) {
        struct stat info{};
        REQUIRE(::stat(dir.c_str(), &info) == 0);
        CHECK((info.st_mode & 07777U) == 0700);
    }

    // One left open to others is closed again.
    REQUIRE(::chmod(one->c_str(), 0755) == 0);
    REQUIRE(profile_dir_for(temp.standard(), "one").has_value());
    struct stat info{};
    REQUIRE(::stat(one->c_str(), &info) == 0);
    CHECK((info.st_mode & 07777U) == 0700);
}

TEST_CASE("no name leads out of the profiles' folder", "[profile_dir]") {
    const TempProfiles temp;
    for (const std::string_view name :
         {std::string_view{""}, std::string_view{"/"}, std::string_view{"/tmp/x"},
          std::string_view{"../x"}, std::string_view{"x/../../y"}, std::string_view{"a/b"},
          std::string_view{"..\\x"}, std::string_view{"a\0b", 3}}) {
        INFO(name);
        const auto dir = profile_dir_for(temp.standard(), name);
        REQUIRE_FALSE(dir.has_value());
        CHECK(dir.error() == std::errc::invalid_argument);
    }
    // The endpoint takes names made of dots, so these do get a folder.
    for (const std::string name : {".", "..", "..."}) {
        INFO(name);
        const auto dir = profile_dir_for(temp.standard(), name);
        REQUIRE(dir.has_value());
        CHECK(fs::canonical(*dir).parent_path() == fs::canonical(temp.parent()));
    }
}

TEST_CASE("a named profile starts without the last run's storage", "[profile_dir]") {
    const TempProfiles temp;
    const auto dir = temp.parent() / "browser-again";
    write_file(dir / "Default" / "Cookies");
    write_file(dir / ".org.chromium.Chromium.Ab12Cd");
    write_file(dir / ".org.chromium.Chromium.");
    write_file(dir / "cef.log");
    // A link among them goes, not what it points at.
    write_file(temp.outside() / "kept" / "file");
    fs::create_directory_symlink(temp.outside() / "kept", dir / ".org.chromium.Chromium.link");

    REQUIRE(profile_dir_for(temp.standard(), "again") == dir);
    CHECK_FALSE(fs::exists(dir / "Default"));
    CHECK_FALSE(fs::exists(dir / ".org.chromium.Chromium.Ab12Cd"));
    CHECK_FALSE(fs::is_symlink(dir / ".org.chromium.Chromium.link"));
    CHECK(fs::exists(dir / ".org.chromium.Chromium."));
    CHECK(fs::exists(dir / "cef.log"));
    CHECK(fs::exists(temp.outside() / "kept" / "file"));
}

TEST_CASE("a symlink where the profile folder goes is refused, never followed", "[profile_dir]") {
    const TempProfiles temp;
    const auto target = temp.outside() / "elsewhere";
    write_file(target / "Default" / "Cookies");
    REQUIRE(::chmod(target.c_str(), 0755) == 0);
    fs::create_directory_symlink(target, temp.parent() / "browser-linked");

    const auto dir = profile_dir_for(temp.standard(), "linked");
    REQUIRE_FALSE(dir.has_value());
    CHECK(dir.error() == std::errc::not_a_directory);
    CHECK(fs::exists(target / "Default" / "Cookies"));
    struct stat info{};
    REQUIRE(::stat(target.c_str(), &info) == 0);
    CHECK((info.st_mode & 07777U) == 0755);
}

TEST_CASE("a profile folder that can't be made is an error", "[profile_dir]") {
    const TempProfiles temp;
    write_file(temp.parent() / "browser-file"); // a file where the folder would go
    CHECK_FALSE(profile_dir_for(temp.standard(), "file").has_value());
    CHECK_FALSE(profile_dir_for(temp.outside() / "missing" / "browser", "x").has_value());
    CHECK_FALSE(profile_dir_for("browser", "x").has_value());
}
