#pragma once

// The cef_main_args .cpp files need CEF's headers, so they're built into am_pal_cef, not am_pal
// (which am-ui links).

class CefMainArgs;

namespace am::pal {

// Linux keeps argv without copying it, so it must outlive every CEF call the result is passed to.
[[nodiscard]] CefMainArgs cef_main_args(int argc, char* argv[]);

} // namespace am::pal
