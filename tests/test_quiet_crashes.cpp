// tests/CMakeLists.txt links quiet_crashes.cpp into every Windows test program. crash_child still
// running after kExitLimit is waiting on a dialog.

#include <windows.h>

#include <catch2/catch_test_macros.hpp>

#include <crtdbg.h>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace {

constexpr DWORD kExitLimit = 10'000;

struct HandleCloser {
    void operator()(HANDLE handle) const { ::CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, HandleCloser>;

struct Ending {
    bool exited = false;
    DWORD code = 0;
    std::string output;
};

std::wstring widen(std::string_view text) {
    const int size =
        ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
                          size);
    return wide;
}

Ending run_crash_child(std::string_view name) {
    Ending ending;
    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    HANDLE read_raw = nullptr;
    HANDLE write_raw = nullptr;
    if (!::CreatePipe(&read_raw, &write_raw, &inherit, 0)) {
        return ending;
    }
    Handle read_end(read_raw);
    Handle write_end(write_raw);
    ::SetHandleInformation(read_end.get(), HANDLE_FLAG_INHERIT, 0);

    const std::wstring program = widen(AM_CRASH_CHILD);
    std::wstring line = L"\"" + program + L"\" \"" + widen(name) + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_end.get();
    startup.hStdError = write_end.get();
    // Not this program's error mode: crash_child has to set its own.
    PROCESS_INFORMATION started{};
    if (!::CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE,
                          CREATE_DEFAULT_ERROR_MODE, nullptr, nullptr, &startup, &started)) {
        return ending;
    }
    Handle process(started.hProcess);
    Handle thread(started.hThread);
    write_end.reset();

    // Read as it comes, so a chatty child can't fill the pipe and stall.
    std::thread reader([&ending, &read_end] {
        char buffer[4096];
        DWORD got = 0;
        while (::ReadFile(read_end.get(), buffer, sizeof(buffer), &got, nullptr) && got > 0) {
            ending.output.append(buffer, got);
        }
    });
    if (::WaitForSingleObject(process.get(), kExitLimit) == WAIT_OBJECT_0) {
        ending.exited = ::GetExitCodeProcess(process.get(), &ending.code) != 0;
    } else {
        ::TerminateProcess(process.get(), 1);
        ::WaitForSingleObject(process.get(), INFINITE);
    }
    reader.join();
    return ending;
}

} // namespace

TEST_CASE("this test program has the quiet crash settings", "[quiet_crashes]") {
    // A mask of 0 just reads the current flags.
    CHECK((_set_abort_behavior(0, 0) & (_WRITE_ABORT_MSG | _CALL_REPORTFAULT)) == 0);
    const UINT mode = ::GetErrorMode();
    CHECK((mode & SEM_FAILCRITICALERRORS) != 0);
    CHECK((mode & SEM_NOGPFAULTERRORBOX) != 0);
#ifdef _DEBUG
    const HANDLE standard_error = ::GetStdHandle(STD_ERROR_HANDLE);
    for (const int type : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        CHECK(_CrtSetReportMode(type, _CRTDBG_REPORT_MODE) == _CRTDBG_MODE_FILE);
        CHECK(_CrtSetReportFile(type, _CRTDBG_REPORT_FILE) == standard_error);
    }
#endif
}

TEST_CASE("a failed REQUIRE exits with its message instead of waiting", "[quiet_crashes]") {
    const Ending ending = run_crash_child("a failed REQUIRE");
    INFO(ending.output);
    REQUIRE(ending.exited);
    CHECK(ending.code != 0);
    CHECK(ending.output.find("answer == 42") != std::string::npos);
}

TEST_CASE("an STL assert exits with its message instead of waiting", "[quiet_crashes]") {
#ifdef _DEBUG
    const Ending ending = run_crash_child("an STL assert");
    INFO(ending.output);
    REQUIRE(ending.exited);
    CHECK(ending.code != 0);
    CHECK(ending.output.find("vector subscript out of range") != std::string::npos);
#else
    std::puts("AM_TEST_SKIPPED: no debug CRT");
#endif
}
