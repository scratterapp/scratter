#include "crash_dumps.hpp"

#include <windows.h>

namespace am::pal {

std::expected<void, std::error_code> turn_off_crash_dumps() {
    // With this, a crash doesn't start Windows Error Reporting, which is what
    // writes the dump (into %LOCALAPPDATA%\CrashDumps where that's turned on)
    // and the report for Microsoft. abort() and __fastfail() are covered too.
    // Programs we start inherit it. It can't fail.
    //
    // Not WerSetFlags(WER_FAULT_REPORTING_FLAG_NOHEAP): the dump was still
    // written with it.
    ::SetErrorMode(::GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    return {};
}

} // namespace am::pal
