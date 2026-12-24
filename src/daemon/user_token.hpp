#pragma once

// The Music-User-Token (#127): what Apple hands out when someone signs in
// with their Apple ID, and what MusicKit needs to play a full song instead of
// a 30-second preview. The daemon keeps it in the credential vault under
// pal::kMusicUserTokenSecret and reads it once at startup (spec 3.3.3, the
// cold boot vault check). What clients hear is only where sign-in stands
// (common::AuthState, in an AuthStatusEvent); the daemon never sends them the
// token, and nothing here prints it. am-ui reads it from the vault itself, for
// the library view (src/client/user_library.hpp).
//
//   UserToken user_token(*reactor, UserToken::keyring(service));
//   user_token.start_reading();          // state() is Checking until it's done
//   reactor->set_wake_callback([&] {
//       if (user_token.take_finished()) { server.broadcast_auth(); }
//   });
//   user_token.sign_out();               // AuthEscalationReq / SignOut
//
//   user_token.begin_sign_in();          // AuthEscalationReq / SignIn: SigningIn
//   user_token.save_sign_in(std::move(token)); // the page signed in: into the vault
//   user_token.end_sign_in(AuthProblem::SignInCancelled); // or it didn't
//   user_token.save_renewed(std::move(token)); // MusicKit renewed it: into the vault
//
// Vault calls can block (a locked keyring asks the user first; see
// credential_vault.hpp), so, like the developer token (token_reader.hpp),
// they run on a thread of their own and the reactor is woken when one is done.
// One runs at a time. Once a UserToken is gone no thread touches the reactor,
// even one still waiting on the keyring. As with the developer token, main()
// leaves with std::_Exit() if one is still at the vault when it's done
// (calls_under_way()), so exit() doesn't tear libsecret down under it.
//
// What clients hear is the state and, after a vault call that didn't do what
// was asked, why (common::AuthProblem): a sign-out the keyring refused stays
// SignedIn with VaultRefused, so amctl and the window can say it failed. The
// problem stays until the next vault call starts.
//
// Signing in happens in the player page (browser_host.hpp): MusicKit opens
// Apple's sign-in window and hands the page the token. This only keeps track
// of where it stands: begin_sign_in() when a client asks, then either
// save_sign_in() with the token, which goes into the vault on the thread and
// is SignedIn once it's there, or end_sign_in() with why it didn't work. The
// token is kept for the page (token()) and wiped when the daemon quits.

#include "common/ipc_messages.hpp"
#include "credential_vault.hpp"
#include "net/developer_token.hpp"
#include "reactor.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace am::daemon {

// What reading the vault found.
struct SavedUserToken {
    common::AuthState state = common::AuthState::Unavailable; // SignedIn, SignedOut or Unavailable
    std::string token;                                        // SignedIn only
    std::string problem; // Unavailable only: a sentence for the log
    // Unavailable only: there is a keyring, but it wouldn't hand the token
    // over (a locked one whose password prompt was dismissed, say). Asking
    // again can work, where with no keyring at all it can't.
    bool refused = false;
};

// Reads the token saved under `service` (pal::kVaultService for the real
// daemon; the tests pass a throwaway one).
[[nodiscard]] inline SavedUserToken read_saved_user_token(const std::string& service) {
    auto vault = pal::CredentialVault::open(service);
    if (!vault) {
        return {.state = common::AuthState::Unavailable,
                .token = {},
                .problem = "there's no keyring to keep an Apple ID sign-in in (" +
                           vault.error().message() + ")",
                .refused = false};
    }
    auto saved = vault->load(pal::kMusicUserTokenSecret);
    if (!saved) {
        return {.state = common::AuthState::Unavailable,
                .token = {},
                .problem = "couldn't read the Apple ID sign-in from the keyring (" +
                           saved.error().message() + ")",
                .refused = true};
    }
    if (!*saved) {
        return {
            .state = common::AuthState::SignedOut, .token = {}, .problem = {}, .refused = false};
    }
    return {.state = common::AuthState::SignedIn,
            .token = std::move(**saved),
            .problem = {},
            .refused = false};
}

// Deletes the token saved under `service`. Deleting one that isn't there
// works too.
[[nodiscard]] inline std::expected<void, std::string>
remove_saved_user_token(const std::string& service) {
    auto vault = pal::CredentialVault::open(service);
    if (!vault) {
        return std::unexpected("there's no keyring (" + vault.error().message() + ")");
    }
    if (auto removed = vault->remove(pal::kMusicUserTokenSecret); !removed) {
        return std::unexpected(removed.error().message());
    }
    return {};
}

// Saves `token` under `service`, replacing what was there.
[[nodiscard]] inline std::expected<void, std::string> save_user_token(const std::string& service,
                                                                      const std::string& token) {
    auto vault = pal::CredentialVault::open(service);
    if (!vault) {
        return std::unexpected("there's no keyring (" + vault.error().message() + ")");
    }
    if (auto stored = vault->store(pal::kMusicUserTokenSecret, token); !stored) {
        return std::unexpected(stored.error().message());
    }
    return {};
}

class UserToken {
  public:
    // What runs on the thread. keyring() is the real one; the tests pass their own.
    struct Vault {
        std::function<SavedUserToken()> read;
        std::function<std::expected<void, std::string>()> remove;
        std::function<std::expected<void, std::string>(const std::string&)> save;
    };

    [[nodiscard]] static Vault keyring(const std::string& service) {
        return {.read = [service] { return read_saved_user_token(service); },
                .remove = [service] { return remove_saved_user_token(service); },
                .save = [service](
                            const std::string& token) { return save_user_token(service, token); }};
    }

    UserToken(pal::Reactor& reactor, Vault vault)
        : shared_(std::make_shared<Shared>()), vault_(std::move(vault)) {
        shared_->reactor = &reactor;
    }

    UserToken(const UserToken&) = delete;
    UserToken& operator=(const UserToken&) = delete;

    // A thread still at the vault carries on, finds this gone, and throws
    // away what it read. It never touches the reactor after this.
    ~UserToken() {
        std::lock_guard lock(shared_->mutex);
        shared_->reactor = nullptr;
        if (shared_->finished) {
            net::wipe_secret(shared_->finished->read.token);
            net::wipe_secret(shared_->finished->token);
        }
        shared_->finished.reset();
        net::wipe_secret(token_);
    }

    // The cold boot check: reads the vault. Call once, at startup.
    void start_reading() {
        if (job_ == Job::None) {
            run(Job::Read);
        }
    }

    // AuthEscalationReq / Query. When the last read found a keyring that
    // wouldn't hand the token over, reads it again (state() is Checking until
    // it's done), since this time it may be unlocked. True if it did.
    bool read_again_if_refused() {
        if (job_ != Job::None || state_ != common::AuthState::Unavailable ||
            problem_ != common::AuthProblem::VaultRefused) {
            return false;
        }
        state_ = common::AuthState::Checking;
        run(Job::Read);
        return true;
    }

    // AuthEscalationReq / SignOut. Ok once the token is on its way out of the
    // vault; take_finished() says when it's done. Ok as well, with nothing to
    // do and no vault call, when nobody is signed in (the spec's table: Ack,
    // then the state, which stays SignedOut). Failed while the vault is still
    // being read (Checking), or when there's no vault to sign out of
    // (Unavailable).
    //
    // During a sign-in (SigningIn) it's SignedOut at once, and the daemon
    // closes the sign-in window; take_finished() is true next time, so every
    // client hears. If the page had already signed in and the token is on its
    // way into the vault, it's taken out again as soon as it's there, and
    // clients hear only how that went: still SigningIn until then, never
    // SignedIn on the way (#155).
    [[nodiscard]] common::CommandStatus sign_out() {
        if (job_ == Job::Remove) {
            return common::CommandStatus::Ok; // already going
        }
        if (job_ == Job::Save || job_ == Job::Renew) {
            sign_out_after_save_ = true;
            return common::CommandStatus::Ok;
        }
        if (state_ == common::AuthState::SigningIn) {
            state_ = common::AuthState::SignedOut;
            problem_ = common::AuthProblem::None;
            changed_ = true;
            return common::CommandStatus::Ok;
        }
        if (job_ == Job::Read || state_ == common::AuthState::Checking ||
            state_ == common::AuthState::Unavailable) {
            return common::CommandStatus::Failed;
        }
        if (state_ == common::AuthState::SignedOut) {
            return common::CommandStatus::Ok; // nothing saved: the keyring isn't asked
        }
        run(Job::Remove);
        return common::CommandStatus::Ok;
    }

    // AuthEscalationReq / SignIn, from SignedOut only: the state is SigningIn
    // from here, and take_finished() is true next time so every client hears.
    // The daemon opens the sign-in window. False, with nothing changed, in
    // any other state; the spec's table says what the daemon answers then.
    [[nodiscard]] bool begin_sign_in() {
        if (job_ != Job::None || state_ != common::AuthState::SignedOut) {
            return false;
        }
        state_ = common::AuthState::SigningIn;
        problem_ = common::AuthProblem::None; // a new attempt
        changed_ = true;
        return true;
    }

    // The page signed in and handed over this Music-User-Token. It goes into
    // the vault on the thread; still SigningIn until it's there, then
    // SignedIn, or SignedOut with VaultRefused if the vault wouldn't keep it.
    // Ignored (and the token wiped) unless a sign-in is open: one the client
    // signed out of, or a page that says so unasked, doesn't count. `token` is
    // moved from and left empty either way. True if it's being saved.
    bool save_sign_in(std::string&& token) {
        if (job_ != Job::None || state_ != common::AuthState::SigningIn || token.empty()) {
            net::wipe_secret(token);
            return false;
        }
        run(Job::Save, std::move(token));
        net::wipe_secret(token);
        return true;
    }

    // The player page's MusicKit renewed the token (#300): the new one is
    // token() from here, and goes into the vault on the thread. Clients hear
    // nothing, since where sign-in stands doesn't change; one the vault won't
    // keep is only logged, and used until the daemon quits. Ignored (and
    // wiped) unless signed in with no sign-out on its way, and when it's the
    // token already kept. `token` is moved from and left empty either way. True
    // if it was taken.
    bool save_renewed(std::string&& token) {
        if (state_ != common::AuthState::SignedIn || (job_ != Job::None && job_ != Job::Renew) ||
            sign_out_after_save_ || token.empty() || token == token_) {
            net::wipe_secret(token);
            return false;
        }
        net::wipe_secret(token_);
        token_ = token;
        net::wipe_secret(token);
        if (job_ == Job::Renew) {
            renew_again_ = true; // saved after the one on its way
        } else {
            run(Job::Renew, std::string{token_});
        }
        return true;
    }

    // Whether a vault call is under way.
    [[nodiscard]] bool busy() const { return job_ != Job::None; }

    // Whether a sign-in is open and waiting to hear how it ended.
    [[nodiscard]] bool awaiting_sign_in() const {
        return job_ == Job::None && state_ == common::AuthState::SigningIn;
    }

    // The sign-in ended without a token: `why` is SignInCancelled (the window
    // was closed) or SignInFailed. SignedOut, with that problem. Ignored
    // unless a sign-in is open and nothing is being saved yet.
    void end_sign_in(common::AuthProblem why) {
        if (job_ != Job::None || state_ != common::AuthState::SigningIn) {
            return;
        }
        state_ = common::AuthState::SignedOut;
        problem_ = why;
        changed_ = true;
        std::fprintf(stderr, "%s\n",
                     why == common::AuthProblem::SignInCancelled
                         ? "the Apple ID sign-in was closed before it finished"
                         : "the Apple ID sign-in didn't work");
    }

    // Call on the reactor's thread when it wakes. True when a vault call has
    // finished, whether or not state() changed: every client is told then,
    // so the one that asked for a sign-out always hears back. True as well
    // when a sign-in has started or ended without a vault call. Not for a
    // save a sign-out came during: the Remove it starts is what's told.
    [[nodiscard]] bool take_finished() {
        std::optional<Finished> done;
        {
            std::lock_guard lock(shared_->mutex);
            done = std::exchange(shared_->finished, std::nullopt);
        }
        if (!done) {
            return std::exchange(changed_, false);
        }
        changed_ = false; // whatever it was, this event (or the Remove's) says it too
        job_ = Job::None;
        if (done->job == Job::Save) {
            return finish_save(*done);
        }
        if (done->job == Job::Renew) {
            finish_renewal(*done);
            return false;
        }
        if (done->job == Job::Read) {
            state_ = done->read.state;
            problem_ =
                done->read.refused ? common::AuthProblem::VaultRefused : common::AuthProblem::None;
            net::wipe_secret(token_);
            token_ = std::move(done->read.token);
            if (state_ == common::AuthState::Unavailable) {
                std::fprintf(stderr, "can't keep an Apple ID sign-in: %s\n",
                             done->read.problem.c_str());
            } else {
                std::fprintf(stderr, "%s\n",
                             state_ == common::AuthState::SignedIn
                                 ? "signed in with an Apple ID: songs play in full"
                                 : "nobody has signed in with an Apple ID: songs play as "
                                   "30-second previews");
            }
            return true;
        }
        if (done->written) {
            net::wipe_secret(token_);
            state_ = common::AuthState::SignedOut;
            problem_ = common::AuthProblem::None;
            std::fprintf(stderr, "signed out of the Apple ID: songs play as 30-second previews\n");
        } else {
            // Still saved, so still signed in, here and at the next start.
            // (A sign-out that came during the save gets here from SigningIn.)
            state_ = common::AuthState::SignedIn;
            problem_ = common::AuthProblem::VaultRefused;
            std::fprintf(stderr, "couldn't sign out: %s\n", done->written.error().c_str());
        }
        return true;
    }

    [[nodiscard]] common::AuthState state() const { return state_; }

    // The Music-User-Token, for the player page: empty unless SignedIn.
    [[nodiscard]] std::string_view token() const {
        return state_ == common::AuthState::SignedIn ? std::string_view{token_}
                                                     : std::string_view{};
    }

    // Why the last vault call didn't do what was asked, or None.
    [[nodiscard]] common::AuthProblem problem() const { return problem_; }

    // Whether any UserToken's thread, even a gone one's, is still at the vault.
    [[nodiscard]] static bool calls_under_way() noexcept {
        return running_.load(std::memory_order_acquire) != 0;
    }

  private:
    enum class Job : std::uint8_t { None, Read, Remove, Save, Renew };

    struct Finished {
        Job job = Job::None;
        SavedUserToken read;                      // Job::Read
        std::expected<void, std::string> written; // how Job::Remove, Save or Renew went
        std::string token; // Job::Save and Job::Renew: the token, handed back
    };

    // True when clients should hear: not when a sign-out came during the
    // save, as they hear how the Remove that it starts goes instead.
    [[nodiscard]] bool finish_save(Finished& done) {
        if (!done.written) {
            net::wipe_secret(done.token);
            state_ = common::AuthState::SignedOut;
            problem_ = common::AuthProblem::VaultRefused;
            sign_out_after_save_ = false; // nothing was saved to take out
            std::fprintf(stderr, "couldn't save the Apple ID sign-in in the keyring: %s\n",
                         done.written.error().c_str());
            return true;
        }
        net::wipe_secret(token_);
        token_ = std::move(done.token); // kept in case the vault won't let it go again
        if (std::exchange(sign_out_after_save_, false)) {
            run(Job::Remove); // a sign-out came while it was being saved: still SigningIn
            return false;
        }
        state_ = common::AuthState::SignedIn;
        problem_ = common::AuthProblem::None;
        std::fprintf(stderr, "signed in with an Apple ID: songs play in full\n");
        return true;
    }

    void finish_renewal(Finished& done) {
        net::wipe_secret(done.token);
        if (done.written) {
            std::fprintf(stderr, "saved the renewed Apple ID sign-in in the keyring\n");
        } else {
            std::fprintf(stderr, "couldn't save the renewed Apple ID sign-in in the keyring: %s\n",
                         done.written.error().c_str());
        }
        const bool again = std::exchange(renew_again_, false);
        if (std::exchange(sign_out_after_save_, false)) {
            run(Job::Remove); // a sign-out came while it was being saved
        } else if (again) {
            run(Job::Renew, std::string{token_});
        }
    }

    // What this and its thread share. The thread holds it too, so it
    // outlives this if it has to.
    struct Shared {
        std::mutex mutex;
        pal::Reactor* reactor = nullptr; // null once the UserToken is gone
        std::optional<Finished> finished;
    };

    void run(Job job, std::string token = {}) {
        job_ = job;
        if (job != Job::Renew) {
            problem_ = common::AuthProblem::None; // a new attempt
        }
        running_.fetch_add(1, std::memory_order_relaxed);
        std::thread([shared_in = shared_, vault_in = vault_, job,
                     token_in = std::move(token)] mutable {
            // As in TokenReader: everything the thread holds, the token
            // included, is gone before the count says the call is over.
            {
                const std::shared_ptr<Shared> shared = std::move(shared_in);
                const Vault vault = std::move(vault_in);
                Finished done{.job = job, .read = {}, .written = {}, .token = std::move(token_in)};
                if (job == Job::Read) {
                    done.read = vault.read();
                } else if (job == Job::Save || job == Job::Renew) {
                    done.written = vault.save(done.token);
                } else {
                    done.written = vault.remove();
                }
                std::lock_guard lock(shared->mutex);
                if (shared->reactor == nullptr) {
                    net::wipe_secret(done.read.token);
                    net::wipe_secret(done.token);
                } else {
                    shared->finished = std::move(done); // one job at a time: nothing to overwrite
                    shared->reactor->wake();
                }
            }
            running_.fetch_sub(1, std::memory_order_release);
        }).detach();
    }

    std::shared_ptr<Shared> shared_;
    Vault vault_;

    // The reactor thread's own.
    Job job_ = Job::None; // the vault call under way
    common::AuthState state_ = common::AuthState::Checking;
    common::AuthProblem problem_ = common::AuthProblem::None;
    std::string token_;                // for the player page, while SignedIn (token())
    bool changed_ = false;             // a sign-in started or ended: tell every client
    bool sign_out_after_save_ = false; // a sign-out came while the token was being saved
    bool renew_again_ = false;         // another renewal came while one was being saved

    static inline std::atomic<int> running_{0}; // threads at the vault
};

// What a settled AuthState means for the player page and for Playback
// (#163, #195, #263). Kept separate from run_daemon() so every transition can
// be unit-tested without CEF.
struct PageAuthStep {
    enum class PlaybackAction : std::uint8_t {
        None,      // page synced on cold boot as SignedOut, or already up to date
        SignedIn,  // reload a preview in full (#163)
        SignedOut, // stop active full-song playback (#263)
    };

    bool send_token = false; // call cef->set_user_token(signed_in ? token : "")
    bool signed_in = false;
    PlaybackAction playback = PlaybackAction::None;
};

// Tracks what sign-in state the player page was last given, distinguishing a
// brand-new page (Unsynced) from one already told. Cold-boot Checking ->
// SignedOut still tells the page "" so any stale browser-profile state is
// cleared, without stopping a song the user just started while signed out.
class PageAuthSync {
  public:
    // A brand-new browser page (start_cef()): nothing sent yet.
    void reset() noexcept { state_ = State::Unsynced; }

    // Plans the next sync for the daemon's current `now` when a browser is
    // running. Ignores Checking and SigningIn so an in-progress check or
    // sign-in window isn't disrupted.
    [[nodiscard]] PageAuthStep plan(common::AuthState now) noexcept {
        using common::AuthState;
        if (now == AuthState::Checking || now == AuthState::SigningIn) {
            return {};
        }
        const bool want_signed_in = now == AuthState::SignedIn;
        const State target = want_signed_in ? State::SignedIn : State::SignedOut;
        if (state_ == target) {
            return {};
        }
        const State previous = state_;
        state_ = target;
        PageAuthStep step{.send_token = true, .signed_in = want_signed_in, .playback = {}};
        if (want_signed_in) {
            step.playback = PageAuthStep::PlaybackAction::SignedIn;
        } else if (previous == State::SignedIn) {
            step.playback = PageAuthStep::PlaybackAction::SignedOut;
        }
        return step;
    }

  private:
    enum class State : std::uint8_t { Unsynced, SignedOut, SignedIn };
    State state_ = State::Unsynced;
};

} // namespace am::daemon
