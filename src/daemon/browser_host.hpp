#pragma once

// The daemon's hidden browser that plays a page and hands us its audio (spec 3.1.1, 3.1.2). No
// browser types here, so main_daemon.cpp builds either way. Call everything from the reactor
// thread.

#include "common/app_name.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/cef_host/page_events.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace am::daemon {

struct BrowserHostOptions {
    std::uint32_t sample_rate_hz = 48000;
    bool sandbox = true;
    std::filesystem::path widevine_dir;
    enum class Page : std::uint8_t {
        WidevineFilm,
        ClearFilm,
        Player,
    };
    Page page = Page::WidevineFilm;
    // Called on the browser's thread; must not block.
    std::function<void()> on_page_event;
    std::string daemon_name{common::kDaemonName};

    std::filesystem::path profile_dir;
    bool offline = false;
};

class BrowserHost {
  public:
    // Nothing else may write to `audio`'s ring buffer, and `audio` must outlive the host. With CEF,
    // once a start reaches CefInitialize() it's the last one this process gets (#138).
    static std::expected<BrowserHost, std::string> start(const BrowserHostOptions& options,
                                                         audio::AudioPath& audio);

    BrowserHost(BrowserHost&&) noexcept;
    BrowserHost& operator=(BrowserHost&&) noexcept;
    BrowserHost(const BrowserHost&) = delete;
    BrowserHost& operator=(const BrowserHost&) = delete;

    // Blocks until the browser has closed. Must run before `audio` goes away.
    ~BrowserHost();

    void set_state(common::PlaybackState state);

    void load_film(bool clear_film);

    // Kept and reapplied after page reloads. `token` is moved from; false if it isn't a token (it's
    // wiped either way).
    [[nodiscard]] bool set_developer_token(std::string&& token);
    [[nodiscard]] bool has_developer_token() const noexcept;
    void forget_developer_token();

    // Drops whatever the film page had waiting, so no film plays meanwhile.
    void show_player();

    // For a player page MusicKit has wedged (#373). Call load_song() after this for a new song.
    void reload_page();

    // `next` is the song after it, or 0: the page gets it ready (#329).
    void load_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t next);

    // The song after the one load_song() last gave changed (0: none). `catalog_id` and `load` are
    // that song's, for when its page loads again.
    void set_next_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t next);

    // Asks for songs like the one of `load`, for autoplay (#469). They come as a Similar event, or
    // not at all.
    void find_similar(std::uint64_t load);
    // The page answers with a Station event of this number. Show the player page first.
    void ask_station(std::string_view id, std::uint64_t number);
    // That answer isn't wanted any more, so a page that loads again isn't asked for it either.
    void drop_station(std::uint64_t number);

    // Empty when signed out, so songs play as previews. `token` is moved from; false if it isn't a
    // token.
    [[nodiscard]] bool set_user_token(std::string&& token);

    // Starts the sign-in (#127, #165) or adds to the one under way: each call makes another
    // address, sent as a SignInPage event. Needs the developer token. Ends with a SignIn event.
    void sign_in();
    void sign_in_saved(bool saved);
    void cancel_sign_in();

    [[nodiscard]] std::vector<PageEvent> take_page_events();

    // The daemon pauses first and resumes once the old audio is gone, so nothing from before the
    // jump is heard.
    void seek(std::chrono::microseconds position);

    [[nodiscard]] static bool built_in() noexcept;

    [[nodiscard]] static bool plays_films() noexcept;

    // WebView2's audio comes with holes of 90 to 135 ms, so it needs more buffered (#316, #340).
    [[nodiscard]] static std::chrono::milliseconds audio_target() noexcept;

  private:
    struct Impl;
    explicit BrowserHost(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::daemon
