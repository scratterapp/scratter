// CEF's subprocess program. NO_STACK_PROTECTOR: Linux forks these from Chromium's zygote, which
// gives the child a new stack canary, so main()'s check would fail on return.

#include "cef_main_args.hpp"

#include "include/base/cef_compiler_specific.h"
#include "include/cef_app.h"

NO_STACK_PROTECTOR
int main(int argc, char* argv[]) {
    const CefMainArgs main_args = am::pal::cef_main_args(argc, argv);
    return CefExecuteProcess(main_args, nullptr, nullptr);
}
