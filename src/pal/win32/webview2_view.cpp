// Windows implementation of src/pal/interfaces/web_view.hpp: WebView2, the
// Edge runtime that ships with Windows (#200).
//
// TODO(kero, #200): not written yet, so create() fails with
// function_not_supported. The real one runs WebView2 on a thread of its own (a COM STA with a
// message loop) in a top-level window that's never shown, serves page_origin from memory through
// AddWebResourceRequestedFilter, checks allows() in NavigationStarting and WebResourceRequested,
// opens the popup from NewWindowRequested, and checks on its own thread that a script's load is
// still on show before ExecuteScript.

#include "web_view.hpp"

namespace am::pal {

struct WebView::Impl {};

std::expected<WebView, std::error_code> WebView::create(Options) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

// create() never makes a WebView, so nothing calls navigate(), run_script(),
// close_popup() or the private constructor, and they need no definitions.
// std::expected<WebView, std::error_code> still needs the destructor and the
// moves.
WebView::~WebView() = default;
WebView::WebView(WebView&&) noexcept = default;
WebView& WebView::operator=(WebView&&) noexcept = default;

} // namespace am::pal
