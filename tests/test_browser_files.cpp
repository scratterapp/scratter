#include "browser_files.hpp"
#include "pal/linux/browser_files_internal.hpp"
#include "pal/linux/browser_sandbox_internal.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include <sys/wait.h>

namespace {

namespace fs = std::filesystem;

bool sysctl_off(const char* path) {
    std::ifstream in(path);
    std::string value;
    return in >> value && value == "0";
}

} // namespace

TEST_CASE("the executable's folder is the one this test program is in") {
    auto dir = am::pal::executable_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == fs::canonical("/proc/self/exe").parent_path());
    CHECK(fs::is_regular_file(*dir / "test_browser_files"));
}

TEST_CASE("the Widevine CDM is found where a browser put it, or reported missing") {
    auto cdm = am::pal::find_widevine_cdm();
    if (cdm) {
        CHECK(fs::is_regular_file(*cdm / "manifest.json"));
    } else {
        CHECK(cdm.error() == std::errc::no_such_file_or_directory);
    }
}

TEST_CASE("the sandbox check follows this machine's user namespaces") {
    const bool namespaces = am::pal::linux_sandbox::user_namespaces_work();
    if (sysctl_off("/proc/sys/kernel/unprivileged_userns_clone") ||
        sysctl_off("/proc/sys/user/max_user_namespaces")) {
        CHECK_FALSE(namespaces);
    }
    CHECK(::waitpid(-1, nullptr, WNOHANG | __WALL) == -1);
}
