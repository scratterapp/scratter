// Tests for the Linux side of browser_files.hpp, including the sandbox check
// (browser_sandbox.cpp).
//
// browser_profile_dir() follows $XDG_CACHE_HOME, or $HOME without it, so each
// test points them at a fresh folder under the system temp folder and puts the
// old values back after.

#include "browser_files.hpp"
#include "pal/linux/browser_sandbox_internal.hpp"

#include "common/app_name.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <sys/stat.h>
#include <sys/wait.h>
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
        if (value) {
            setenv(name, value->c_str(), 1);
        } else {
            unsetenv(name);
        }
    }
    ~ScopedEnv() {
        if (old_) {
            setenv(name_, old_->c_str(), 1);
        } else {
            unsetenv(name_);
        }
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

  private:
    const char* name_;
    std::optional<std::string> old_;
};

// Sets XDG_CACHE_HOME to an empty temporary folder for as long as it lives,
// then deletes the folder and restores the variable.
class TempCacheHome {
  public:
    TempCacheHome()
        : root_(fs::temp_directory_path() / ("am_test_browser_files." + std::to_string(getpid()))) {
        std::error_code error;
        fs::remove_all(root_, error);
        fs::create_directories(root_, error);
        if (const char* old = std::getenv("XDG_CACHE_HOME")) {
            old_ = old;
        }
        setenv("XDG_CACHE_HOME", root_.c_str(), 1);
    }
    ~TempCacheHome() {
        if (old_) {
            setenv("XDG_CACHE_HOME", old_->c_str(), 1);
        } else {
            unsetenv("XDG_CACHE_HOME");
        }
        std::error_code error;
        fs::remove_all(root_, error);
    }
    TempCacheHome(const TempCacheHome&) = delete;
    TempCacheHome& operator=(const TempCacheHome&) = delete;

    [[nodiscard]] const fs::path& root() const { return root_; }

  private:
    fs::path root_;
    std::optional<std::string> old_;
};

// The permission bits of `path`, as in `ls -l` (0700 is rwx------).
fs::perms mode_of(const fs::path& path) { return fs::status(path).permissions() & fs::perms::mask; }

} // namespace

TEST_CASE("the browser profile goes under XDG_CACHE_HOME") {
    TempCacheHome home;
    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == home.root() / am::common::kAppName / "browser");
    CHECK(fs::is_directory(*dir));
}

TEST_CASE("only its owner can open the browser profile") {
    TempCacheHome home;
    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(mode_of(*dir) == fs::perms::owner_all);
}

TEST_CASE("a profile left readable by an older build is made private") {
    TempCacheHome home;
    const auto old_dir = home.root() / am::common::kAppName / "browser";
    fs::create_directories(old_dir);
    fs::permissions(old_dir, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                                 fs::perms::others_read | fs::perms::others_exec);
    REQUIRE(mode_of(old_dir) != fs::perms::owner_all);

    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(mode_of(*dir) == fs::perms::owner_all);
}

// The app's cache folder holds the profile, and whatever else goes there
// (a launcher's log, say), so it's the owner's alone too (#294).
TEST_CASE("only its owner can open the app's cache folder") {
    TempCacheHome home;
    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(mode_of(dir->parent_path()) == fs::perms::owner_all);
}

TEST_CASE("an app cache folder others could open is made private, and what's in it stays") {
    TempCacheHome home;
    const auto app_dir = home.root() / am::common::kAppName;
    fs::create_directories(app_dir);
    std::ofstream(app_dir / "launcher.log") << "a line\n";
    fs::permissions(app_dir, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                                 fs::perms::others_read | fs::perms::others_exec);
    REQUIRE(mode_of(app_dir) != fs::perms::owner_all);

    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(mode_of(app_dir) == fs::perms::owner_all);
    CHECK(fs::is_regular_file(app_dir / "launcher.log"));
}

TEST_CASE("without XDG_CACHE_HOME the browser profile goes under ~/.cache") {
    TempCacheHome home; // only for its folder, and to restore XDG_CACHE_HOME
    const ScopedEnv no_xdg("XDG_CACHE_HOME", std::nullopt);
    const ScopedEnv fake_home("HOME", home.root().string());

    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == home.root() / ".cache" / am::common::kAppName / "browser");
    CHECK(fs::is_directory(*dir));
}

TEST_CASE("a relative XDG_CACHE_HOME is ignored, as the XDG spec says") {
    TempCacheHome home;
    const ScopedEnv relative("XDG_CACHE_HOME", "relative/cache");
    const ScopedEnv fake_home("HOME", home.root().string());

    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == home.root() / ".cache" / am::common::kAppName / "browser");
}

TEST_CASE("with neither XDG_CACHE_HOME nor HOME there's no browser profile") {
    TempCacheHome home;
    const ScopedEnv no_xdg("XDG_CACHE_HOME", std::nullopt);
    const ScopedEnv no_home("HOME", std::nullopt);

    auto dir = am::pal::browser_profile_dir();
    REQUIRE_FALSE(dir.has_value());
    CHECK(dir.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("a cache folder that's really a file is reported") {
    TempCacheHome home;
    const fs::path file = home.root() / "not-a-folder";
    std::ofstream(file) << "x";
    const ScopedEnv xdg("XDG_CACHE_HOME", file.string());

    auto dir = am::pal::browser_profile_dir();
    REQUIRE_FALSE(dir.has_value());
    CHECK(dir.error());
}

TEST_CASE("the executable's folder is the one this test program is in") {
    auto dir = am::pal::executable_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == fs::canonical("/proc/self/exe").parent_path());
    CHECK(fs::is_regular_file(*dir / "test_browser_files"));
}

TEST_CASE("the Widevine CDM is found where a browser put it, or reported missing") {
    // Which one depends on this machine: a desktop with Chromium or Chrome has
    // it, a CI runner usually doesn't.
    auto cdm = am::pal::find_widevine_cdm();
    if (cdm) {
        CHECK(fs::is_regular_file(*cdm / "manifest.json"));
    } else {
        CHECK(cdm.error() == std::errc::no_such_file_or_directory);
    }
}

// check_browser_sandbox() and its steps (browser_sandbox_internal.hpp). This
// machine's kernel decides whether user namespaces work, so the steps after
// that are tested on their own, with helpers made up in a temporary folder.

namespace {

// An empty folder under the system temp folder while it lives.
class TempDir {
  public:
    explicit TempDir(std::string_view tag)
        : root_(fs::temp_directory_path() /
                ("am_test_sandbox." + std::string(tag) + "." + std::to_string(getpid()))) {
        std::error_code error;
        fs::remove_all(root_, error);
        fs::create_directories(root_, error);
    }
    ~TempDir() {
        std::error_code error;
        fs::remove_all(root_, error);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const fs::path& path() const { return root_; }

  private:
    fs::path root_;
};

// A chrome-sandbox the way our build leaves it: owned by whoever built it,
// mode 0755, no setuid bit.
fs::path make_unprivileged_helper(const fs::path& dir) {
    const auto helper = dir / "chrome-sandbox";
    std::ofstream(helper) << "#!/bin/sh\n";
    fs::permissions(helper, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                                fs::perms::others_read | fs::perms::others_exec);
    return helper;
}

// A program on this machine owned by root with the setuid bit and mode 4755,
// like a chrome-sandbox set up right. Empty if there's none.
fs::path system_setuid_program() {
    for (const char* candidate : {"/usr/bin/passwd", "/usr/bin/su", "/usr/bin/chsh", "/bin/su"}) {
        struct stat st{};
        if (::stat(candidate, &st) == 0 && st.st_uid == 0 && (st.st_mode & S_ISUID) != 0 &&
            (st.st_mode & S_IXOTH) != 0 && ::access(candidate, X_OK) == 0) {
            return candidate;
        }
    }
    return {};
}

bool contains(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

// "0" in a /proc/sys file that turns user namespaces off, if it's there.
bool sysctl_off(const char* path) {
    std::ifstream in(path);
    std::string value;
    return in >> value && value == "0";
}

} // namespace

TEST_CASE("with user namespaces the sandbox can start, whatever chrome-sandbox is like") {
    const TempDir dir("userns");
    CHECK(am::pal::linux_sandbox::check(true, {}).has_value());
    CHECK(am::pal::linux_sandbox::check(true, make_unprivileged_helper(dir.path())).has_value());
}

TEST_CASE("without user namespaces or a chrome-sandbox, the sandbox can't start") {
    const auto checked = am::pal::linux_sandbox::check(false, {});
    REQUIRE_FALSE(checked.has_value());
    CHECK(contains(checked.error(), "user namespaces"));
    CHECK(contains(checked.error(), "no chrome-sandbox"));
    CHECK(contains(checked.error(), "--no-sandbox"));
    CHECK(contains(checked.error(), am::common::kDaemonName));
}

TEST_CASE("a chrome-sandbox that isn't root's with mode 4755 is refused, and named") {
    // The CI failure in #144: our build's own chrome-sandbox, as it comes.
    const TempDir dir("unprivileged");
    const auto helper = make_unprivileged_helper(dir.path());
    const auto checked = am::pal::linux_sandbox::check(false, helper);
    REQUIRE_FALSE(checked.has_value());
    CHECK(contains(checked.error(), helper.string()));
    CHECK(contains(checked.error(), "4755"));
    CHECK(contains(checked.error(), "--no-sandbox"));
}

TEST_CASE("a chrome-sandbox that isn't there is refused") {
    const TempDir dir("missing");
    const auto checked = am::pal::linux_sandbox::check(false, dir.path() / "chrome-sandbox");
    REQUIRE_FALSE(checked.has_value());
    CHECK(contains(checked.error(), "missing"));
}

TEST_CASE("a chrome-sandbox owned by root with mode 4755 lets the sandbox start") {
    const auto setuid = system_setuid_program();
    if (setuid.empty()) {
        std::puts("AM_TEST_SKIPPED: no setuid root program here to stand in for chrome-sandbox");
        return;
    }
    CHECK(am::pal::linux_sandbox::check(false, setuid).has_value());
}

TEST_CASE("the chrome-sandbox next to the program comes before CHROME_DEVEL_SANDBOX") {
    const TempDir dir("next-to");
    const ScopedEnv devel("CHROME_DEVEL_SANDBOX", "/somewhere/else/chrome-sandbox");
    const auto helper = make_unprivileged_helper(dir.path());
    CHECK(am::pal::linux_sandbox::setuid_helper(dir.path()) == helper);
}

TEST_CASE("without one next to the program, CHROME_DEVEL_SANDBOX names the chrome-sandbox") {
    // Chromium only reads it for a program its user owns, as this test
    // usually is: not when someone else built it.
    struct stat self{};
    if (::stat("/proc/self/exe", &self) != 0 || self.st_uid != ::getuid()) {
        std::puts("AM_TEST_SKIPPED: this test program belongs to another user");
        return;
    }
    const TempDir dir("devel");
    {
        const ScopedEnv devel("CHROME_DEVEL_SANDBOX", "/somewhere/else/chrome-sandbox");
        CHECK(am::pal::linux_sandbox::setuid_helper(dir.path()) ==
              fs::path("/somewhere/else/chrome-sandbox"));
    }
    const ScopedEnv no_devel("CHROME_DEVEL_SANDBOX", std::nullopt);
    CHECK(am::pal::linux_sandbox::setuid_helper(dir.path()).empty());
}

TEST_CASE("the sandbox check follows this machine's user namespaces") {
    const bool namespaces = am::pal::linux_sandbox::user_namespaces_work();
    // Kernels that turn them off for normal users say so here; with either
    // set to 0 the check must find out.
    if (sysctl_off("/proc/sys/kernel/unprivileged_userns_clone") ||
        sysctl_off("/proc/sys/user/max_user_namespaces")) {
        CHECK_FALSE(namespaces);
    }
    // No chrome-sandbox in an empty folder, so it all comes down to them.
    const TempDir dir("machine");
    const ScopedEnv no_devel("CHROME_DEVEL_SANDBOX", std::nullopt);
    CHECK(am::pal::check_browser_sandbox(dir.path()).has_value() == namespaces);
    // Asking doesn't leave a child behind.
    CHECK(::waitpid(-1, nullptr, WNOHANG | __WALL) == -1);
}
