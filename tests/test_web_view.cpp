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

static_assert(!std::is_copy_constructible_v<WebView>);
static_assert(!std::is_copy_assignable_v<WebView>);
static_assert(std::is_nothrow_move_constructible_v<WebView>);
static_assert(std::is_nothrow_move_assignable_v<WebView>);
static_assert(!std::is_default_constructible_v<WebView>);

static_assert(!std::is_copy_constructible_v<WebView::Options>);
static_assert(std::is_move_constructible_v<WebView::Options>);

static_assert(
    std::is_invocable_v<decltype(&WebView::run_script), WebView&, WebViewLoad, std::string_view>);
static_assert(!std::is_invocable_v<decltype(&WebView::run_script), WebView&, std::uint64_t,
                                   std::string_view>);

static_assert(
    std::is_invocable_v<decltype(WebView::Options::on_load_start)&, WebViewLoad, std::string_view>);
static_assert(std::is_invocable_v<decltype(WebView::Options::on_load_end)&, WebViewLoad,
                                  std::string_view, int>);
static_assert(
    !std::is_invocable_v<decltype(WebView::Options::on_load_end)&, WebViewLoad, std::string_view>);

static_assert(am::pal::load_succeeded(200));
static_assert(am::pal::load_succeeded(204));
static_assert(!am::pal::load_succeeded(0));
static_assert(!am::pal::load_succeeded(199));
static_assert(!am::pal::load_succeeded(300));
static_assert(!am::pal::load_succeeded(404));
static_assert(!am::pal::load_succeeded(500));

static_assert(
    std::is_invocable_v<decltype(WebView::Options::on_page_line)&, WebViewLoad, std::string_view>);
static_assert(!std::is_invocable_v<decltype(WebView::Options::on_page_line)&, std::string_view>);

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

using OnAudio = decltype(WebView::Options::on_audio);
static_assert(std::is_constructible_v<OnAudio, void (*)(std::span<const float* const>,
                                                        std::size_t) noexcept>);
static_assert(
    !std::is_constructible_v<OnAudio, void (*)(std::span<const float* const>, std::size_t)>);

namespace {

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
