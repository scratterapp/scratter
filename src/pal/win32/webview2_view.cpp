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

#include <utility>

namespace am::pal {

struct WebView::Impl {};

std::expected<WebView, std::error_code> WebView::create(Options) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

WebView::WebView(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
WebView::~WebView() = default;
WebView::WebView(WebView&&) noexcept = default;
WebView& WebView::operator=(WebView&&) noexcept = default;

// create() never makes one yet, so these are never called.
void WebView::navigate(std::string_view) {}
void WebView::run_script(WebViewLoad, std::string_view) {}
void WebView::close_popup() {}

} // namespace am::pal
