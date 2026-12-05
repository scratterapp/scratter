// Linux implementation of src/pal/interfaces/web_view.hpp: there's no web
// view on Linux. The daemon plays pages in CEF there (src/daemon/cef_host/),
// whose own Widevine passes Apple's license check on Linux, so create()
// always fails with function_not_supported.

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
