#include "browser_files.hpp"
#include "pal/linux/browser_files_internal.hpp"
#include "pal/linux/browser_sandbox_internal.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

#include <sys/wait.h>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;

bool sysctl_off(const char* path) {
    std::ifstream in(path);
    std::string value;
    return in >> value && value == "0";
}

// A made-up system and home folder, to put CDMs in.
class Machine {
  public:
    Machine()
        : dir_(fs::temp_directory_path() / ("test_browser_files-" + std::to_string(::getpid()))) {
        fs::remove_all(dir_);
        fs::create_directories(root());
        fs::create_directories(home());
    }
    ~Machine() { fs::remove_all(dir_); }
    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;

    [[nodiscard]] fs::path root() const { return dir_ / "root"; }
    [[nodiscard]] fs::path home() const { return dir_ / "home"; }

    // The way Chromium lays one out: a manifest, and the library two folders down.
    static fs::path chromium_cdm(const fs::path& dir, std::string_view version) {
        return cdm(dir, dir / "_platform_specific/linux_x64/libwidevinecdm.so", version);
    }

    // The way Firefox does: both in one folder.
    static fs::path firefox_cdm(const fs::path& dir, std::string_view version) {
        return cdm(dir, dir / "libwidevinecdm.so", version);
    }

    [[nodiscard]] fs::path brave(std::string_view version) const {
        return chromium_cdm(home() / ".config/BraveSoftware/Brave-Browser/WidevineCdm" / version,
                            version);
    }

    [[nodiscard]] std::expected<fs::path, std::error_code> find() const {
        return am::pal::find_widevine_cdm(root(), home());
    }

  private:
    static fs::path cdm(const fs::path& dir, fs::path library, std::string_view version) {
        fs::create_directories(library.parent_path());
        std::ofstream(dir / "manifest.json")
            << "{\n  \"manifest_version\": 2,\n  \"version\": \"" << version << "\"\n}\n";
        std::ofstream(library) << "not really";
        return library;
    }

    fs::path dir_;
};

} // namespace

TEST_CASE("the executable's folder is the one this test program is in") {
    auto dir = am::pal::executable_dir();
    REQUIRE(dir.has_value());
    CHECK(*dir == fs::canonical("/proc/self/exe").parent_path());
    CHECK(fs::is_regular_file(*dir / "test_browser_files"));
}

TEST_CASE("this machine's Widevine CDM is a library, or it's reported missing") {
    auto cdm = am::pal::find_widevine_cdm();
    if (cdm) {
        CHECK(fs::is_regular_file(*cdm));
        CHECK(cdm->filename() == "libwidevinecdm.so");
    } else {
        CHECK(cdm.error() == std::errc::no_such_file_or_directory);
    }
}

TEST_CASE("with no copy of the CDM, it's reported missing") {
    const Machine machine;
    const auto cdm = machine.find();
    REQUIRE_FALSE(cdm.has_value());
    CHECK(cdm.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("the system's CDM comes before a newer one in a browser's folder") {
    const Machine machine;
    const fs::path system =
        Machine::chromium_cdm(machine.root() / "usr/lib/chromium/WidevineCdm", "4.10.1.0");
    (void)machine.brave("4.10.9999.0");
    CHECK(machine.find() == system);
}

TEST_CASE("of the browsers' copies, the newest version is taken") {
    const Machine machine;
    (void)machine.brave("4.10.999.0");
    const fs::path newer = machine.brave("4.10.3050.0"); // before "4.10.999.0" as text
    CHECK(machine.find() == newer);

    const fs::path firefox = Machine::firefox_cdm(
        machine.home() / ".mozilla/firefox/abc.default/gmp-widevinecdm/4.10.3100.0", "4.10.3100.0");
    CHECK(machine.find() == firefox);

    // Helium: no folder for the version.
    const fs::path helium = Machine::chromium_cdm(machine.home() / ".config/helium", "4.10.3200.0");
    CHECK(machine.find() == helium);

    const fs::path edge =
        Machine::chromium_cdm(machine.root() / "opt/microsoft/msedge/WidevineCdm", "4.10.3300.0");
    CHECK(machine.find() == edge);
}

TEST_CASE("the sandbox check follows this machine's user namespaces") {
    const bool namespaces = am::pal::linux_sandbox::user_namespaces_work();
    if (sysctl_off("/proc/sys/kernel/unprivileged_userns_clone") ||
        sysctl_off("/proc/sys/user/max_user_namespaces")) {
        CHECK_FALSE(namespaces);
    }
    CHECK(::waitpid(-1, nullptr, WNOHANG | __WALL) == -1);
}
