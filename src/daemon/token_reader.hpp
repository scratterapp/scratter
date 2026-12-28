#pragma once

// Reads the developer token off the reactor thread, since a locked keyring prompts for its password
// (#4). A read can't be cancelled: check reads_under_way() before exit() and leave with
// std::_Exit() so libsecret isn't torn down under it.

#include "common/ipc_messages.hpp"
#include "credential_vault.hpp"
#include "daemon/keyring_errors.hpp"
#include "net/developer_token.hpp"
#include "net/token_update.hpp"
#include "reactor.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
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

struct MissingToken {
    std::string why;
    common::PlaybackProblem problem = common::PlaybackProblem::NoToken;

    [[nodiscard]] bool keyring_shut() const noexcept {
        return problem == common::PlaybackProblem::KeyringLocked ||
               problem == common::PlaybackProblem::NoKeyring;
    }
};

[[nodiscard]] inline std::expected<std::string, MissingToken> read_saved_developer_token() {
    const auto no_token = [](std::string why) {
        return std::unexpected(MissingToken{.why = std::move(why)});
    };
    auto vault = pal::CredentialVault::open();
    if (!vault) {
        return std::unexpected(
            MissingToken{.why = "there's no keyring to read the developer token from (" +
                                vault.error().message() + ")",
                         .problem = common::PlaybackProblem::NoKeyring});
    }
    auto saved = vault->load(pal::kDeveloperTokenSecret);
    if (!saved) {
        return std::unexpected(MissingToken{
            .why = "couldn't read the developer token from the keyring (" +
                   saved.error().message() + ")",
            .problem = keyring_problem(saved.error()).value_or(common::PlaybackProblem::NoToken)});
    }
    if (!*saved) {
        return no_token("no developer token is saved; import one with "
                        "`amapi token import` (docs/SETUP.md)");
    }
    auto token = net::read_developer_token(**saved);
    net::wipe_secret(**saved);
    if (!token) {
        return no_token("the saved developer token isn't one (" +
                        std::string(net::to_string(token.error())) +
                        "); import it again with `amapi token import`");
    }
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    switch (net::freshness(token->expires_at, now)) {
    case net::Freshness::Expired:
        net::wipe_secret(token->text);
        return no_token("the developer token has expired; sign a new one and import it "
                        "with `amapi token import`");
    case net::Freshness::ExpiresSoon: {
        if (net::built_in_token_source()) {
            break; // they all end this soon, and TokenUpdater gets the next one
        }
        const auto days = std::chrono::floor<std::chrono::days>(token->expires_at - now).count();
        if (days == 0) {
            std::fprintf(stderr, "warning: the developer token runs out in less than a day\n");
        } else {
            std::fprintf(stderr, "warning: the developer token runs out in %lld day%s\n",
                         static_cast<long long>(days), days == 1 ? "" : "s");
        }
        break;
    }
    case net::Freshness::Fresh:
        break;
    }
    return std::move(token->text);
}

class TokenReader {
  public:
    // NewToken: the page refused the last one, so getting it again is an error. Without this, a
    // song Apple answers from its cache loads with a refused token and stays silent (#767).
    enum class Want : std::uint8_t { AnyToken, NewToken };

    using Read = std::function<std::expected<std::string, MissingToken>()>;

    struct Result {
        std::uint64_t request = 0;
        std::expected<std::string, MissingToken> token;
    };

    explicit TokenReader(pal::Reactor& reactor, Read read = read_saved_developer_token)
        : shared_(std::make_shared<Shared>()), read_(std::move(read)) {
        shared_->reactor = &reactor;
    }

    TokenReader(const TokenReader&) = delete;
    TokenReader& operator=(const TokenReader&) = delete;

    // A thread still reading throws its token away and never touches the reactor.
    ~TokenReader() {
        std::lock_guard lock(shared_->mutex);
        shared_->reactor = nullptr;
        if (shared_->result && shared_->result->token) {
            net::wipe_secret(*shared_->result->token);
        }
        shared_->result.reset();
    }

    // A read already under way answers this request instead.
    void start(std::uint64_t request, Want want = Want::AnyToken) {
        if (want == Want::NewToken) {
            want_ = want; // until take(), also when a sign-in asks for any token meanwhile
        }
        std::lock_guard lock(shared_->mutex);
        shared_->wanted = request;
        if (shared_->reading) {
            return;
        }
        shared_->reading = true;
        running_.fetch_add(1, std::memory_order_relaxed);
        std::thread([shared_in = shared_, read_in = read_] mutable {
            // Everything the thread holds, the token included, is gone before the count drops: the
            // daemon may run exit() as soon as it does.
            {
                const std::shared_ptr<Shared> shared = std::move(shared_in);
                const Read read = std::move(read_in);
                finish(*shared, read());
            }
            running_.fetch_sub(1, std::memory_order_release);
        }).detach();
    }

    [[nodiscard]] static bool reads_under_way() noexcept {
        return running_.load(std::memory_order_acquire) != 0;
    }

    // The page got this token from someone else, so it isn't new either.
    void page_has(const std::string& token) { last_hash_ = std::hash<std::string>{}(token); }

    [[nodiscard]] std::optional<Result> take() {
        std::optional<Result> result;
        {
            std::lock_guard lock(shared_->mutex);
            result = std::exchange(shared_->result, std::nullopt);
        }
        if (!result) {
            return result;
        }
        const Want want = std::exchange(want_, Want::AnyToken);
        if (result->token) {
            const std::size_t hash = std::hash<std::string>{}(*result->token);
            if (std::exchange(last_hash_, hash) == hash && want == Want::NewToken) {
                net::wipe_secret(*result->token);
                result->token = std::unexpected(MissingToken{
                    .why = "the keyring has no newer developer token; sign one and import "
                           "it with `amapi token import`",
                    .problem = common::PlaybackProblem::AccessRefused});
            }
        }
        return result;
    }

  private:
    struct Shared;

    static void finish(Shared& shared, std::expected<std::string, MissingToken> token) {
        std::lock_guard lock(shared.mutex);
        shared.reading = false;
        if (shared.reactor == nullptr) {
            if (token) {
                net::wipe_secret(*token);
            }
            return;
        }
        if (shared.result && shared.result->token) {
            net::wipe_secret(*shared.result->token);
        }
        shared.result = Result{.request = shared.wanted, .token = std::move(token)};
        shared.reactor->wake();
    }

    struct Shared {
        std::mutex mutex;
        pal::Reactor* reactor = nullptr;
        bool reading = false;
        std::uint64_t wanted = 0;
        std::optional<Result> result;
    };
    std::shared_ptr<Shared> shared_;
    Read read_;
    Want want_ = Want::AnyToken;
    std::optional<std::size_t> last_hash_; // of the last token the page got
    static inline std::atomic<int> running_{0};
};

} // namespace am::daemon
