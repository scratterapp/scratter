// Tests for WebView (src/pal/interfaces/web_view.hpp).
//
// No platform has a web view yet: Linux keeps CEF, and the Windows WebView2
// version is still to come (#200). So create() fails with
// function_not_supported on every build, without calling any of the callbacks
// it was given. The Windows PR for #200 replaces that case with ones for the
// real thing.

#include "web_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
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

// A load number is its own type: a plain number, or a song's load, can't be
// passed for one by mistake.
static_assert(std::is_enum_v<WebViewLoad>);
static_assert(!std::is_convertible_v<std::uint64_t, WebViewLoad>);
static_assert(!std::is_convertible_v<WebViewLoad, std::uint64_t>);

// Every script names the load it's for; there's no form without one.
static_assert(
    std::is_invocable_v<decltype(&WebView::run_script), WebView&, WebViewLoad, std::string_view>);
static_assert(!std::is_invocable_v<decltype(&WebView::run_script), WebView&, std::uint64_t,
                                   std::string_view>);

// on_load_start() and on_load_end() hand over the load with the address.
static_assert(
    std::is_invocable_v<decltype(WebView::Options::on_load_start)&, WebViewLoad, std::string_view>);
static_assert(
    std::is_invocable_v<decltype(WebView::Options::on_load_end)&, WebViewLoad, std::string_view>);

// on_audio() is noexcept, like AudioSink::RenderCallback: it takes only a
// callable that can't throw.
using OnAudio = decltype(WebView::Options::on_audio);
static_assert(std::is_constructible_v<OnAudio, void (*)(std::span<const float* const>,
                                                        std::size_t) noexcept>);
static_assert(
    !std::is_constructible_v<OnAudio, void (*)(std::span<const float* const>, std::size_t)>);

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

TEST_CASE("WebView create() isn't supported on this build yet") {
    int calls = 0;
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
    options.on_page_line = [&calls](std::string_view) { ++calls; };
    options.on_audio = [&calls](std::span<const float* const>, std::size_t) noexcept { ++calls; };
    options.on_load_start = [&calls](WebViewLoad, std::string_view) { ++calls; };
    options.on_load_end = [&calls](WebViewLoad, std::string_view) { ++calls; };
    options.on_process_gone = [&calls](WebViewGone, std::string_view) { ++calls; };
    options.allow_popup = [&calls](std::string_view) {
        ++calls;
        return false;
    };
    options.on_popup = [&calls](PopupState) { ++calls; };

    auto view = WebView::create(std::move(options));
    REQUIRE(!view);
    CHECK(view.error() == std::errc::function_not_supported);
    CHECK(calls == 0);
}

TEST_CASE("WebView create() isn't supported even with no options") {
    auto view = WebView::create({});
    REQUIRE(!view);
    CHECK(view.error() == std::errc::function_not_supported);
}
