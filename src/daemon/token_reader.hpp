#pragma once

// Reads the developer token from the keyring for the player page (#4), on a
// thread of its own. The keyring can take its time: a locked one asks the
// user for their password first, and the daemon's reactor thread has audio
// to keep going and clients to answer meanwhile (every request gets its
// answer within 2 s). So:
//
//   TokenReader reader(*reactor);       // after the reactor, so it goes first
//   reader.start(load);                 // the reactor wakes when it's read
//   while (...) {
//       (void)reactor->run_once(timeout);
//       if (auto result = reader.take()) { ... result->token ... }
//   }
//
// (The daemon looks after every pass rather than in the wake callback, which
// ShutdownSignal owns on Windows.)
//
// The token is checked (net/developer_token.hpp) before it's handed over, so
// an expired or broken one is a message for the log rather than an
// am:error from Apple. Once the reader is gone no thread touches the reactor,
// even one still waiting on the keyring.
//
// A read can't be called off: a locked keyring's password prompt waits for
// the user. So the daemon doesn't wait for one when it quits, but it mustn't
// let exit() tear down libsecret (or DPAPI) under it either. After its own
// cleanup it checks reads_under_way(), and if one is, it leaves with
// std::_Exit(), which runs no more destructors.

#include "credential_vault.hpp"
#include "daemon/log_line.hpp"
#include "net/developer_token.hpp"
#include "reactor.hpp"

#include <atomic>
#include <chrono>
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

// The saved developer token, checked: the token, or a sentence for the log
// saying what's wrong and what to do.
[[nodiscard]] inline std::expected<std::string, std::string> read_saved_developer_token() {
    auto vault = pal::CredentialVault::open();
    if (!vault) {
        return std::unexpected("there's no keyring to read the developer token from (" +
                               vault.error().message() + ")");
    }
    auto saved = vault->load(pal::kDeveloperTokenSecret);
    if (!saved) {
        return std::unexpected("couldn't read the developer token from the keyring (" +
                               saved.error().message() + ")");
    }
    if (!*saved) {
        return std::unexpected("no developer token is saved; import one with "
                               "`amapi token import` (docs/SETUP.md)");
    }
    auto token = net::read_developer_token(**saved);
    net::wipe_secret(**saved);
    if (!token) {
        return std::unexpected("the saved developer token isn't one (" +
                               std::string(net::to_string(token.error())) +
                               "); import it again with `amapi token import`");
    }
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    switch (net::freshness(token->expires_at, now)) {
    case net::Freshness::Expired:
        net::wipe_secret(token->text);
        return std::unexpected("the developer token has expired; sign a new one and import it "
                               "with `amapi token import`");
    case net::Freshness::ExpiresSoon: {
        const auto days = std::chrono::floor<std::chrono::days>(token->expires_at - now).count();
        if (days == 0) {
            log_line("warning: the developer token runs out in less than a day\n");
        } else {
            log_line("warning: the developer token runs out in %lld day%s\n",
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
    using Read = std::function<std::expected<std::string, std::string>()>;

    struct Result {
        std::uint64_t request = 0; // the start() it answers: the newest when it finished
        std::expected<std::string, std::string> token;
    };

    // `read` is what runs on the thread; the tests pass their own.
    explicit TokenReader(pal::Reactor& reactor, Read read = read_saved_developer_token)
        : shared_(std::make_shared<Shared>()), read_(std::move(read)) {
        shared_->reactor = &reactor;
    }

    TokenReader(const TokenReader&) = delete;
    TokenReader& operator=(const TokenReader&) = delete;

    // A thread still reading carries on, finds the reader gone, and throws
    // its token away. It never touches the reactor after this.
    ~TokenReader() {
        std::lock_guard lock(shared_->mutex);
        shared_->reactor = nullptr;
        if (shared_->result && shared_->result->token) {
            net::wipe_secret(*shared_->result->token);
        }
        shared_->result.reset();
    }

    // Reads the token for `request` (the daemon passes the song's load number,
    // Playback::song_load(), so a read for an earlier load is told apart). If a
    // read is already under way it isn't started twice: its result answers
    // this request instead.
    void start(std::uint64_t request) {
        std::lock_guard lock(shared_->mutex);
        shared_->wanted = request;
        if (shared_->reading) {
            return;
        }
        shared_->reading = true;
        running_.fetch_add(1, std::memory_order_relaxed);
        std::thread([shared_in = shared_, read_in = read_] mutable {
            // Everything the thread holds, the token included, is gone by the
            // end of this block, before the count says the read is over: the
            // daemon may run exit() as soon as it does.
            {
                const std::shared_ptr<Shared> shared = std::move(shared_in);
                const Read read = std::move(read_in);
                finish(*shared, read());
            }
            running_.fetch_sub(1, std::memory_order_release);
        }).detach();
    }

    // Whether any reader's thread, even a gone reader's, is still reading.
    [[nodiscard]] static bool reads_under_way() noexcept {
        return running_.load(std::memory_order_acquire) != 0;
    }

    // The finished read, once; nothing while it's still going.
    [[nodiscard]] std::optional<Result> take() {
        std::lock_guard lock(shared_->mutex);
        return std::exchange(shared_->result, std::nullopt);
    }

  private:
    struct Shared;

    // The thread's end of a read: hands `token` over, or wipes it if the
    // reader is gone.
    static void finish(Shared& shared, std::expected<std::string, std::string> token) {
        std::lock_guard lock(shared.mutex);
        shared.reading = false;
        if (shared.reactor == nullptr) {
            if (token) {
                net::wipe_secret(*token);
            }
            return;
        }
        if (shared.result && shared.result->token) {
            net::wipe_secret(*shared.result->token); // an older one nobody took
        }
        shared.result = Result{.request = shared.wanted, .token = std::move(token)};
        shared.reactor->wake();
    }

    // What the reader and its thread share. The thread holds it too, so it
    // outlives the reader if it has to.
    struct Shared {
        std::mutex mutex;
        pal::Reactor* reactor = nullptr; // null once the reader is gone
        bool reading = false;
        std::uint64_t wanted = 0;
        std::optional<Result> result;
    };
    std::shared_ptr<Shared> shared_;
    Read read_;
    static inline std::atomic<int> running_{0}; // threads inside read()
};

} // namespace am::daemon
