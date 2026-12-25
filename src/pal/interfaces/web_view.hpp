#pragma once

// A hidden browser page whose decoded audio comes back to us (#200). Windows only (WebView2); Linux
// keeps the CEF host. The samples only ever go to our own output: never recorded, saved or
// exported.
// Call everything from the reactor thread. Callbacks run on the web view's threads, on_audio() on
// its audio thread, and page() and allows() may run concurrently. None may block, and none runs
// after the destructor returns. Don't destroy from inside one.
// create() checks, in order: platform support (function_not_supported), options (invalid_argument),
// then starts the browser.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::pal {

// A new number for each page that replaces the one on show (reloads too, not fragment or pushState
// navigation). Starts at 1, so WebViewLoad{} is never a page's.
enum class WebViewLoad : std::uint64_t {};

enum class WebViewWindow : std::uint8_t {
    Page,
    Popup,
};

enum class UrlUse : std::uint8_t {
    Navigate,
    Fetch,
};

struct UrlRequest {
    WebViewWindow window = WebViewWindow::Page;
    UrlUse use = UrlUse::Navigate;
    std::string_view url;
};

enum class PopupState : std::uint8_t {
    Opened,
    Closed,
};

enum class WebViewGone : std::uint8_t {
    // The page's renderer. No load is on show until navigate() starts a new one (#60).
    Renderer,
    // Every call after this does nothing: destroy it and create() a new one.
    Browser,
};

[[nodiscard]] constexpr bool load_succeeded(int http_status) noexcept {
    return http_status >= 200 && http_status < 300;
}

class WebView {
  public:
    struct Options {
        std::string page_origin;

        // nullopt fails the load (http_status 0).
        std::move_only_function<std::optional<std::string>(std::string_view url) const> page;

        // Asked for every address before it loads, our own pages included.
        std::move_only_function<bool(const UrlRequest& request) const> allows;

        // Not CEF's profile folder: two browsers can't share one.
        std::filesystem::path user_data_dir;

        // Each switch whole, e.g. "--disable-renderer-backgrounding" (#200).
        std::vector<std::string> browser_arguments;

        std::uint32_t sample_rate_hz = 48000;

        std::string popup_title;

        // Only lines from the window's main frame. A line can arrive after a new page replaced the
        // sender, so drop any whose `load` isn't on show: an am:sign-in can hold the
        // Music-User-Token. For the same reason never log or keep a line.
        std::move_only_function<void(WebViewLoad load, std::string_view line)> on_page_line;

        // Real-time, the same rules as AudioPath::write_planar(). The pointers are valid until it
        // returns.
        std::move_only_function<void(std::span<const float* const> channels,
                                     std::size_t frames) noexcept>
            on_audio;

        std::move_only_function<void(WebViewLoad load, std::string_view url)> on_load_start;

        // Runs for failed loads too (status 0 or an error). Only run the setup scripts, which carry
        // tokens, when load_succeeded(). A load replaced first gets none.
        std::move_only_function<void(WebViewLoad load, std::string_view url, int http_status)>
            on_load_end;

        std::move_only_function<void(WebViewGone gone, std::string_view why)> on_process_gone;

        // True allows a popup. Asked only when none is open or pending.
        std::move_only_function<bool(std::string_view url)> allow_popup;

        // Every popup allow_popup() let open gets exactly one Closed, unless the web view is
        // destroyed first.
        std::move_only_function<void(PopupState state)> on_popup;
    };

    // Waits until the browser exists or has failed. No page is loaded yet.
    [[nodiscard]] static std::expected<WebView, std::error_code> create(Options options);

    ~WebView();
    WebView(WebView&&) noexcept;
    WebView& operator=(WebView&&) noexcept;
    WebView(const WebView&) = delete;
    WebView& operator=(const WebView&) = delete;

    // The load's number arrives with on_load_start(), not here.
    void navigate(std::string_view url);

    // Runs only while `load` is still on show, so a script carrying a token never reaches a later
    // page. The web view never logs it and wipes its copy.
    void run_script(WebViewLoad load, std::string_view script);

    // A popup still opening isn't touched.
    void close_popup();

  private:
    struct Impl;
    explicit WebView(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
