// Tests only (#267): route CRT asserts/abort/WER crashes to stderr so modal
// dialogs don't hang Catch2 (which aborts on failed REQUIRE without exceptions).
// Linked as an object file so the unused static initializer isn't dropped.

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

const QuietCrashes quiet_crashes;

} // namespace
