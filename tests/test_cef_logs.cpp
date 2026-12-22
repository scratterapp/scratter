// CEF's log files, created owner-only before CEF opens them
// (pal::make_owner_only(), #294 and #312). The daemon test checks the logs
// after a real CEF start ("[daemon][cef]" in test_daemon.cpp).

#include "browser_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include <sys/stat.h>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;

using am::pal::make_owner_only;

// A folder of its own under the system temp folder, deleted at the end.
class TempDir {
  public:
    explicit TempDir(const std::string& tag)
        : path_(fs::temp_directory_path() /
                ("am_test_cef_logs." + tag + "." + std::to_string(::getpid()))) {
        std::error_code error;
        fs::remove_all(path_, error);
        fs::create_directories(path_, error);
    }
    ~TempDir() {
        std::error_code error;
        fs::remove_all(path_, error);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const fs::path& path() const { return path_; }

  private:
    fs::path path_;
};

// The file's permission bits, as stat() gives them.
mode_t mode_of(const fs::path& file) {
    struct stat info{};
    REQUIRE(::stat(file.c_str(), &info) == 0);
    return info.st_mode & 07777U;
}

std::string read_file(const fs::path& file) {
    std::ifstream in(file);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

TEST_CASE("a missing log is created empty and owner-only", "[cef_logs]") {
    const TempDir dir("missing");
    const auto log = dir.path() / "cef.log";
    REQUIRE(make_owner_only(log).has_value());
    CHECK(fs::is_regular_file(log));
    CHECK(fs::file_size(log) == 0);
    CHECK(mode_of(log) == 0600);
}

TEST_CASE("a log anyone could read keeps its lines and becomes owner-only", "[cef_logs]") {
    const TempDir dir("existing");
    const auto log = dir.path() / "chrome_debug.log";
    std::ofstream(log) << "an earlier run's line\n";
    REQUIRE(::chmod(log.c_str(), 0644) == 0);

    REQUIRE(make_owner_only(log).has_value());
    CHECK(read_file(log) == "an earlier run's line\n");
    CHECK(mode_of(log) == 0600);
}

TEST_CASE("a log in a folder that isn't there fails and says why", "[cef_logs]") {
    const TempDir dir("no_folder");
    const auto log = dir.path() / "gone" / "cef.log";
    const auto made = make_owner_only(log);
    REQUIRE_FALSE(made.has_value());
    CHECK(made.error() == std::errc::no_such_file_or_directory);
    CHECK_FALSE(fs::exists(log));
}

TEST_CASE("a new log is 0600 whatever the umask", "[cef_logs]") {
    const TempDir dir("umask");
    for (const mode_t mask : {mode_t{0}, mode_t{0777}}) {
        const auto log = dir.path() / ("cef." + std::to_string(mask) + ".log");
        const mode_t before = ::umask(mask);
        const auto made = make_owner_only(log);
        ::umask(before);
        REQUIRE(made.has_value());
        CHECK(mode_of(log) == 0600);
    }
}

TEST_CASE("a symlink in a log's place is refused and its target is untouched", "[cef_logs]") {
    const TempDir dir("symlink");
    const auto target = dir.path() / "target";
    std::ofstream(target) << "not a log\n";
    REQUIRE(::chmod(target.c_str(), 0644) == 0);
    const auto log = dir.path() / "cef.log";
    fs::create_symlink(target, log);

    const auto made = make_owner_only(log);
    REQUIRE_FALSE(made.has_value());
    CHECK(made.error() == std::errc::too_many_symbolic_link_levels);
    CHECK(fs::is_symlink(log));
    CHECK(read_file(target) == "not a log\n");
    CHECK(mode_of(target) == 0644);
}

TEST_CASE("a symlink to nothing in a log's place creates nothing", "[cef_logs]") {
    const TempDir dir("dangling");
    const auto target = dir.path() / "target";
    const auto log = dir.path() / "cef.log";
    fs::create_symlink(target, log);

    CHECK_FALSE(make_owner_only(log).has_value());
    CHECK_FALSE(fs::exists(target));
}

TEST_CASE("a FIFO in a log's place is refused without waiting for it", "[cef_logs]") {
    const TempDir dir("fifo");
    const auto log = dir.path() / "cef.log";
    REQUIRE(::mkfifo(log.c_str(), 0644) == 0);

    const auto made = make_owner_only(log);
    REQUIRE_FALSE(made.has_value());
    CHECK(made.error() == std::errc::invalid_argument);
    CHECK(fs::is_fifo(log));
}

TEST_CASE("a hard link in a log's place is refused and the file keeps its mode", "[cef_logs]") {
    const TempDir dir("hardlink");
    const auto other = dir.path() / "other";
    std::ofstream(other) << "not a log\n";
    REQUIRE(::chmod(other.c_str(), 0644) == 0);
    const auto log = dir.path() / "cef.log";
    fs::create_hard_link(other, log);

    const auto made = make_owner_only(log);
    REQUIRE_FALSE(made.has_value());
    CHECK(made.error() == std::errc::too_many_links);
    CHECK(mode_of(other) == 0644);
}
