#pragma once

// The Apple ID sign-in's bookkeeping in the hidden browser (#127, #154):
// when amSignIn() runs in the player page, the one window it may open, and
// how the sign-in ends. PageClient (cef_host.cpp) forwards CEF's callbacks
// here and does the steps that come back, so the tests can play every order
// of events without CEF or a real window.
//
//   BrowserHost::sign_in()   start()          amSignIn() now, or once the
//   player page's OnLoadEnd  page_loaded()    page has loaded
//   OnBeforePopup            open_window()    the one window it may open
//   the window's OnAfterCreated  window_created()
//   OnBeforePopupAborted     window_aborted() CEF gave up on it
//   the window's OnBeforeClose   window_closed()
//   the page's OnBeforeClose opener_closed()  forget a window on its way (#155)
//   kSignInWindowDeadline    window_overdue() CEF failed to create it (#188)
//   kSignInCloseDeadline     window_close_overdue()  CEF failed to close it (#165)
//   am:sign-in from the page answered()       the page says how it ended
//   BrowserHost::cancel_sign_in(), close()    cancel()
//   the page goes elsewhere or its renderer dies   give_up()
//
// From start() until the sign-in ends or is cancelled it's active(),
// whatever the window is doing: an active sign-in is one the daemon still
// waits to hear the end of, so exactly one am:sign-in goes to the daemon for
// it, and none for a sign-in it cancelled.
//
// No CEF types here. Call everything from one thread, CEF's UI thread.

#include "daemon/cef_host/page_events.hpp"
#include "net/developer_token.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace am::daemon {

// How long CEF has to create the sign-in window once OnBeforePopup has let
// it. CEF creates it straight after, in the same task (Alloy's
// WebContentsCreated), so a window still on its way when this runs out is
// one CEF failed to create: it says so with neither OnAfterCreated nor
// OnBeforePopupAborted (#188). The margin is for safety, not for a slow
// machine.
inline constexpr std::chrono::seconds kSignInWindowDeadline{5};

// How long CEF has to close the sign-in window once PageClient has asked it
// to (CloseBrowser). It closes at once, so a window still there when this
// runs out is one CEF failed to close, without a word: under Wayland the
// native window it used to make never closed (#165). Forgetting it then
// keeps it from blocking every sign-in after it. Shorter than the daemon's
// wait for the host to close (cef_host.cpp), so a stuck window can't hold up
// quitting either.
inline constexpr std::chrono::seconds kSignInCloseDeadline{3};

// What PageClient does next, after one of SignInWindow's calls.
struct SignInSteps {
    bool run_sign_in = false;    // run amSignIn() in the player page, which has loaded
    bool cancel_in_page = false; // run amCancelSignIn() in the player page, if it can
    // Close the sign-in window this names (open_window()'s number), and
    // call window_close_overdue() for it once kSignInCloseDeadline has passed.
    std::optional<std::uint32_t> close_window;
    std::optional<PageEvent> ended; // the am:sign-in to hand the daemon
};

// Where the browser is when a sign-in is asked for.
enum class SignInPage : std::uint8_t {
    NotOpenYet, // CEF's context isn't up, and the player page may still be the one it opens
    Player,
    Other, // a film
};

class SignInWindow {
  public:
    // A sign-in asked for (BrowserHost::sign_in()). `loaded`: the player page
    // has loaded, so amSignIn() can run now. Fails at once on another page.
    [[nodiscard]] SignInSteps start(SignInPage page, bool loaded) {
        if (page == SignInPage::Other) {
            return end(failed("the player page isn't open"));
        }
        active_ = true;
        wanted_ = true;
        popup_allowed_ = false; // until amSignIn() runs
        if (page == SignInPage::Player && loaded) {
            return run();
        }
        return {}; // page_loaded() runs it
    }

    // The player page has loaded: amSignIn() if a sign-in waits for it.
    [[nodiscard]] SignInSteps page_loaded() { return wanted_ ? run() : SignInSteps{}; }

    // OnBeforePopup, for a window the player page asks for at an address
    // the sign-in window may show. Allowed once for each amSignIn(), and
    // not while another window is open or on its way. The number names this
    // window in the calls about it below; PageClient calls window_overdue()
    // with it once kSignInWindowDeadline has passed.
    [[nodiscard]] std::optional<std::uint32_t> open_window() {
        if (!popup_allowed_ || creating_ || window_ != 0) {
            return std::nullopt;
        }
        popup_allowed_ = false;
        creating_ = true;
        ours_ = true;
        return ++attempt_;
    }

    // Window `attempt` exists. Closed again at once if its sign-in was
    // cancelled or ended while CEF created it, even if another has started
    // since.
    [[nodiscard]] SignInSteps window_created(std::uint32_t attempt) {
        const bool latest = attempt == attempt_;
        if (latest) {
            creating_ = false;
        }
        window_ = attempt;
        SignInSteps steps;
        if (!latest || !ours_) {
            steps.close_window = attempt;
        }
        return steps;
    }

    // OnBeforePopupAborted: CEF gave up on a window before creating it.
    // True if it was the sign-in's, on its way. MusicKit notices and the
    // page answers.
    [[nodiscard]] bool window_aborted() {
        ours_ = false;
        return std::exchange(creating_, false);
    }

    // Window `attempt` has closed. MusicKit notices and the page answers.
    // True if it was the window here; false for one window_close_overdue()
    // has forgotten already, which leaves any window opened since alone.
    [[nodiscard]] bool window_closed(std::uint32_t attempt) {
        if (attempt != window_) {
            return false;
        }
        window_ = 0;
        if (attempt == attempt_) {
            ours_ = false;
        }
        return true;
    }

    // kSignInCloseDeadline after a close_window step named `attempt`. If
    // that window is still here, CEF failed to close it and never said, and
    // it would keep the next sign-in from opening a window for good (#165),
    // so it's forgotten. True if it was. A window still in use by the
    // active sign-in is kept: its close was never asked for.
    [[nodiscard]] bool window_close_overdue(std::uint32_t attempt) {
        if (attempt != window_ || (attempt == attempt_ && ours_)) {
            return false;
        }
        window_ = 0;
        return true;
    }

    // The player page has closed. CEF cancels a window still on its way
    // without a word once its opener has gone (#155), so it's forgotten here.
    void opener_closed() {
        creating_ = false;
        ours_ = false;
    }

    // kSignInWindowDeadline after open_window() gave `attempt`. If that
    // window is still on its way, CEF failed to create it and never will
    // (#188), and MusicKit waits forever for it, so its sign-in ends here.
    // One that was cancelled or ended already is only forgotten, so the
    // next sign-in can open a window.
    [[nodiscard]] SignInSteps window_overdue(std::uint32_t attempt) {
        if (!creating_ || attempt != attempt_) {
            return {};
        }
        creating_ = false;
        if (!std::exchange(ours_, false)) {
            return {};
        }
        return give_up("Apple's sign-in window couldn't be opened");
    }

    // The page's am:sign-in. Handed on if the sign-in is active, and closes
    // the window: Apple's page waits for its opener to close it once it has
    // answered. Otherwise dropped, and its token wiped: the daemon has
    // cancelled the sign-in or is quitting. `event` is moved from or wiped
    // either way.
    [[nodiscard]] SignInSteps answered(PageEvent& event) {
        if (!active_) {
            net::wipe_secret(event.user_token);
            return {};
        }
        return end(std::move(event));
    }

    // Stops the sign-in, closing its window or keeping one from opening (a
    // window on its way is closed once it exists). The daemon has moved on,
    // so nothing is reported, and the page's am:sign-in after this is
    // dropped.
    [[nodiscard]] SignInSteps cancel() {
        active_ = false;
        wanted_ = false;
        popup_allowed_ = false;
        ours_ = false;
        SignInSteps steps = close_steps();
        steps.cancel_in_page = true;
        return steps;
    }

    // Cancels an active sign-in that can't go on, saying `why` in a failed
    // am:sign-in of the host's own: the player page went elsewhere, its
    // renderer died, or the window never opened.
    [[nodiscard]] SignInSteps give_up(std::string_view why) {
        if (!active_) {
            return {};
        }
        SignInSteps steps = cancel();
        steps.ended = failed(why);
        return steps;
    }

    // Whether the daemon still waits to hear how the sign-in ended.
    [[nodiscard]] bool active() const noexcept { return active_; }

  private:
    [[nodiscard]] SignInSteps run() {
        wanted_ = false;
        popup_allowed_ = true;
        SignInSteps steps;
        steps.run_sign_in = true;
        return steps;
    }

    [[nodiscard]] SignInSteps end(PageEvent event) {
        active_ = false;
        wanted_ = false;
        popup_allowed_ = false;
        ours_ = false;
        SignInSteps steps = close_steps();
        steps.ended = std::move(event);
        return steps;
    }

    // Closes the window, if there is one.
    [[nodiscard]] SignInSteps close_steps() const {
        SignInSteps steps;
        if (window_ != 0) {
            steps.close_window = window_;
        }
        return steps;
    }

    [[nodiscard]] static PageEvent failed(std::string_view why) {
        PageEvent event;
        event.kind = PageEventKind::SignIn;
        event.sign_in = PageSignIn::Failed;
        event.text = std::string(why);
        return event;
    }

    bool active_ = false;
    bool wanted_ = false;        // amSignIn() waits for the player page to load
    bool popup_allowed_ = false; // amSignIn() has run and its window hasn't been asked for
    bool creating_ = false;      // CEF is creating the window
    std::uint32_t window_ = 0;   // the window that exists, as open_window() numbered it; 0: none
    bool ours_ = false;          // the window on its way or open is the active sign-in's
    std::uint32_t attempt_ = 0;  // the last window open_window() allowed
};

} // namespace am::daemon
