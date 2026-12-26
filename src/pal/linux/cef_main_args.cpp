#include "cef_main_args.hpp"

#include "include/cef_base.h"

namespace am::pal {

CefMainArgs cef_main_args(int argc, char* argv[]) { return CefMainArgs(argc, argv); }

} // namespace am::pal
