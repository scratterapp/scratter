// Tests for the Linux side of browser_files.hpp, including the sandbox check
// (browser_sandbox.cpp).
//
// browser_profile_dir() puts the profile in $XDG_RUNTIME_DIR when that's a
// private tmpfs, else under $XDG_CACHE_HOME or $HOME, so each test points them
// at fresh folders (the runtime one under /dev/shm, a tmpfs) and puts the old
// values back after. None touches the real ones.

#include "browser_files.hpp"
#include "pal/linux/browser_files_internal.hpp"
#include "pal/linux/browser_sandbox_internal.hpp"

#include "common/app_name.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <spawn.h>
#include <sys/prctl.h>
#include <sys/socket.h>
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
    // Without a runtime folder the profile stays under the cache folder, and
    // nothing goes in the real one.
    ScopedEnv no_runtime_{"XDG_RUNTIME_DIR", std::nullopt};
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

// The profile in memory (#266): which $XDG_RUNTIME_DIR it accepts, and what
// it deletes of the profile older builds kept under the cache folder
// (browser_files_internal.hpp).

namespace {

namespace profile = am::pal::linux_profile;

// A private folder on /dev/shm (a tmpfs) as $XDG_RUNTIME_DIR, and a fresh
// cache folder, for as long as it lives. `usable` is false on a machine whose
// /dev/shm isn't a tmpfs; the tests that need it skip there.
class TempRuntimeDir {
  public:
    TempRuntimeDir() {
        std::string name = "/dev/shm/am_test_runtime.XXXXXX";
        if (::mkdtemp(name.data()) != nullptr) { // 0700, ours
            root_ = name;
            const auto facts = profile::folder_facts(root_);
            usable_ = facts && facts->tmpfs;
        }
        runtime_.emplace("XDG_RUNTIME_DIR", root_.string());
    }
    ~TempRuntimeDir() {
        std::error_code error;
        fs::remove_all(root_, error);
    }
    TempRuntimeDir(const TempRuntimeDir&) = delete;
    TempRuntimeDir& operator=(const TempRuntimeDir&) = delete;

    [[nodiscard]] const fs::path& root() const { return root_; }
    [[nodiscard]] bool usable() const { return usable_; }

  private:
    TempCacheHome cache_; // also unsets XDG_RUNTIME_DIR, so it comes first
    fs::path root_;
    bool usable_ = false;
    std::optional<ScopedEnv> runtime_;
};

bool skip_without_tmpfs(const TempRuntimeDir& runtime) {
    if (!runtime.usable()) {
        std::printf("AM_TEST_SKIPPED: /dev/shm isn't a tmpfs here\n");
        return true;
    }
    return false;
}

void write_file(const fs::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
    out.close();
    REQUIRE(out.good());
}

bool exists_as_link_or_file(const fs::path& path) {
    std::error_code error;
    return fs::symlink_status(path, error).type() != fs::file_type::not_found;
}

// A profile like the ones builds before #266 left under the cache folder:
// cookies and local storage in Default/, a Chromium temporary file, and what
// a profile on disk keeps between starts.
fs::path plant_old_profile(const fs::path& cache) {
    const auto old = cache / am::common::kAppName / "browser";
    REQUIRE(fs::create_directories(old / "Default" / "Local Storage" / "leveldb"));
    write_file(old / "Default" / "Local Storage" / "leveldb" / "000003.log", "token");
    write_file(old / "Default" / "Cookies", "cookies");
    write_file(old / ".org.chromium.Chromium.abc123", "partial write");
    REQUIRE(fs::create_directory(old / "WidevineCdm"));
    write_file(old / "WidevineCdm" / "latest-component-updated-widevine-cdm", "{}");
    write_file(old / "Local State", "{}");
    return old;
}

std::string this_host() {
    std::array<char, HOST_NAME_MAX + 1> host{};
    REQUIRE(::gethostname(host.data(), host.size()) == 0);
    return host.data();
}

// A SingletonLock in `profile` pointing at `target`, as Chromium makes it.
void lock_profile(const fs::path& profile, const std::string& target) {
    std::error_code error;
    fs::create_symlink(target, profile / "SingletonLock", error);
    REQUIRE_FALSE(error);
}

// The pid of a process that has exited and been reaped.
pid_t gone_pid() {
    const pid_t child = ::fork();
    if (child == 0) {
        ::_exit(0);
    }
    int status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    return child;
}

// A child process, killed and reaped at the end. `input`, if given, is our end
// of what it reads from, closed after.
class ChildProcess {
  public:
    explicit ChildProcess(pid_t pid, int input = -1) : pid_(pid), input_(input) {}
    ~ChildProcess() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            ::waitpid(pid_, nullptr, 0);
        }
        if (input_ >= 0) {
            ::close(input_);
        }
    }
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    [[nodiscard]] pid_t pid() const { return pid_; }

  private:
    pid_t pid_;
    int input_;
};

// Starts `cat`, a program that isn't ours, with `open_file` open if given.
// posix_spawnp() returns while the kernel is still switching the child to its
// new program, when /proc/<pid>/exe can still name this one (#536). So this
// sends `cat` a byte and waits for it to come back, which only `cat` does.
ChildProcess start_other_program(const std::optional<fs::path>& open_file = std::nullopt) {
    std::array<int, 2> ends{};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()) == 0);
    std::string name = "cat";
    std::array<char*, 2> argv = {name.data(), nullptr};
    posix_spawn_file_actions_t actions;
    REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
    CHECK(::posix_spawn_file_actions_adddup2(&actions, ends[1], STDIN_FILENO) == 0);
    CHECK(::posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO) == 0);
    if (open_file) {
        CHECK(::posix_spawn_file_actions_addopen(&actions, 9, open_file->c_str(), O_RDONLY, 0) ==
              0);
    }
    pid_t pid = -1;
    const int error = ::posix_spawnp(&pid, name.c_str(), &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(ends[1]);
    REQUIRE(error == 0);
    char byte = 'x';
    CHECK(::write(ends[0], &byte, 1) == 1);
    CHECK(::read(ends[0], &byte, 1) == 1);
    return ChildProcess(pid, ends[0]);
}

// Starts another process of this test program, as another daemon would be.
// `hidden` keeps others from reading its /proc/<pid>/exe and fd, and `name`
// renames it.
pid_t start_own_program(bool hidden = false, const char* name = nullptr) {
    std::array<int, 2> ready{};
    REQUIRE(::pipe(ready.data()) == 0);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (hidden) {
            ::prctl(PR_SET_DUMPABLE, 0);
        }
        if (name != nullptr) {
            ::prctl(PR_SET_NAME, name);
        }
        ::close(ready[0]);
        ::close(ready[1]);
        for (;;) {
            ::pause();
        }
    }
    ::close(ready[1]);
    char byte = 0;
    CHECK(::read(ready[0], &byte, 1) == 0); // the end of the pipe: the child is set up
    ::close(ready[0]);
    REQUIRE(pid > 0);
    return pid;
}

// Facts for usable_runtime_dir(), without a real folder.
template <bool Directory, bool Tmpfs, bool Ours, bool Private>
std::expected<profile::FolderFacts, std::error_code> facts_of(const fs::path& /*dir*/) {
    return profile::FolderFacts{
        .directory = Directory, .tmpfs = Tmpfs, .ours = Ours, .private_to_us = Private};
}

std::expected<profile::FolderFacts, std::error_code> missing_folder(const fs::path& /*dir*/) {
    return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
}

} // namespace

TEST_CASE("a private tmpfs runtime folder is used for the profile") {
    const auto used =
        profile::usable_runtime_dir("/run/user/1000", facts_of<true, true, true, true>);
    REQUIRE(used.has_value());
    CHECK(*used == "/run/user/1000");
}

TEST_CASE("a runtime folder that's unset, empty or relative isn't used") {
    const auto all_good = facts_of<true, true, true, true>;
    CHECK_FALSE(profile::usable_runtime_dir(nullptr, all_good).has_value());
    CHECK_FALSE(profile::usable_runtime_dir("", all_good).has_value());
    CHECK_FALSE(profile::usable_runtime_dir("run/user/1000", all_good).has_value());
}

TEST_CASE("a runtime folder that's on disk, not ours or open to others isn't used") {
    const char* dir = "/run/user/1000";
    CHECK_FALSE(profile::usable_runtime_dir(dir, facts_of<true, false, true, true>).has_value());
    CHECK_FALSE(profile::usable_runtime_dir(dir, facts_of<true, true, false, true>).has_value());
    CHECK_FALSE(profile::usable_runtime_dir(dir, facts_of<true, true, true, false>).has_value());
    CHECK_FALSE(profile::usable_runtime_dir(dir, facts_of<false, true, true, true>).has_value());
    CHECK_FALSE(profile::usable_runtime_dir(dir, missing_folder).has_value());
}

TEST_CASE("the facts about a real folder on /dev/shm say tmpfs, ours, private") {
    const TempRuntimeDir runtime;
    if (skip_without_tmpfs(runtime)) {
        return;
    }
    const auto facts = profile::folder_facts(runtime.root());
    REQUIRE(facts.has_value());
    CHECK(facts->directory);
    CHECK(facts->tmpfs);
    CHECK(facts->ours);
    CHECK(facts->private_to_us);

    fs::permissions(runtime.root(), fs::perms::group_read | fs::perms::group_exec,
                    fs::perm_options::add);
    const auto opened = profile::folder_facts(runtime.root());
    REQUIRE(opened.has_value());
    CHECK_FALSE(opened->private_to_us);
}

TEST_CASE("the facts about a folder on disk don't say tmpfs") {
    // The build folder this test runs in, which is on disk on any machine
    // that builds; skipped where it isn't.
    const auto facts = profile::folder_facts(fs::current_path());
    REQUIRE(facts.has_value());
    if (facts->tmpfs) {
        std::printf("AM_TEST_SKIPPED: the build folder is on a tmpfs\n");
        return;
    }
    CHECK(facts->directory);
}

TEST_CASE("with a private tmpfs runtime folder the profile goes there, private") {
    const TempRuntimeDir runtime;
    if (skip_without_tmpfs(runtime)) {
        return;
    }
    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == runtime.root() / am::common::kAppName / "browser");
    CHECK(fs::is_directory(*dir));
    CHECK(mode_of(*dir) == fs::perms::owner_all);
    CHECK(mode_of(dir->parent_path()) == fs::perms::owner_all);
    // Nothing made under the cache folder.
    const char* cache = std::getenv("XDG_CACHE_HOME");
    REQUIRE(cache != nullptr);
    CHECK_FALSE(fs::exists(fs::path(cache) / am::common::kAppName));
}

TEST_CASE("a runtime folder open to others leaves the profile under the cache folder") {
    const TempRuntimeDir runtime;
    if (skip_without_tmpfs(runtime)) {
        return;
    }
    fs::permissions(runtime.root(), fs::perms::others_exec, fs::perm_options::add);
    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    const char* cache = std::getenv("XDG_CACHE_HOME");
    REQUIRE(cache != nullptr);
    CHECK(*dir == fs::path(cache) / am::common::kAppName / "browser");
}

TEST_CASE("with the profile in memory the old one under the cache folder goes entirely") {
    const TempRuntimeDir runtime;
    if (skip_without_tmpfs(runtime)) {
        return;
    }
    const char* cache = std::getenv("XDG_CACHE_HOME");
    REQUIRE(cache != nullptr);
    const auto old = plant_old_profile(cache);
    // A link out of the old profile: deleted as a link, never followed.
    REQUIRE(fs::create_directories(runtime.root() / "elsewhere"));
    write_file(runtime.root() / "elsewhere" / "keep.txt", "keep");
    fs::create_directory_symlink(runtime.root() / "elsewhere", old / "Default" / "link");

    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == runtime.root() / am::common::kAppName / "browser");
    CHECK_FALSE(exists_as_link_or_file(old));
    CHECK(fs::is_regular_file(runtime.root() / "elsewhere" / "keep.txt"));
}

TEST_CASE("an old profile a running browser has open is kept until the next start") {
    const TempRuntimeDir runtime;
    if (skip_without_tmpfs(runtime)) {
        return;
    }
    const char* cache = std::getenv("XDG_CACHE_HOME");
    REQUIRE(cache != nullptr);
    const auto old = plant_old_profile(cache);
    const ChildProcess browser(start_own_program());
    lock_profile(old, this_host() + "-" + std::to_string(browser.pid()));

    REQUIRE(am::pal::browser_profile_dir().has_value());
    CHECK(fs::is_regular_file(old / "Default" / "Cookies"));

    // Once that browser has gone, the next start deletes it.
    fs::remove(old / "SingletonLock");
    lock_profile(old, this_host() + "-" + std::to_string(gone_pid()));
    REQUIRE(am::pal::browser_profile_dir().has_value());
    CHECK_FALSE(exists_as_link_or_file(old));
}

TEST_CASE("with the profile on disk each start deletes its cookies and storage") {
    const TempCacheHome home;
    const auto old = plant_old_profile(home.root());

    auto dir = am::pal::browser_profile_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == old);
    CHECK_FALSE(exists_as_link_or_file(old / "Default"));
    CHECK_FALSE(exists_as_link_or_file(old / ".org.chromium.Chromium.abc123"));
    CHECK(fs::is_regular_file(old / "WidevineCdm" / "latest-component-updated-widevine-cdm"));
    CHECK(fs::is_regular_file(old / "Local State"));
}

TEST_CASE("with the profile on disk and a browser using it, nothing is deleted") {
    // Another daemon (another --name) shares the profile.
    const TempCacheHome home;
    const auto old = plant_old_profile(home.root());
    const ChildProcess browser(start_own_program());
    lock_profile(old, this_host() + "-" + std::to_string(browser.pid()));

    REQUIRE(am::pal::browser_profile_dir().has_value());
    CHECK(fs::is_regular_file(old / "Default" / "Cookies"));
    CHECK(fs::is_regular_file(old / ".org.chromium.Chromium.abc123"));
}

TEST_CASE("a SingletonLock says whether a browser still has the profile open") {
    const TempCacheHome home;
    const auto dir = home.root() / "profile";
    REQUIRE(fs::create_directory(dir));
    CHECK(profile::profile_lock(dir) == profile::ProfileLock::none);

    const ChildProcess browser(start_own_program());
    lock_profile(dir, this_host() + "-" + std::to_string(browser.pid()));
    CHECK(profile::profile_lock(dir) == profile::ProfileLock::live);
    fs::remove(dir / "SingletonLock");

    lock_profile(dir, this_host() + "-" + std::to_string(gone_pid()));
    CHECK(profile::profile_lock(dir) == profile::ProfileLock::dead);
    fs::remove(dir / "SingletonLock");

    // Another machine's browser (a profile on a shared home): can't tell.
    lock_profile(dir, "not-" + this_host() + "-1");
    CHECK(profile::profile_lock(dir) == profile::ProfileLock::live);
    fs::remove(dir / "SingletonLock");

    // A link we can't make sense of.
    const std::array<std::string, 4> unreadable = {"garbage", "-", this_host() + "-",
                                                   this_host() + "-12x"};
    for (const auto& target : unreadable) {
        lock_profile(dir, target);
        CHECK(profile::profile_lock(dir) == profile::ProfileLock::live);
        fs::remove(dir / "SingletonLock");
    }
}

TEST_CASE("a stale SingletonLock naming an unrelated process doesn't keep the profile (#311)") {
    const TempCacheHome home;
    const auto old = plant_old_profile(home.root());
    const ChildProcess other = start_other_program();
    lock_profile(old, this_host() + "-" + std::to_string(other.pid()));
    CHECK(profile::profile_lock(old) == profile::ProfileLock::dead);

    REQUIRE(am::pal::browser_profile_dir().has_value());
    CHECK_FALSE(exists_as_link_or_file(old / "Default"));
}

TEST_CASE("a browser of any name with the profile open keeps it (#311)") {
    const TempCacheHome home;
    const auto old = plant_old_profile(home.root());
    const ChildProcess browser = start_other_program(old / "Default" / "Cookies");
    lock_profile(old, this_host() + "-" + std::to_string(browser.pid()));
    CHECK(profile::profile_lock(old) == profile::ProfileLock::live);

    REQUIRE(am::pal::browser_profile_dir().has_value());
    CHECK(fs::is_regular_file(old / "Default" / "Cookies"));
}

TEST_CASE("a SingletonLock naming the process that's asking is stale (#311)") {
    const TempCacheHome home;
    lock_profile(home.root(), this_host() + "-" + std::to_string(::getpid()));
    CHECK(profile::profile_lock(home.root()) == profile::ProfileLock::dead);
}

TEST_CASE("a process that hides its files counts only if it has our name (#311)") {
    const TempCacheHome home;
    const ChildProcess ours(start_own_program(true));
    const ChildProcess other(start_own_program(true, "ssh-agent"));
    std::error_code error;
    const auto exe = fs::read_symlink("/proc/" + std::to_string(other.pid()) + "/exe", error);
    if (!exe.empty()) {
        std::puts("AM_TEST_SKIPPED: this user can look into any process");
        return;
    }
    lock_profile(home.root(), this_host() + "-" + std::to_string(ours.pid()));
    CHECK(profile::profile_lock(home.root()) == profile::ProfileLock::live);
    fs::remove(home.root() / "SingletonLock");

    lock_profile(home.root(), this_host() + "-" + std::to_string(other.pid()));
    CHECK(profile::profile_lock(home.root()) == profile::ProfileLock::dead);
}

TEST_CASE("our SingletonLock naming another user's process is stale (#311)") {
    if (::kill(1, 0) == 0 || errno != EPERM) {
        std::puts("AM_TEST_SKIPPED: process 1 isn't another user's here");
        return;
    }
    const TempCacheHome home;
    lock_profile(home.root(), this_host() + "-1");
    CHECK(profile::profile_lock(home.root()) == profile::ProfileLock::dead);
}

TEST_CASE("a SingletonLock naming a browser that exited but wasn't reaped is stale (#311)") {
    const TempCacheHome home;
    const pid_t child = ::fork();
    if (child == 0) {
        ::_exit(0);
    }
    REQUIRE(child > 0);
    siginfo_t info{};
    // WNOWAIT leaves it a zombie.
    const int waited = ::waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOWAIT);
    lock_profile(home.root(), this_host() + "-" + std::to_string(child));
    CHECK(waited == 0);
    CHECK(profile::profile_lock(home.root()) == profile::ProfileLock::dead);
    CHECK(::waitpid(child, nullptr, 0) == child);
}

TEST_CASE("what happens to the old profile depends on the lock and where the new one is") {
    using enum profile::OldProfileAction;
    using enum profile::ProfileLock;
    STATIC_CHECK(profile::old_profile_action(true, none) == remove_all);
    STATIC_CHECK(profile::old_profile_action(true, dead) == remove_all);
    STATIC_CHECK(profile::old_profile_action(true, live) == keep_in_use);
    STATIC_CHECK(profile::old_profile_action(false, none) == remove_stale);
    STATIC_CHECK(profile::old_profile_action(false, dead) == remove_stale);
    STATIC_CHECK(profile::old_profile_action(false, live) == keep_in_use);
}

TEST_CASE("only the old profile and Chromium's temporary files are stale") {
    CHECK(profile::is_stale_profile_entry("Default"));
    CHECK(profile::is_stale_profile_entry(".org.chromium.Chromium.0tcsPd"));
    CHECK_FALSE(profile::is_stale_profile_entry("WidevineCdm"));
    CHECK_FALSE(profile::is_stale_profile_entry("cef.log"));
    CHECK_FALSE(profile::is_stale_profile_entry("Local State"));
    CHECK_FALSE(profile::is_stale_profile_entry("SingletonLock"));
    CHECK_FALSE(profile::is_stale_profile_entry(""));
    CHECK_FALSE(profile::is_stale_profile_entry("Default2"));
    CHECK_FALSE(profile::is_stale_profile_entry(".org.chromium.Chromium."));
}

TEST_CASE("a profile folder that isn't there has nothing to delete") {
    const TempCacheHome home;
    CHECK(profile::remove_stale_entries(home.root() / "missing").empty());
    CHECK(profile::remove_profile(home.root() / "missing").empty());
}

TEST_CASE("a profile folder that can't be listed is reported") {
    const TempCacheHome home;
    write_file(home.root() / "file", "not a folder");
    const auto failures = profile::remove_stale_entries(home.root() / "file");
    REQUIRE(failures.size() == 1);
    CHECK(failures[0].path == home.root() / "file");
    CHECK(failures[0].error);
    CHECK(fs::is_regular_file(home.root() / "file"));
}

TEST_CASE("stale entries that are symlinks are deleted as links, never followed") {
    const TempCacheHome home;
    const fs::path& dir = home.root();
    REQUIRE(fs::create_directories(dir / "elsewhere" / "inner"));
    write_file(dir / "elsewhere" / "inner" / "keep.txt", "keep");
    write_file(dir / "elsewhere" / "file.txt", "keep");
    const fs::path old = dir / "profile";
    REQUIRE(fs::create_directory(old));
    fs::create_directory_symlink(dir / "elsewhere", old / "Default");
    fs::create_symlink(dir / "elsewhere" / "file.txt", old / ".org.chromium.Chromium.lnk");
    REQUIRE(fs::create_directory(old / ".org.chromium.Chromium.dir"));
    fs::create_directory_symlink(dir / "elsewhere", old / ".org.chromium.Chromium.dir" / "in");

    CHECK(profile::remove_stale_entries(old).empty());

    CHECK_FALSE(exists_as_link_or_file(old / "Default"));
    CHECK_FALSE(exists_as_link_or_file(old / ".org.chromium.Chromium.lnk"));
    CHECK_FALSE(exists_as_link_or_file(old / ".org.chromium.Chromium.dir"));
    CHECK(fs::is_regular_file(dir / "elsewhere" / "inner" / "keep.txt"));
    CHECK(fs::is_regular_file(dir / "elsewhere" / "file.txt"));
}

TEST_CASE("an old profile that's a symlink is deleted as a link, never followed") {
    const TempCacheHome home;
    const fs::path& dir = home.root();
    REQUIRE(fs::create_directories(dir / "elsewhere"));
    write_file(dir / "elsewhere" / "keep.txt", "keep");
    fs::create_directory_symlink(dir / "elsewhere", dir / "profile");

    CHECK(profile::remove_profile(dir / "profile").empty());

    CHECK_FALSE(exists_as_link_or_file(dir / "profile"));
    CHECK(fs::is_regular_file(dir / "elsewhere" / "keep.txt"));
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
