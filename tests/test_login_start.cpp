// login_start.hpp on Linux (#444). Each case points XDG_CONFIG_HOME and HOME at a fresh temporary
// folder first, so none touches a real login entry.

#include "common/app_name.hpp"
#include "login_start.hpp"
#include "private_bus.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

namespace {

namespace fs = std::filesystem;

// A temporary folder with XDG_CONFIG_HOME and HOME in it, and a file that stands in for am-ui.
class OwnHome {
  public:
    OwnHome() { std::ofstream(program()) << "x"; }

    [[nodiscard]] const fs::path& root() const { return dir_.path(); }
    [[nodiscard]] fs::path program() const { return root() / "am-ui"; }
    [[nodiscard]] fs::path entry() const { return entry_in(root() / "config"); }
    [[nodiscard]] static fs::path entry_in(const fs::path& config) {
        return config / "autostart" / (std::string(am::common::kAppName) + ".desktop");
    }

  private:
    am::test::TempDir dir_{"login_start"};
    am::test::ScopedEnv config_{"XDG_CONFIG_HOME", (root() / "config").string()};
    am::test::ScopedEnv home_{"HOME", (root() / "home").string()};
};

std::string read(const fs::path& file) {
    std::ostringstream text;
    text << std::ifstream(file).rdbuf();
    return text.str();
}

bool enabled() {
    const auto on = am::pal::login_start_enabled();
    REQUIRE(on);
    return *on;
}

} // namespace

TEST_CASE("the login entry is added, seen and removed", "[login_start]") {
    const OwnHome home;
    CHECK_FALSE(enabled());
    CHECK(am::pal::disable_login_start()); // none there is fine

    REQUIRE(am::pal::enable_login_start(home.program()));
    CHECK(enabled());
    CHECK(read(home.entry()).contains("\nType=Application\n"));

    REQUIRE(am::pal::disable_login_start());
    CHECK_FALSE(enabled());
    CHECK_FALSE(fs::exists(home.entry()));
}

TEST_CASE("an entry the desktop turned off is off until it's enabled again", "[login_start]") {
    const OwnHome home;
    REQUIRE(am::pal::enable_login_start(home.program()));
    const std::string written = read(home.entry());
    const auto add_line = [&](std::string_view line) {
        std::ofstream(home.entry(), std::ios::app) << line << '\n';
    };
    for (const std::string_view off : {"Hidden=true", "X-GNOME-Autostart-enabled=false"}) {
        INFO(off);
        add_line(off);
        CHECK_FALSE(enabled());
        REQUIRE(am::pal::enable_login_start(home.program()));
        CHECK(enabled());
        CHECK(read(home.entry()) == written);
    }
    add_line("X-GNOME-Autostart-enabled=true");
    CHECK(enabled());
}

TEST_CASE("the entry holds the program and each argument, quoted", "[login_start]") {
    const OwnHome home;
    const std::array<std::string, 11> args{"/opt/a b/am-ui",
                                           "--daemon-only",
                                           R"(q"u)",
                                           "d$x",
                                           R"(b\s)",
                                           "50%",
                                           "t`k",
                                           "",
                                           "é",
                                           "it's",
                                           "a=b"};
    REQUIRE(am::pal::enable_login_start("/bin/sh", args));
    const std::string expected = R"(Exec="/bin/sh" "/opt/a b/am-ui" "--daemon-only" "q\\"u" )"
                                 R"("d\\$x" "b\\\\s" "50%%" "t\\`k" "" "é" "it's" "a=b")";
    CHECK(read(home.entry()).contains("\n" + expected + "\n"));
}

TEST_CASE("without a usable XDG_CONFIG_HOME the entry goes under ~/.config", "[login_start]") {
    const OwnHome home;
    const auto goes_under_home = [&] {
        REQUIRE(am::pal::enable_login_start(home.program()));
        CHECK(fs::is_regular_file(OwnHome::entry_in(home.root() / "home" / ".config")));
        REQUIRE(am::pal::disable_login_start());
    };
    {
        const am::test::ScopedEnv xdg("XDG_CONFIG_HOME", "relative/config");
        goes_under_home();
    }
    const am::test::ScopedEnv xdg("XDG_CONFIG_HOME", std::nullopt);
    goes_under_home();

    const am::test::ScopedEnv no_home("HOME", "relative/home");
    const auto added = am::pal::enable_login_start(home.program());
    REQUIRE_FALSE(added);
    CHECK(added.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("a login entry that can't work is refused and changes nothing", "[login_start]") {
    const OwnHome home;
    REQUIRE(am::pal::enable_login_start(home.program()));
    const std::string before = read(home.entry());
    const auto refused = [&](const fs::path& program, std::span<const std::string> args,
                             std::errc why) {
        const auto result = am::pal::enable_login_start(program, args);
        REQUIRE_FALSE(result);
        CHECK(result.error() == why);
        CHECK(read(home.entry()) == before);
    };
    refused("am-ui", {}, std::errc::invalid_argument);
    std::ofstream(home.root() / "a=b") << "x";
    refused(home.root() / "a=b", {}, std::errc::invalid_argument);
    for (const std::string& arg :
         {std::string("a\0b", 3), std::string("a\rb"), std::string("a\nb"), std::string("\xff")}) {
        refused(home.program(), {&arg, 1}, std::errc::invalid_argument);
    }
    refused(home.root() / "not-there", {}, std::errc::no_such_file_or_directory);
    refused(home.root(), {}, std::errc::no_such_file_or_directory);
}

TEST_CASE("a login entry that can't be written gives an error", "[login_start]") {
    const OwnHome home;
    std::error_code error;
    fs::create_directories(home.root() / "config", error);
    std::ofstream(home.root() / "config" / "autostart") << "x";

    CHECK_FALSE(am::pal::enable_login_start(home.program()));
    CHECK_FALSE(am::pal::login_start_enabled());
}
