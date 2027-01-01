#pragma once

// Keeps the page's MusicKit sign-in in step with the keyring (#203). No browser here, so the tests
// drive it directly.

#include "common/ipc_messages.hpp"
#include "daemon/browser_host/page_events.hpp"
#include "daemon/user_token.hpp"

#include <cstdio>
#include <functional>
#include <string>
#include <utility>

namespace am::daemon {

struct SignInHooks {
    std::function<bool()> has_page;
    std::function<bool(std::string&& token)> set_page_token;
    std::function<void()> cancel_sign_in;
    std::function<void(bool saved)> sign_in_saved;
    std::function<void()> forget_waiting;
};

class SignInSync {
  public:
    struct SignOutAnswer {
        common::CommandStatus status = common::CommandStatus::Ok;
        bool answer_now = false;
    };

    // `user_token` must outlive this.
    SignInSync(UserToken& user_token, SignInHooks hooks)
        : user_token_(user_token), hooks_(std::move(hooks)) {}

    // The keyring decides, not what MusicKit kept in the browser profile. Not while checking or
    // signing in, which would sign the page out mid-way.
    PageAuthStep::PlaybackAction sync() {
        using PlaybackAction = PageAuthStep::PlaybackAction;
        if (!hooks_.has_page()) {
            // The song of a page that has closed still has to hear of a sign-out.
            const auto step = page_auth_.plan(user_token_.state());
            return step.playback == PlaybackAction::SignedOut ? step.playback
                                                              : PlaybackAction::None;
        }
        if (saving_ && user_token_.state() != common::AuthState::SigningIn) {
            saving_ = false;
            hooks_.sign_in_saved(user_token_.state() == common::AuthState::SignedIn);
        }
        const auto step = page_auth_.plan(user_token_.state());
        if (!step.send_token) {
            return PlaybackAction::None;
        }
        std::string token{user_token_.token()};
        if (!hooks_.set_page_token(std::move(token))) {
            return PlaybackAction::None;
        }
        return step.playback;
    }

    void new_page() {
        page_auth_.reset();
        (void)sync();
    }

    void answered(PageEvent& event) {
        using common::AuthProblem;
        hooks_.forget_waiting();
        switch (event.sign_in) {
        case PageSignIn::SignedIn:
            // The player page gets the token from sync() once the keyring has it.
            if (user_token_.save_sign_in(std::move(event.user_token))) {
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

    void renewed(PageEvent& event) {
        if (!user_token_.save_renewed(std::move(event.user_token))) {
            return;
        }
        if (hooks_.has_page()) {
            std::string token{user_token_.token()};
            (void)hooks_.set_page_token(std::move(token));
        }
    }

    // Nobody signed in: nothing to remove. A token being saved keeps the page up to hear it wasn't
    // kept.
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
    bool saving_ = false;
};

} // namespace am::daemon
