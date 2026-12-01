#pragma once

// The Music-User-Token (#127): what Apple hands out when someone signs in
// with their Apple ID, and what MusicKit needs to play a full song instead of
// a 30-second preview. The daemon keeps it in the credential vault under
// pal::kMusicUserTokenSecret and reads it once at startup (spec 3.3.3, the
// cold boot vault check). What clients hear is only where sign-in stands
// (common::AuthState, in an AuthStatusEvent); the token never leaves the
// daemon, and nothing here prints it.
//
//   UserToken user_token(*reactor, UserToken::keyring(service));
//   user_token.start_reading();          // state() is Checking until it's done
//   reactor->set_wake_callback([&] {
//       if (user_token.take_finished()) { server.broadcast_auth(); }
//   });
//   user_token.sign_out();               // AuthEscalationReq / SignOut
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
// Signing in isn't here yet: it needs Apple's sign-in page in a CEF window
// and the real player page (#4) to take the token. Until then the token is
// read and kept, ready for the page, and wiped when the daemon quits.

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

class UserToken {
  public:
    // What runs on the thread. keyring() is the real one; the tests pass their own.
    struct Vault {
        std::function<SavedUserToken()> read;
        std::function<std::expected<void, std::string>()> remove;
    };

    [[nodiscard]] static Vault keyring(const std::string& service) {
        return {.read = [service] { return read_saved_user_token(service); },
                .remove = [service] { return remove_saved_user_token(service); }};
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
    [[nodiscard]] common::CommandStatus sign_out() {
        if (job_ == Job::Remove) {
            return common::CommandStatus::Ok; // already going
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

    // Call on the reactor's thread when it wakes. True when a vault call has
    // finished, whether or not state() changed: every client is told then,
    // so the one that asked for a sign-out always hears back.
    [[nodiscard]] bool take_finished() {
        std::optional<Finished> done;
        {
            std::lock_guard lock(shared_->mutex);
            done = std::exchange(shared_->finished, std::nullopt);
        }
        if (!done) {
            return false;
        }
        job_ = Job::None;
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
        if (done->removed) {
            net::wipe_secret(token_);
            state_ = common::AuthState::SignedOut;
            problem_ = common::AuthProblem::None;
            std::fprintf(stderr, "signed out of the Apple ID: songs play as 30-second previews\n");
        } else {
            // Still saved, so still signed in, here and at the next start.
            problem_ = common::AuthProblem::VaultRefused;
            std::fprintf(stderr, "couldn't sign out: %s\n", done->removed.error().c_str());
        }
        return true;
    }

    [[nodiscard]] common::AuthState state() const { return state_; }

    // Why the last vault call didn't do what was asked, or None.
    [[nodiscard]] common::AuthProblem problem() const { return problem_; }

    // Whether any UserToken's thread, even a gone one's, is still at the vault.
    [[nodiscard]] static bool calls_under_way() noexcept {
        return running_.load(std::memory_order_acquire) != 0;
    }

  private:
    enum class Job : std::uint8_t { None, Read, Remove };

    struct Finished {
        Job job = Job::None;
        SavedUserToken read;                      // Job::Read
        std::expected<void, std::string> removed; // Job::Remove
    };

    // What this and its thread share. The thread holds it too, so it
    // outlives this if it has to.
    struct Shared {
        std::mutex mutex;
        pal::Reactor* reactor = nullptr; // null once the UserToken is gone
        std::optional<Finished> finished;
    };

    void run(Job job) {
        job_ = job;
        problem_ = common::AuthProblem::None; // a new attempt
        running_.fetch_add(1, std::memory_order_relaxed);
        std::thread([shared_in = shared_, vault_in = vault_, job]() mutable {
            // As in TokenReader: everything the thread holds, the token
            // included, is gone before the count says the call is over.
            {
                const std::shared_ptr<Shared> shared = std::move(shared_in);
                const Vault vault = std::move(vault_in);
                Finished done{.job = job, .read = {}, .removed = {}};
                if (job == Job::Read) {
                    done.read = vault.read();
                } else {
                    done.removed = vault.remove();
                }
                std::lock_guard lock(shared->mutex);
                if (shared->reactor == nullptr) {
                    net::wipe_secret(done.read.token);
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
    std::string token_; // for the player page, once it can take it (#127)

    static inline std::atomic<int> running_{0}; // threads at the vault
};

} // namespace am::daemon
