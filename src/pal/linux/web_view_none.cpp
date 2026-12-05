// Linux implementation of src/pal/interfaces/web_view.hpp: there's no web
// view on Linux. The daemon plays pages in CEF there (src/daemon/cef_host/),
// whose own Widevine passes Apple's license check on Linux, so create()
// always fails with function_not_supported.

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

// create() never makes one, so these are never called.
void WebView::navigate(std::string_view) {}
void WebView::run_script(WebViewLoad, std::string_view) {}
void WebView::close_popup() {}

} // namespace am::pal
