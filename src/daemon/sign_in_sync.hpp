#pragma once

// Keeps the player page's MusicKit sign-in in step with the keyring (#203):
// what to hand the page and when, how a sign-in from the sign-in page ended,
// and AuthEscalationReq / SignOut. run_daemon() (main_daemon.cpp) owns one and
// wires it to CEF through SignInHooks; this file has no CEF and no platform
// code, so the tests drive it directly (tests/test_sign_in_sync.cpp).
//
//   SignInSync sign_in(user_token, hooks);
//   sign_in.new_page();      // a browser has just started
//   sign_in.sync();          // every pass of the event loop
//   sign_in.answered(event); // PageEventKind::SignIn
//   sign_in.renewed(event);  // PageEventKind::UserToken
//   sign_in.sign_out();      // AuthEscalationReq / SignOut

#include "common/ipc_messages.hpp"
#include "daemon/cef_host/page_events.hpp"
#include "daemon/user_token.hpp"

#include <cstdio>
#include <functional>
#include <string>
#include <utility>

namespace am::daemon {

// What SignInSync asks of the daemon, each on the reactor thread from inside
// one of its calls. All of them must be set.
struct SignInHooks {
    // Whether there's a browser to hand a token to or to sign in with.
    std::function<bool()> has_page;
    // Signs the page's MusicKit in with this Music-User-Token, or out with "".
    // Takes the token and wipes it. False if the page couldn't be given it.
    std::function<bool(std::string&& token)> set_page_token;
    // Closes the sign-in page.
    std::function<void()> cancel_sign_in;
    // Whether the token the sign-in page sent is in the keyring now, for the
    // page to say. Called once for each.
    std::function<void(bool saved)> sign_in_saved;
    // The sign-in is over: nobody is waiting for its page's address, or for
    // the developer token it needed.
    std::function<void()> forget_waiting;
};

class SignInSync {
  public:
    struct SignOutAnswer {
        common::CommandStatus status = common::CommandStatus::Ok;
        bool answer_now = false; // nothing started, so there's no result to wait for
    };

    // `user_token` must outlive this.
    SignInSync(UserToken& user_token, SignInHooks hooks)
        : user_token_(user_token), hooks_(std::move(hooks)) {}

    // The player page signs MusicKit in with the keyring's Music-User-Token,
    // or signs it out: the keyring decides, not what MusicKit kept in the
    // browser profile. Handed over whenever where sign-in stands has settled
    // on something new, and when CEF starts; not while it's still being
    // checked or a sign-in is under way, which would sign the page out in
    // the middle of it. Says what Playback should do when it handed the page
    // something new. The page is only signed in or out: a locked keyring and
    // one with no sign-in in it both hand it "".
    PageAuthStep::PlaybackAction sync() {
        using PlaybackAction = PageAuthStep::PlaybackAction;
        if (!hooks_.has_page()) {
            return PlaybackAction::None;
        }
        if (saving_ && user_token_.state() != common::AuthState::SigningIn) {
            saving_ = false;
            hooks_.sign_in_saved(user_token_.state() == common::AuthState::SignedIn);
        }
        const auto step = page_auth_.plan(user_token_.state());
        if (!step.send_token) {
            return PlaybackAction::None;
        }
        std::string token{user_token_.token()}; // empty unless SignedIn
        if (!hooks_.set_page_token(std::move(token))) {
            return PlaybackAction::None;
        }
        return step.playback;
    }

    // A new browser page, which has been told nothing: it has no song to load
    // again either.
    void new_page() {
        page_auth_.reset();
        (void)sync();
    }

    // How the Apple ID sign-in ended (PageEventKind::SignIn), as the sign-in
    // page's server said, or the host when the page went away first. One that
    // nobody is waiting for (signed out meanwhile, or a second answer) is
    // dropped by user_token.
    void answered(PageEvent& event) {
        using common::AuthProblem;
        hooks_.forget_waiting();
        switch (event.sign_in) {
        case PageSignIn::SignedIn:
            // From the sign-in page in the browser: the player page hears
            // the token from sync() once the keyring has it.
            if (user_token_.save_sign_in(std::move(event.user_token))) { // wipes it either way
                std::fprintf(stderr, "saving the Apple ID sign-in in the keyring\n");
                saving_ = true;
            } else {
                hooks_.sign_in_saved(false);
            }
            return;
        case PageSignIn::Cancelled:
            user_token_.end_sign_in(AuthProblem::SignInCancelled);
            return;
        case PageSignIn::Failed:
            if (user_token_.awaiting_sign_in() && !event.text.empty()) {
                std::fprintf(stderr, "the sign-in failed: %s\n", event.text.c_str());
            }
            user_token_.end_sign_in(AuthProblem::SignInFailed);
            return;
        }
    }

    // The page's MusicKit renewed the Music-User-Token (PageEventKind::UserToken,
    // #300): it goes into the keyring, and to the host, which hands the page
    // the one it keeps again when it loads. Nothing that plays changes. Dropped
    // by user_token unless someone is signed in.
    void renewed(PageEvent& event) {
        if (!user_token_.save_renewed(std::move(event.user_token))) { // wipes it either way
            return;
        }
        if (hooks_.has_page()) {
            std::string token{user_token_.token()};
            (void)hooks_.set_page_token(std::move(token));
        }
    }

    // Nobody signed in: nothing to take out of the keyring, so nothing starts
    // (UserToken::sign_out()). A sign-in under way ends, and its page stops
    // answering. If its token is being saved already, the page stays up to
    // hear from sync() that it wasn't kept.
    [[nodiscard]] SignOutAnswer sign_out() {
        const bool nobody = user_token_.state() == common::AuthState::SignedOut;
        if (user_token_.state() == common::AuthState::SigningIn && !saving_ && hooks_.has_page()) {
            hooks_.cancel_sign_in();
            hooks_.forget_waiting();
        }
        return {.status = user_token_.sign_out(), .answer_now = nobody};
    }

  private:
    UserToken& user_token_;
    SignInHooks hooks_;
    PageAuthSync page_auth_;
    bool saving_ = false; // a token is on its way into the keyring
};

} // namespace am::daemon
