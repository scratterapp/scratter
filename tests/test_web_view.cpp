// Tests for WebView (src/pal/interfaces/web_view.hpp).
//
// Linux has no web view (it keeps CEF), so there create() fails with
// function_not_supported without calling any of the callbacks it was given.
// Windows has WebView2 (#200): the cases that drive it are in
// test_webview2_view.cpp, which builds on Windows only. The cases here hold
// on every platform.

#include "web_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

using am::pal::PopupState;
using am::pal::UrlRequest;
using am::pal::WebView;
using am::pal::WebViewGone;
using am::pal::WebViewLoad;

// Move-only, like the other interfaces: one web view owns one browser.
static_assert(!std::is_copy_constructible_v<WebView>);
static_assert(!std::is_copy_assignable_v<WebView>);
static_assert(std::is_nothrow_move_constructible_v<WebView>);
static_assert(std::is_nothrow_move_assignable_v<WebView>);
static_assert(!std::is_default_constructible_v<WebView>);

// Options hold move-only callbacks, so they're moved into create().
static_assert(!std::is_copy_constructible_v<WebView::Options>);
static_assert(std::is_move_constructible_v<WebView::Options>);

// Every script names the load it's for; there's no form without one, and a
// plain number (a song's load, say) can't stand in for it.
static_assert(
    std::is_invocable_v<decltype(&WebView::run_script), WebView&, WebViewLoad, std::string_view>);
static_assert(!std::is_invocable_v<decltype(&WebView::run_script), WebView&, std::uint64_t,
                                   std::string_view>);

// on_load_start() hands over the load with the address, and on_load_end()
// adds the HTTP status, so a failed load can't pass for a good one.
static_assert(
    std::is_invocable_v<decltype(WebView::Options::on_load_start)&, WebViewLoad, std::string_view>);
static_assert(std::is_invocable_v<decltype(WebView::Options::on_load_end)&, WebViewLoad,
                                  std::string_view, int>);
static_assert(
    !std::is_invocable_v<decltype(WebView::Options::on_load_end)&, WebViewLoad, std::string_view>);

// A load worked only with a 2xx status; 0 means no response at all.
static_assert(am::pal::load_succeeded(200));
static_assert(am::pal::load_succeeded(204));
static_assert(!am::pal::load_succeeded(0));
static_assert(!am::pal::load_succeeded(199));
static_assert(!am::pal::load_succeeded(300));
static_assert(!am::pal::load_succeeded(404));
static_assert(!am::pal::load_succeeded(500));

// Every page line names the load that sent it, so the host can drop one
// from a page that has gone.
static_assert(
    std::is_invocable_v<decltype(WebView::Options::on_page_line)&, WebViewLoad, std::string_view>);
static_assert(!std::is_invocable_v<decltype(WebView::Options::on_page_line)&, std::string_view>);

// page() and allows() may run on several threads at once, so they're
// const-callable: callable through a const reference, and a callable whose
// only call operator is non-const (a `mutable` lambda) isn't taken.
using Page = decltype(WebView::Options::page);
using Allows = decltype(WebView::Options::allows);
static_assert(std::is_invocable_r_v<std::optional<std::string>, const Page&, std::string_view>);
static_assert(std::is_invocable_r_v<bool, const Allows&, const UrlRequest&>);
namespace {
struct MutablePage {
    std::optional<std::string> operator()(std::string_view) { return std::nullopt; }
};
struct MutableAllows {
    bool operator()(const UrlRequest&) { return false; }
};
} // namespace
static_assert(!std::is_constructible_v<Page, MutablePage>);
static_assert(!std::is_constructible_v<Allows, MutableAllows>);

// on_audio() is noexcept, like AudioSink::RenderCallback: it takes only a
// callable that can't throw.
using OnAudio = decltype(WebView::Options::on_audio);
static_assert(std::is_constructible_v<OnAudio, void (*)(std::span<const float* const>,
                                                        std::size_t) noexcept>);
static_assert(
    !std::is_constructible_v<OnAudio, void (*)(std::span<const float* const>, std::size_t)>);

namespace {

// Whether this build has a web view at all. create() checks that before
// anything else, so empty options are enough to ask, and start no browser.
bool has_web_view() {
    auto view = WebView::create({});
    return view || view.error() != std::errc::function_not_supported;
}

} // namespace

TEST_CASE("WebView options start with the sink's usual rate and no callbacks") {
    const WebView::Options options;
    CHECK(options.page_origin.empty());
    CHECK(options.sample_rate_hz == 48000);
    CHECK(options.user_data_dir.empty());
    CHECK(options.browser_arguments.empty());
    CHECK(!options.page);
    CHECK(!options.allows);
    CHECK(!options.on_page_line);
    CHECK(!options.on_audio);
    CHECK(!options.on_load_start);
    CHECK(!options.on_load_end);
    CHECK(!options.on_process_gone);
    CHECK(!options.allow_popup);
    CHECK(!options.on_popup);
}

TEST_CASE("WebView create() isn't supported where there's no web view") {
    if (has_web_view()) {
        std::printf("AM_TEST_SKIPPED: this platform has a web view\n");
        return;
    }
    // Atomic, since page() and allows() may run on several threads at once.
    std::atomic<int> calls = 0;
    WebView::Options options;
    options.page_origin = "https://player.invalid/";
    options.page = [&calls](std::string_view) -> std::optional<std::string> {
        ++calls;
        return std::nullopt;
    };
    options.allows = [&calls](const UrlRequest&) {
        ++calls;
        return false;
    };
    options.browser_arguments = {"--disable-renderer-backgrounding"};
    options.popup_title = "test";
    options.on_page_line = [&calls](WebViewLoad, std::string_view) { ++calls; };
    options.on_audio = [&calls](std::span<const float* const>, std::size_t) noexcept { ++calls; };
    options.on_load_start = [&calls](WebViewLoad, std::string_view) { ++calls; };
    options.on_load_end = [&calls](WebViewLoad, std::string_view, int) { ++calls; };
    options.on_process_gone = [&calls](WebViewGone, std::string_view) { ++calls; };
    options.allow_popup = [&calls](std::string_view) {
        ++calls;
        return false;
    };
    options.on_popup = [&calls](PopupState) { ++calls; };

    auto view = WebView::create(std::move(options));
    REQUIRE(!view);
    CHECK(view.error() == std::errc::function_not_supported);
    CHECK(calls.load() == 0);
}
