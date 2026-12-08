// Test programs only: a crash prints and exits instead of opening a dialog
// (issue #267). tests/CMakeLists.txt links this into every program it builds;
// nothing that ships links it.
//
// Catch2 runs without exceptions here, so a failed REQUIRE calls abort(). In a
// debug build abort() opens "Debug Error! abort() has been called", and an
// MSVC STL check (a vector index out of range, say) opens "Debug Assertion
// Failed". Both are modal and wait for a click, so the test hangs instead of
// failing. Before main(), this sends the debug CRT's warnings, errors and
// asserts to stderr, turns off abort()'s message and its Windows Error
// Reporting call, and tells Windows not to show its own crash and
// critical-error boxes. A failing test then prints why and exits non-zero, as
// it does on Linux.
//
// _CrtSetReportMode and _CrtSetReportFile exist only in the debug CRT (in a
// release build they're macros for nothing), so they're only called there;
// the rest applies to both.

#include <windows.h>

#include <crtdbg.h>
#include <cstdlib>
#include <initializer_list>

namespace {

struct QuietCrashes {
    QuietCrashes() {
#ifdef _DEBUG
        for (const int type : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
            _CrtSetReportMode(type, _CRTDBG_MODE_FILE);
            _CrtSetReportFile(type, _CRTDBG_FILE_STDERR);
        }
#endif
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    }
};

// A static object's constructor runs before main(). The program never names
// it, so CMake links this file's object straight in rather than from a static
// library, where the linker would leave out an object nothing refers to.
const QuietCrashes quiet_crashes;

} // namespace
