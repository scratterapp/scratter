// Windows-only: the AppUserModelID both programs set (issue #353). Setting it
// only names this test process; it doesn't register a media session.

#include "pal/win32/app_user_model_id.hpp"

#include "common/app_name.hpp"

#include <catch2/catch_test_macros.hpp>

#include <objbase.h>
#include <string>

namespace {

TEST_CASE("the ID is the app name and .app, a valid AppUserModelID", "[app_user_model_id]") {
    const std::string id{am::pal::kAppUserModelId};
    CHECK(id == std::string{am::common::kAppName} + ".app");
    CHECK(id.size() <= 128);
    CHECK(id.find(' ') == std::string::npos);
}

TEST_CASE("setting it makes it this process's ID", "[app_user_model_id]") {
    REQUIRE(SUCCEEDED(am::pal::set_process_app_user_model_id()));

    PWSTR current = nullptr;
    REQUIRE(SUCCEEDED(::GetCurrentProcessExplicitAppUserModelID(&current)));
    const std::wstring got = current;
    ::CoTaskMemFree(current);
    CHECK(got == std::wstring(am::pal::kAppUserModelId.begin(), am::pal::kAppUserModelId.end()));
}

} // namespace
