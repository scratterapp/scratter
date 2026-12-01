// The Music-User-Token's vault calls on a thread of their own
// (src/daemon/user_token.hpp). Most tests hand UserToken their own vault; the
// last ones use the real keyring under a throwaway service name, and skip
// without one.

#include "daemon/user_token.hpp"

#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace {

using namespace std::chrono_literals;
using am::common::AuthProblem;
using am::common::AuthState;
using am::common::CommandStatus;
using am::daemon::SavedUserToken;
using am::daemon::UserToken;

// Runs the reactor until `user_token` has finished a vault call, or 5 s.
bool wait_for_finish(am::pal::Reactor& reactor, UserToken& user_token) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!reactor.run_once(50ms)) {
            return false;
        }
        if (user_token.take_finished()) {
            return true;
        }
    }
    return false;
}

// A vault call that waits until the test lets it go.
struct Gate {
    std::mutex mutex;
    std::condition_variable cv;
    bool open = false;
    void release() {
        {
            std::lock_guard lock(mutex);
            open = true;
        }
        cv.notify_all();
    }
    void wait() {
        std::unique_lock lock(mutex);
        cv.wait(lock, [this] { return open; });
    }
};

UserToken::Vault vault_with(SavedUserToken saved, std::shared_ptr<std::atomic<int>> removes = {}) {
    return {.read = [saved = std::move(saved)] { return saved; },
            .remove = [removes = std::move(removes)] -> std::expected<void, std::string> {
                if (removes) {
                    ++*removes;
                }
                return {};
            }};
}

SavedUserToken signed_in() {
    return {.state = AuthState::SignedIn, .token = "user-token", .problem = {}, .refused = false};
}

} // namespace

TEST_CASE("the state is Checking until the vault has been read", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    UserToken user_token(*reactor, vault_with(signed_in()));
    CHECK(user_token.state() == AuthState::Checking);
    CHECK_FALSE(user_token.take_finished()); // nothing started

    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    CHECK_FALSE(user_token.take_finished()); // taken once
}

TEST_CASE("nothing saved is SignedOut, and no vault is Unavailable", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    {
        UserToken user_token(
            *reactor,
            vault_with(
                {.state = AuthState::SignedOut, .token = {}, .problem = {}, .refused = false}));
        user_token.start_reading();
        REQUIRE(wait_for_finish(*reactor, user_token));
        CHECK(user_token.state() == AuthState::SignedOut);
    }
    {
        UserToken user_token(*reactor, vault_with({.state = AuthState::Unavailable,
                                                   .token = {},
                                                   .problem = "no keyring",
                                                   .refused = false}));
        user_token.start_reading();
        REQUIRE(wait_for_finish(*reactor, user_token));
        CHECK(user_token.state() == AuthState::Unavailable);
        CHECK(user_token.sign_out() == CommandStatus::Failed); // nowhere to remove it from
    }
}

TEST_CASE("signing out removes the token and says SignedOut", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto removes = std::make_shared<std::atomic<int>>(0);
    UserToken user_token(*reactor, vault_with(signed_in(), removes));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));

    CHECK(user_token.sign_out() == CommandStatus::Ok);
    CHECK(user_token.state() == AuthState::SignedIn); // until the vault says it's gone
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(*removes == 1);

    // Signing out again has nothing to do: Ok, but the vault isn't asked
    // (a locked keyring would ask for its password for nothing), so there's
    // no call to finish. The server tells the asker the state itself.
    CHECK(user_token.sign_out() == CommandStatus::Ok);
    CHECK_FALSE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(*removes == 1);
}

TEST_CASE("a sign-out the vault refuses leaves it signed in", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    UserToken user_token(*reactor, {.read = [] { return signed_in(); },
                                    .remove = [] -> std::expected<void, std::string> {
                                        return std::unexpected("the keyring is locked");
                                    }});
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK(user_token.sign_out() == CommandStatus::Ok);
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    // ...and says why, so the client that asked can say it failed.
    CHECK(user_token.problem() == AuthProblem::VaultRefused);

    // The problem lasts until the next attempt starts.
    CHECK(user_token.sign_out() == CommandStatus::Ok);
    CHECK(user_token.problem() == AuthProblem::None);
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.problem() == AuthProblem::VaultRefused);
}

TEST_CASE("a keyring that wouldn't open is read again on a query", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto reads = std::make_shared<std::atomic<int>>(0);
    UserToken user_token(*reactor,
                         {.read =
                              [reads] {
                                  // Refused the first time (a dismissed
                                  // password prompt), unlocked the second.
                                  if (++*reads == 1) {
                                      return SavedUserToken{.state = AuthState::Unavailable,
                                                            .token = {},
                                                            .problem = "dismissed",
                                                            .refused = true};
                                  }
                                  return signed_in();
                              },
                          .remove = [] -> std::expected<void, std::string> { return {}; }});
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::Unavailable);
    CHECK(user_token.problem() == AuthProblem::VaultRefused);

    CHECK(user_token.read_again_if_refused());
    CHECK(user_token.state() == AuthState::Checking);
    CHECK_FALSE(user_token.read_again_if_refused()); // one read at a time
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK(*reads == 2);

    // Nothing to read again once it's worked, or with no keyring at all.
    CHECK_FALSE(user_token.read_again_if_refused());
}

TEST_CASE("no keyring at all isn't read again", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    UserToken user_token(*reactor, vault_with({.state = AuthState::Unavailable,
                                               .token = {},
                                               .problem = "no keyring",
                                               .refused = false}));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK_FALSE(user_token.read_again_if_refused());
}

TEST_CASE("a sign-out while the vault is still read fails, a second one joins the first",
          "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto gate = std::make_shared<Gate>();
    auto removes = std::make_shared<std::atomic<int>>(0);
    UserToken user_token(*reactor, {.read =
                                        [gate] {
                                            gate->wait();
                                            return signed_in();
                                        },
                                    .remove = [gate, removes] -> std::expected<void, std::string> {
                                        ++*removes;
                                        gate->wait();
                                        return {};
                                    }});
    user_token.start_reading();
    CHECK(user_token.sign_out() == CommandStatus::Failed); // still Checking
    gate->release();
    REQUIRE(wait_for_finish(*reactor, user_token));

    CHECK(user_token.sign_out() == CommandStatus::Ok);
    CHECK(user_token.sign_out() == CommandStatus::Ok); // already under way
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(*removes == 1);
}

TEST_CASE("a UserToken that goes away first never touches the reactor", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    bool woke = false;
    reactor->set_wake_callback([&] { woke = true; });

    auto gate = std::make_shared<Gate>();
    auto done = std::make_shared<std::atomic<bool>>(false);
    {
        UserToken user_token(*reactor, {.read =
                                            [gate, done] {
                                                gate->wait();
                                                done->store(true);
                                                return signed_in();
                                            },
                                        .remove = {}});
        user_token.start_reading();
    } // gone while the read waits, like a daemon quitting during a keyring prompt
    gate->release();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!done->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(done->load());
    (void)reactor->run_once(200ms); // time for the thread to finish what comes after the read
    CHECK_FALSE(woke);
}

TEST_CASE("the keyring's sign-in round-trips under a throwaway service", "[user-token]") {
    // Like test_credential_vault.cpp: a service of its own, emptied first in
    // case a crashed run left something behind.
    const std::string service = std::string(am::pal::kVaultService) + "-test-user-token";
    auto vault = am::pal::CredentialVault::open(service);
    if (!vault) {
        CHECK(vault.error() == std::errc::function_not_supported);
        WARN("no password store here (" << vault.error().message() << "), skipping");
        return;
    }
    REQUIRE(vault->remove(am::pal::kMusicUserTokenSecret).has_value());
    CHECK(am::daemon::read_saved_user_token(service).state == AuthState::SignedOut);

    REQUIRE(vault->store(am::pal::kMusicUserTokenSecret, "user-token").has_value());
    const SavedUserToken saved = am::daemon::read_saved_user_token(service);
    CHECK(saved.state == AuthState::SignedIn);
    CHECK(saved.token == "user-token");

    REQUIRE(am::daemon::remove_saved_user_token(service).has_value());
    CHECK(am::daemon::read_saved_user_token(service).state == AuthState::SignedOut);
}
