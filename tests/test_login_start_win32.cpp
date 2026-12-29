// login_start.hpp on Windows (#444), in a registry key of the test's own: RegOverridePredefKey
// makes this process see it as HKEY_CURRENT_USER, so the PC's real login entries stay as they are.

#include "client/start_daemon.hpp"
#include "common/app_name.hpp"
#include "login_start.hpp"

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <shellapi.h>

#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace {

constexpr const wchar_t* kRun = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kSwitch =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

class OwnRegistry {
  public:
    OwnRegistry() : path_(L"Software\\am-test-login-" + std::to_wstring(::GetCurrentProcessId())) {
        REQUIRE(::RegCreateKeyExW(HKEY_CURRENT_USER, path_.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS,
                                  nullptr, &key_, nullptr) == ERROR_SUCCESS);
        REQUIRE(::RegOverridePredefKey(HKEY_CURRENT_USER, key_) == ERROR_SUCCESS);
    }
    ~OwnRegistry() {
        ::RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        ::RegCloseKey(key_);
        ::RegDeleteTreeW(HKEY_CURRENT_USER, path_.c_str());
    }
    OwnRegistry(const OwnRegistry&) = delete;
    OwnRegistry& operator=(const OwnRegistry&) = delete;

  private:
    std::wstring path_;
    HKEY key_ = nullptr;
};

std::wstring name() { return {am::common::kAppName.begin(), am::common::kAppName.end()}; }

// The Run value, empty if there's none.
std::wstring command() {
    std::array<wchar_t, 512> text{};
    DWORD size = sizeof(text);
    if (::RegGetValueW(HKEY_CURRENT_USER, kRun, name().c_str(), RRF_RT_REG_SZ, nullptr, text.data(),
                       &size) != ERROR_SUCCESS) {
        return {};
    }
    return text.data();
}

// As Task Manager does it: 03 and when it was turned off, or 02 and zeros.
void turn(unsigned char first) {
    const std::array<unsigned char, 12> value{first, 0, 0, 0, 0x10, 0x20, 0x30, 0x40, 1, 2, 3, 4};
    REQUIRE(::RegSetKeyValueW(HKEY_CURRENT_USER, kSwitch, name().c_str(), REG_BINARY, value.data(),
                              static_cast<DWORD>(value.size())) == ERROR_SUCCESS);
}

bool has_switch() {
    return ::RegGetValueW(HKEY_CURRENT_USER, kSwitch, name().c_str(), RRF_RT_ANY, nullptr, nullptr,
                          nullptr) == ERROR_SUCCESS;
}

bool enabled() {
    const auto on = am::pal::login_start_enabled();
    REQUIRE(on);
    return *on;
}

std::filesystem::path this_program() {
    std::array<wchar_t, 1024> path{};
    REQUIRE(::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())) > 0);
    return path.data();
}

} // namespace

TEST_CASE("the login entry is added, seen and removed", "[login_start]") {
    const OwnRegistry registry;
    CHECK_FALSE(enabled());
    CHECK(am::pal::disable_login_start()); // none there is fine

    REQUIRE(am::pal::enable_login_start(this_program()));
    CHECK(enabled());
    CHECK(command().find(this_program().native()) != std::wstring::npos);

    REQUIRE(am::pal::disable_login_start());
    CHECK_FALSE(enabled());
    CHECK(command().empty());
}

TEST_CASE("the program gets each argument exactly as given", "[login_start]") {
    const OwnRegistry registry;
    const std::vector<std::string> args{"--name", "two words", R"(a "quote")",     R"(ends in \)",
                                        "%PATH%", "",          "\xc3\xa9t\xc3\xa9"};
    REQUIRE(am::pal::enable_login_start(this_program(), args));
    int count = 0;
    const std::unique_ptr<LPWSTR, decltype(&::LocalFree)> split(
        ::CommandLineToArgvW(command().c_str(), &count), &::LocalFree);
    REQUIRE(split);
    const std::vector<std::wstring> got(split.get(), split.get() + count);
    CHECK(got == std::vector<std::wstring>{this_program().native(), L"--name", L"two words",
                                           LR"(a "quote")", LR"(ends in \)", L"%PATH%", L"",
                                           L"\u00e9t\u00e9"});
}

TEST_CASE("an entry turned off in Task Manager counts as off until it's enabled again",
          "[login_start]") {
    const OwnRegistry registry;
    REQUIRE(am::pal::enable_login_start(this_program()));
    turn(0x03);
    CHECK_FALSE(enabled());
    turn(0x02);
    CHECK(enabled());

    turn(0x03);
    REQUIRE(am::pal::enable_login_start(this_program()));
    CHECK(enabled());
    CHECK_FALSE(has_switch());

    turn(0x03);
    REQUIRE(am::pal::disable_login_start());
    CHECK_FALSE(has_switch());
}

TEST_CASE("a login entry that can't work is refused and changes nothing", "[login_start]") {
    const OwnRegistry registry;
    REQUIRE(am::pal::enable_login_start(this_program()));
    const std::wstring before = command();
    const auto refused = [&](const std::filesystem::path& program,
                             const std::vector<std::string>& args, std::errc why) {
        const auto result = am::pal::enable_login_start(program, args);
        REQUIRE_FALSE(result);
        CHECK(result.error() == why);
        CHECK(command() == before);
    };
    refused({}, {}, std::errc::invalid_argument);
    refused(this_program().filename(), {}, std::errc::invalid_argument);
    for (const std::string& arg : {std::string("a\0b", 3), std::string("a\rb"), std::string("a\nb"),
                                   std::string("\xff"), std::string(300, 'x')}) {
        refused(this_program(), {arg}, std::errc::invalid_argument);
    }
    refused(this_program().native() + L"\xd800", {}, std::errc::invalid_argument);
    refused(this_program().parent_path() / "not-there.exe", {},
            std::errc::no_such_file_or_directory);
    refused(this_program().parent_path(), {}, std::errc::no_such_file_or_directory);
}

TEST_CASE("the setting has the window's program start the daemon without a window",
          "[login_start]") {
    const OwnRegistry registry;
    const std::string file = this_program().filename().string();
    REQUIRE(am::client::set_login_start(true, file, "a vault"));
    CHECK(enabled());
    CHECK(command().contains(this_program().native()));
    CHECK(command().contains(L" --daemon-only "));
    CHECK(command().contains(L"\"a vault\""));

    const auto missing = am::client::set_login_start(true, "not-there.exe", "a vault");
    REQUIRE_FALSE(missing);
    CHECK(missing.error() == std::errc::no_such_file_or_directory);

    REQUIRE(am::client::set_login_start(false, file, "a vault"));
    CHECK_FALSE(enabled());
}
