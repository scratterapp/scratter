#pragma once

// The player page's developer token (#4, #406): which one it has, when it gets a newer one, and
// what happens when the keyring has none. Playback and the browser stay with main_daemon.cpp.

#include "common/ipc_messages.hpp"
#include "daemon/browser_host/page_events.hpp"
#include "daemon/token_reader.hpp"
#include "daemon/token_swap.hpp"
#include "daemon/token_updater.hpp"
#include "net/developer_token.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace am::daemon {

struct PageTokenHooks {
    std::function<bool()> page_has_one;
    std::function<bool(std::string&&)> set; // wipes it either way
    std::function<void()> forget;
    std::function<void()> reload_page;
    // The number of the check it asked the updater for, or nothing in a build without one.
    std::function<std::optional<std::uint64_t>()> check_for_update;
};

class PageToken {
  public:
    using Time = std::chrono::system_clock::time_point;

    PageToken(TokenReader& reader, PageTokenHooks hooks)
        : reader_(reader), hooks_(std::move(hooks)) {}

    // `load` is the first song asked for with it.
    [[nodiscard]] bool give(std::string&& token, std::uint64_t load) {
        auto read = net::read_developer_token(token);
        if (read) {
            net::wipe_secret(read->text);
        }
        reader_.page_has(token);
        if (!hooks_.set(std::move(token))) {
            return false;
        }
        if (read) {
            swap_.page_has(read->expires_at);
        }
        first_load_ = load;
        return true;
    }

    // Takes the token from the page if this event is Apple refusing it, so the next song reads the
    // keyring again.
    void heard(const PageEvent& event) {
        if (event.kind == PageEventKind::Ready) {
            old_page_may_speak_ = false;
        }
        const bool about_an_earlier_one =
            event.load == 0 ? old_page_may_speak_ : event.load < first_load_;
        if (event.kind != PageEventKind::Error || event.error != PageError::Token ||
            !hooks_.page_has_one() || about_an_earlier_one) {
            return;
        }
        hooks_.forget();
        swap_.page_lost_it();
        std::fprintf(stderr, "Apple refused the developer token; sign a new one and "
                             "import it with `amapi token import`\n");
    }

    // Before the page, which has a token, is asked for a song: gives it the newer one if it's time.
    void before_song(std::uint64_t load, bool plays_on, Time now) {
        auto next = swap_.take(now, plays_on);
        if (!next) {
            return;
        }
        std::fprintf(stderr, "giving the player page the new developer token\n");
        // Configured again without a reload, MusicKit can mix up its songs, and music.api keeps
        // the old token.
        hooks_.reload_page();
        old_page_may_speak_ = true;
        (void)give(std::move(next->text), load);
    }

    // What the keyring said, or a newer token if it had none. Nothing while the updater looks for
    // one; updated() has the answer then.
    [[nodiscard]] std::optional<TokenReader::Result> found(TokenReader::Result read, Time now) {
        // Not after a dismissed password prompt: the updater would bring up another.
        if (read.token || read.token.error().keyring_shut()) {
            return read;
        }
        if (auto next = swap_.take_now(now)) {
            read.token = std::move(next->text);
            return read;
        }
        const auto check = hooks_.check_for_update();
        if (!check) {
            return read;
        }
        std::fprintf(stderr, "looking for a new developer token: %s\n",
                     read.token.error().why.c_str());
        waiting_.start(*check, read.request, std::move(read.token.error()));
        return std::nullopt;
    }

    // What the updater's checks came to. The answer, if a song or a sign-in waited for one.
    [[nodiscard]] std::optional<TokenReader::Result>
    updated(std::vector<TokenUpdater::Checked> checks, Time now) {
        std::optional<TokenReader::Result> answer;
        for (TokenUpdater::Checked& checked : checks) {
            if (checked.token && checked.problem == common::PlaybackProblem::ClockWrong) {
                net::wipe_secret(checked.token->text); // the page would take it for an expired one
            } else if (checked.token) {
                swap_.offer(std::move(*checked.token), checked.clock_error);
            }
            if (auto read = waiting_.after(checked.number, checked.problem, swap_, now)) {
                answer = std::move(read);
            }
        }
        return answer;
    }

    // False on the page's token's last day, so that the next song is one it's asked for.
    [[nodiscard]] bool page_may_play_on(Time now) const noexcept {
        return !swap_.must_not_play_on(now);
    }

  private:
    TokenReader& reader_;
    PageTokenHooks hooks_;
    TokenSwap swap_;
    WaitsForUpdate waiting_;
    // An earlier song's refusal is the last token's.
    std::uint64_t first_load_ = 0;
    // Until the page loaded again is ready, an error about no song is the last page's.
    bool old_page_may_speak_ = false;
};

} // namespace am::daemon
