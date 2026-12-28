#pragma once

// The Music-User-Token (#127, spec 3.3.3). Clients only hear where sign-in stands, never the token.
// Vault calls can block, so they run one at a time on their own thread; as with TokenReader, main()
// leaves with std::_Exit() if calls_under_way().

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

struct SavedUserToken {
    common::AuthState state = common::AuthState::Unavailable;
    std::string token;
    std::string problem;
    // There's a keyring but it wouldn't hand the token over, so asking again can work.
    bool refused = false;
};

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

    // A thread still at the vault throws away what it read and never touches the reactor.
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

    void start_reading() {
        if (job_ == Job::None) {
            run(Job::Read);
        }
    }

    bool read_again_if_refused() {
        if (job_ != Job::None || state_ != common::AuthState::Unavailable ||
            problem_ != common::AuthProblem::VaultRefused) {
            return false;
        }
        state_ = common::AuthState::Checking;
        run(Job::Read);
        return true;
    }

    // Ok with nothing to do when nobody is signed in. During SigningIn it's SignedOut at once; a
    // token already being saved is removed once it lands, never reporting SignedIn (#155).
    [[nodiscard]] common::CommandStatus sign_out() {
        remove_was_refusal_ = false;
        if (job_ == Job::Remove) {
            return common::CommandStatus::Ok;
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
            return common::CommandStatus::Ok;
        }
        run(Job::Remove);
        return common::CommandStatus::Ok;
    }

    [[nodiscard]] bool begin_sign_in() {
        if (job_ != Job::None || state_ != common::AuthState::SignedOut) {
            return false;
        }
        state_ = common::AuthState::SigningIn;
        problem_ = common::AuthProblem::None;
        changed_ = true;
        return true;
    }

    // Ignored (and wiped) unless a sign-in is open. `token` is moved from either way.
    bool save_sign_in(std::string&& token) {
        if (job_ != Job::None || state_ != common::AuthState::SigningIn || token.empty()) {
            net::wipe_secret(token);
            return false;
        }
        run(Job::Save, std::move(token));
        net::wipe_secret(token);
        return true;
    }

    // Saved quietly (#300). Ignored unless signed in with no sign-out pending. `token` is moved
    // from either way.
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
            renew_again_ = true;
        } else {
            run(Job::Renew, std::string{token_});
        }
        return true;
    }

    // Apple refused the saved token (#767). Removes it like sign_out(), and reports TokenRefused
    // so the window says why instead of playing previews.
    bool forget_refused() {
        if (state_ != common::AuthState::SignedIn || sign_out_after_save_ ||
            (job_ != Job::None && job_ != Job::Renew)) {
            return false;
        }
        remove_was_refusal_ = true;
        if (job_ == Job::Renew) {
            sign_out_after_save_ = true;
        } else {
            run(Job::Remove);
        }
        return true;
    }

    [[nodiscard]] bool busy() const { return job_ != Job::None; }

    [[nodiscard]] bool awaiting_sign_in() const {
        return job_ == Job::None && state_ == common::AuthState::SigningIn;
    }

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

    // True when clients should hear, except for a save that a sign-out came during: the Remove it
    // starts is reported instead.
    [[nodiscard]] bool take_finished() {
        std::optional<Finished> done;
        {
            std::lock_guard lock(shared_->mutex);
            done = std::exchange(shared_->finished, std::nullopt);
        }
        if (!done) {
            return std::exchange(changed_, false);
        }
        changed_ = false;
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
        const bool refused = std::exchange(remove_was_refusal_, false);
        if (done->written) {
            net::wipe_secret(token_);
            state_ = common::AuthState::SignedOut;
            problem_ = refused ? common::AuthProblem::TokenRefused : common::AuthProblem::None;
            std::fprintf(stderr, "%s\n",
                         refused ? "Apple stopped taking the saved sign-in; forgotten, so songs "
                                   "play as 30-second previews"
                                 : "signed out of the Apple ID: songs play as 30-second previews");
        } else {
            // Still saved, so still signed in.
            state_ = common::AuthState::SignedIn;
            problem_ = common::AuthProblem::VaultRefused;
            std::fprintf(stderr, "couldn't sign out: %s\n", done->written.error().c_str());
        }
        return true;
    }

    [[nodiscard]] common::AuthState state() const { return state_; }

    [[nodiscard]] std::string_view token() const {
        return state_ == common::AuthState::SignedIn ? std::string_view{token_}
                                                     : std::string_view{};
    }

    [[nodiscard]] common::AuthProblem problem() const { return problem_; }

    [[nodiscard]] static bool calls_under_way() noexcept {
        return running_.load(std::memory_order_acquire) != 0;
    }

  private:
    enum class Job : std::uint8_t { None, Read, Remove, Save, Renew };

    struct Finished {
        Job job = Job::None;
        SavedUserToken read;
        std::expected<void, std::string> written;
        std::string token;
    };

    [[nodiscard]] bool finish_save(Finished& done) {
        if (!done.written) {
            net::wipe_secret(done.token);
            state_ = common::AuthState::SignedOut;
            problem_ = common::AuthProblem::VaultRefused;
            sign_out_after_save_ = false;
            std::fprintf(stderr, "couldn't save the Apple ID sign-in in the keyring: %s\n",
                         done.written.error().c_str());
            return true;
        }
        net::wipe_secret(token_);
        token_ = std::move(done.token);
        if (std::exchange(sign_out_after_save_, false)) {
            run(Job::Remove);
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
            run(Job::Remove);
        } else if (again) {
            run(Job::Renew, std::string{token_});
        }
    }

    struct Shared {
        std::mutex mutex;
        pal::Reactor* reactor = nullptr;
        std::optional<Finished> finished;
    };

    void run(Job job, std::string token = {}) {
        job_ = job;
        if (job != Job::Renew) {
            problem_ = common::AuthProblem::None;
        }
        running_.fetch_add(1, std::memory_order_relaxed);
        std::thread([shared_in = shared_, vault_in = vault_, job,
                     token_in = std::move(token)] mutable {
            // Everything the thread holds goes before the count drops: the daemon may exit() after.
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
                    shared->finished = std::move(done);
                    shared->reactor->wake();
                }
            }
            running_.fetch_sub(1, std::memory_order_release);
        }).detach();
    }

    std::shared_ptr<Shared> shared_;
    Vault vault_;

    Job job_ = Job::None;
    common::AuthState state_ = common::AuthState::Checking;
    common::AuthProblem problem_ = common::AuthProblem::None;
    std::string token_;
    bool changed_ = false;
    bool sign_out_after_save_ = false;
    bool remove_was_refusal_ = false;
    bool renew_again_ = false;

    static inline std::atomic<int> running_{0};
};

struct PageAuthStep {
    enum class PlaybackAction : std::uint8_t {
        None,
        SignedIn,
        SignedOut,
    };

    bool send_token = false;
    bool signed_in = false;
    PlaybackAction playback = PlaybackAction::None;
};

// Cold-boot Checking to SignedOut still sends "" to clear stale browser state, without stopping a
// song.
class PageAuthSync {
  public:
    void reset() noexcept { state_ = State::Unsynced; }

    // Ignores Checking and SigningIn so they aren't disrupted.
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
