#include "web_view.hpp"

namespace am::pal {

struct WebView::Impl {};

std::expected<WebView, std::error_code> WebView::create(Options) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

// create() never succeeds, so only the destructor and moves need definitions.
WebView::~WebView() = default;
WebView::WebView(WebView&&) noexcept = default;
WebView& WebView::operator=(WebView&&) noexcept = default;

} // namespace am::pal
