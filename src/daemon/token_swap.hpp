#pragma once

// When the player page gets a newer developer token (#406). MusicKit only takes one well on a page
// loaded again, which stops the song. So it waits for a song that has to be loaded: one the user
// picks, never one the page went on to by itself. With a day left it can't wait for the user any
// longer, so must_not_play_on() has the page load a song: a short gap instead of a dead token.

#include "net/developer_token.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <utility>

namespace am::daemon {

class TokenSwap {
  public:
    // Tokens last 7 days, and each swap makes one song start a little later.
    static constexpr std::chrono::days kSwapWithin{4};
    static constexpr std::chrono::days kSwapAnyway{1};

    TokenSwap() = default;
    TokenSwap(const TokenSwap&) = delete;
    TokenSwap& operator=(const TokenSwap&) = delete;
    ~TokenSwap() { drop(); }

    // The page has a token that ends then.
    void page_has(std::chrono::sys_seconds end) noexcept {
        page_end_ = end;
        if (next_ && next_->expires_at <= end) {
            drop();
        }
    }

    // `clock_error` is how far the PC's clock is behind the server's.
    void offer(net::DeveloperToken token, std::chrono::seconds clock_error) noexcept {
        clock_error_ = clock_error;
        if (page_end_ && token.expires_at <= *page_end_) {
            net::wipe_secret(token.text);
            return;
        }
        drop();
        next_ = std::move(token);
    }

    // Apple refused the page's token, so it has none.
    void page_lost_it() noexcept { page_end_.reset(); }

    // The token to configure the page with before it's asked for a song, if it's time.
    // `plays_on`: the page went on to that song by itself.
    [[nodiscard]] std::optional<net::DeveloperToken> take(std::chrono::system_clock::time_point now,
                                                          bool plays_on) noexcept {
        if (!next_ || plays_on || !ends_within(kSwapWithin, now)) {
            return std::nullopt;
        }
        return std::exchange(next_, std::nullopt);
    }

    // For a page without a token, which can't wait.
    [[nodiscard]] std::optional<net::DeveloperToken> take_now() noexcept {
        return std::exchange(next_, std::nullopt);
    }

    [[nodiscard]] bool must_not_play_on(std::chrono::system_clock::time_point now) const noexcept {
        return next_ && ends_within(kSwapAnyway, now);
    }

  private:
    [[nodiscard]] bool ends_within(std::chrono::days time,
                                   std::chrono::system_clock::time_point now) const noexcept {
        return page_end_ && *page_end_ - (now + clock_error_) <= time;
    }

    void drop() noexcept {
        if (next_) {
            net::wipe_secret(next_->text);
        }
        next_.reset();
    }

    std::optional<std::chrono::sys_seconds> page_end_; // none while the page has no token
    std::optional<net::DeveloperToken> next_;
    std::chrono::seconds clock_error_{0};
};

} // namespace am::daemon
