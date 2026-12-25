// The Windows version of src/pal/interfaces/crash_dumps.hpp (#299). Linux's
// tests are in test_crash_dumps_linux.cpp.

#include "crash_dumps.hpp"

#include <windows.h>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("a crash doesn't start Windows Error Reporting", "[crash_dumps]") {
    // quiet_crashes.cpp has set the same flags in every test program, so they
    // come off first. SEM_NOOPENFILEERRORBOX stands for a setting of someone else's.
    const UINT before = ::SetErrorMode(SEM_NOOPENFILEERRORBOX);
    REQUIRE(::GetErrorMode() == SEM_NOOPENFILEERRORBOX);
    CHECK(am::pal::turn_off_crash_dumps().has_value());
    CHECK(::GetErrorMode() ==
          (SEM_NOOPENFILEERRORBOX | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX));
    ::SetErrorMode(before);
}
