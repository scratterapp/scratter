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
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::common::AuthProblem;
using am::common::AuthState;
using am::common::CommandStatus;
using am::daemon::SavedUserToken;
using am::daemon::UserToken;

// Runs the reactor until `user_token` has finished a vault call, or 5 s.
// `states` gets the state after every pass of the reactor, so a test can
// check what the daemon could have read on the way, told to clients or not.
bool wait_for_finish(am::pal::Reactor& reactor, UserToken& user_token,
                     std::vector<AuthState>& states) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!reactor.run_once(50ms)) {
            return false;
        }
        const bool finished = user_token.take_finished();
        states.push_back(user_token.state());
        if (finished) {
            return true;
        }
    }
    return false;
}

bool wait_for_finish(am::pal::Reactor& reactor, UserToken& user_token) {
    std::vector<AuthState> states;
    return wait_for_finish(reactor, user_token, states);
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
            },
            .save = [](const std::string&) -> std::expected<void, std::string> { return {}; }};
}

SavedUserToken signed_out() {
    return {.state = AuthState::SignedOut, .token = {}, .problem = {}, .refused = false};
}

// What a fake vault was asked to save, and whether it says yes.
struct Saves {
    std::mutex mutex;
    std::string last;
    int count = 0;
    bool refuse = false;
};

UserToken::Vault saving_vault(std::shared_ptr<Saves> saves,
                              std::shared_ptr<std::atomic<int>> removes = {},
                              std::shared_ptr<Gate> gate = {}) {
    return {.read = [] { return signed_out(); },
            .remove = [removes = std::move(removes)] -> std::expected<void, std::string> {
                if (removes) {
                    ++*removes;
                }
                return {};
            },
            .save = [saves = std::move(saves), gate = std::move(gate)](
                        const std::string& token) -> std::expected<void, std::string> {
                if (gate) {
                    gate->wait();
                }
                std::lock_guard lock(saves->mutex);
                ++saves->count;
                saves->last = token;
                if (saves->refuse) {
                    return std::unexpected("the keyring is locked");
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
        UserToken user_token(*reactor, vault_with(signed_out()));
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
                                    },
                                    .save = {}});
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
                          .remove = [] -> std::expected<void, std::string> { return {}; },
                          .save = {}});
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
                                    },
                                    .save = {}});
    user_token.start_reading();
    CHECK(user_token.sign_out() == CommandStatus::Failed); // still Checking
    gate->release();
    REQUIRE(wait_for_finish(*reactor, user_token));

    CHECK(user_token.sign_out() == CommandStatus::Ok);
    CHECK(user_token.sign_out() == CommandStatus::Ok); // already under way
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(*removes == 1);
}

TEST_CASE("a sign-in starts only from SignedOut", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    {
        UserToken user_token(*reactor, vault_with(signed_in()));
        CHECK_FALSE(user_token.begin_sign_in()); // still Checking
        user_token.start_reading();
        REQUIRE(wait_for_finish(*reactor, user_token));
        CHECK_FALSE(user_token.begin_sign_in()); // signed in already
        CHECK(user_token.state() == AuthState::SignedIn);
        CHECK_FALSE(user_token.take_finished()); // nothing changed
    }
    {
        UserToken user_token(*reactor, vault_with(signed_out()));
        user_token.start_reading();
        REQUIRE(wait_for_finish(*reactor, user_token));
        CHECK(user_token.begin_sign_in());
        CHECK(user_token.state() == AuthState::SigningIn);
        CHECK(user_token.take_finished()); // every client hears SigningIn
        CHECK_FALSE(user_token.take_finished());
        CHECK_FALSE(user_token.begin_sign_in()); // the window is open already
    }
}

TEST_CASE("a sign-in saves the token, and SignedIn once the vault has it", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto saves = std::make_shared<Saves>();
    UserToken user_token(*reactor, saving_vault(saves));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    REQUIRE(user_token.begin_sign_in());
    CHECK(user_token.take_finished());

    std::string token = "music-user-token";
    const bool saved = user_token.save_sign_in(std::move(token));
    CHECK(saved);
    // save_sign_in takes the token by rvalue reference and wipes it, so
    // reading it after the move is the point of the check.
    CHECK(token.empty());                              // NOLINT(bugprone-use-after-move)
    CHECK(user_token.state() == AuthState::SigningIn); // until the vault has it
    CHECK(user_token.token().empty());
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK(user_token.token() == "music-user-token");
    std::lock_guard lock(saves->mutex);
    CHECK(saves->count == 1);
    CHECK(saves->last == "music-user-token");
}

TEST_CASE("a token the vault won't keep is SignedOut with VaultRefused", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto saves = std::make_shared<Saves>();
    saves->refuse = true;
    UserToken user_token(*reactor, saving_vault(saves));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    REQUIRE(user_token.begin_sign_in());
    CHECK(user_token.save_sign_in("music-user-token"));
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(user_token.problem() == AuthProblem::VaultRefused);
    CHECK(user_token.token().empty());

    // The problem lasts until the next attempt starts.
    CHECK(user_token.begin_sign_in());
    CHECK(user_token.problem() == AuthProblem::None);
}

TEST_CASE("a sign-in that ends without a token says why", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    UserToken user_token(*reactor, vault_with(signed_out()));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));

    REQUIRE(user_token.begin_sign_in());
    (void)user_token.take_finished();
    user_token.end_sign_in(AuthProblem::SignInCancelled);
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(user_token.problem() == AuthProblem::SignInCancelled);
    CHECK(user_token.take_finished());

    REQUIRE(user_token.begin_sign_in());
    user_token.end_sign_in(AuthProblem::SignInFailed);
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(user_token.problem() == AuthProblem::SignInFailed);

    // A second ending for the same sign-in (MusicKit and the window can both
    // say so) changes nothing.
    user_token.end_sign_in(AuthProblem::SignInCancelled);
    CHECK(user_token.problem() == AuthProblem::SignInFailed);
}

TEST_CASE("a token or an ending nobody asked for is ignored", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto saves = std::make_shared<Saves>();
    UserToken user_token(*reactor, saving_vault(saves));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));

    std::string token = "planted-token";
    const bool saved = user_token.save_sign_in(std::move(token));
    CHECK_FALSE(saved);
    CHECK(token.empty()); // NOLINT(bugprone-use-after-move): wiped all the same
    user_token.end_sign_in(AuthProblem::SignInFailed);
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK_FALSE(user_token.take_finished());
    CHECK_FALSE(wait_for_finish(*reactor, user_token)); // the vault wasn't asked
    std::lock_guard lock(saves->mutex);
    CHECK(saves->count == 0);
}

TEST_CASE("signing out during a sign-in ends it SignedOut", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto removes = std::make_shared<std::atomic<int>>(0);
    UserToken user_token(*reactor, vault_with(signed_out(), removes));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    REQUIRE(user_token.begin_sign_in());
    (void)user_token.take_finished();

    CHECK(user_token.sign_out() == CommandStatus::Ok);
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK(user_token.take_finished()); // every client hears
    CHECK(*removes == 0);              // nothing was saved, so nothing to remove

    // The page's late answer for the closed window doesn't count.
    CHECK_FALSE(user_token.save_sign_in("late-token"));
    CHECK(user_token.state() == AuthState::SignedOut);
}

TEST_CASE("a sign-out while the token is being saved takes it out again", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto saves = std::make_shared<Saves>();
    auto removes = std::make_shared<std::atomic<int>>(0);
    auto gate = std::make_shared<Gate>();
    UserToken user_token(*reactor, saving_vault(saves, removes, gate));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    REQUIRE(user_token.begin_sign_in());
    (void)user_token.take_finished();
    REQUIRE(user_token.save_sign_in("music-user-token"));

    CHECK(user_token.sign_out() == CommandStatus::Ok);
    gate->release();
    // The save is never told on its own: clients hear the sign-out's result
    // only, and SignedIn is never there to be read (#155). The daemon would
    // otherwise hand the page the token, and the client that asked for the
    // sign-out would hear SignedIn first and say it failed.
    std::vector<AuthState> states;
    REQUIRE(wait_for_finish(*reactor, user_token, states));
    for (const AuthState state : states) {
        CHECK(state != AuthState::SignedIn);
    }
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK(user_token.token().empty());
    CHECK(*removes == 1);
    CHECK_FALSE(user_token.take_finished()); // told once
    CHECK(user_token.begin_sign_in());       // and no vault call is left under way
}

TEST_CASE("a sign-out during the save that the vault refuses stays signed in", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto saves = std::make_shared<Saves>();
    auto gate = std::make_shared<Gate>();
    UserToken::Vault vault = saving_vault(saves, {}, gate);
    vault.remove = [] -> std::expected<void, std::string> {
        return std::unexpected("the keyring is locked");
    };
    UserToken user_token(*reactor, std::move(vault));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    REQUIRE(user_token.begin_sign_in());
    (void)user_token.take_finished();
    REQUIRE(user_token.save_sign_in("music-user-token"));

    CHECK(user_token.sign_out() == CommandStatus::Ok);
    gate->release();
    // One answer, the sign-out's: the token is still in the vault, so still
    // signed in, here and at the next start, with the token for the page.
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    CHECK(user_token.problem() == AuthProblem::VaultRefused);
    CHECK(user_token.token() == "music-user-token");
    CHECK_FALSE(user_token.take_finished()); // told once
}

TEST_CASE("a sign-out during a save the vault refuses has nothing to take out", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto saves = std::make_shared<Saves>();
    saves->refuse = true;
    auto removes = std::make_shared<std::atomic<int>>(0);
    auto gate = std::make_shared<Gate>();
    UserToken user_token(*reactor, saving_vault(saves, removes, gate));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    REQUIRE(user_token.begin_sign_in());
    (void)user_token.take_finished();
    REQUIRE(user_token.save_sign_in("music-user-token"));

    CHECK(user_token.sign_out() == CommandStatus::Ok);
    gate->release();
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(user_token.problem() == AuthProblem::VaultRefused); // the save's
    CHECK(user_token.token().empty());
    CHECK_FALSE(user_token.take_finished()); // told once
    CHECK(user_token.begin_sign_in());       // and no Remove was started
    CHECK(*removes == 0);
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
                                        .remove = {},
                                        .save = {}});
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

    REQUIRE(am::daemon::save_user_token(service, "saved-by-sign-in").has_value());
    CHECK(am::daemon::read_saved_user_token(service).token == "saved-by-sign-in");
    REQUIRE(am::daemon::remove_saved_user_token(service).has_value());
}

TEST_CASE("PageAuthSync distinguishes cold boot from sign-out and refused tokens (#263)",
          "[user-token]") {
    using Action = am::daemon::PageAuthStep::PlaybackAction;
    am::daemon::PageAuthSync sync;

    SECTION("cold boot Checking -> SignedOut or Unavailable sends empty token without stopping") {
        auto step = sync.plan(AuthState::Checking);
        CHECK_FALSE(step.send_token);
        CHECK(step.playback == Action::None);

        step = sync.plan(AuthState::SignedOut);
        CHECK(step.send_token);
        CHECK_FALSE(step.signed_in);
        CHECK(step.playback == Action::None);

        // Already synced as SignedOut: no-op on SignedOut or Unavailable.
        CHECK_FALSE(sync.plan(AuthState::SignedOut).send_token);
        CHECK_FALSE(sync.plan(AuthState::Unavailable).send_token);

        sync.reset();
        step = sync.plan(AuthState::Unavailable);
        CHECK(step.send_token);
        CHECK_FALSE(step.signed_in);
        CHECK(step.playback == Action::None);
    }

    SECTION("cold boot Checking -> SignedIn sends token and reloads preview in full") {
        CHECK_FALSE(sync.plan(AuthState::Checking).send_token);
        const auto step = sync.plan(AuthState::SignedIn);
        CHECK(step.send_token);
        CHECK(step.signed_in);
        CHECK(step.playback == Action::SignedIn);
        // Repeated SignedIn (e.g. refused sign-out with VaultRefused) is a no-op.
        CHECK_FALSE(sync.plan(AuthState::SignedIn).send_token);
    }

    SECTION("SignedIn -> SignedOut or Unavailable sends empty token and stops catalog playback") {
        REQUIRE(sync.plan(AuthState::SignedIn).send_token);
        auto step = sync.plan(AuthState::SignedOut);
        CHECK(step.send_token);
        CHECK_FALSE(step.signed_in);
        CHECK(step.playback == Action::SignedOut);

        REQUIRE(sync.plan(AuthState::SignedIn).send_token);
        step = sync.plan(AuthState::Unavailable);
        CHECK(step.send_token);
        CHECK_FALSE(step.signed_in);
        CHECK(step.playback == Action::SignedOut);
    }

    SECTION("cancelled sign-in without a MusicKit token leaves playback alone") {
        REQUIRE(sync.plan(AuthState::SignedOut).send_token);
        CHECK_FALSE(sync.plan(AuthState::SigningIn).send_token);
        CHECK_FALSE(sync.plan(AuthState::SignedOut).send_token);
    }

    SECTION("MusicKit token that wasn't kept (VaultRefused / Refused) signs page out and stops") {
        REQUIRE(sync.plan(AuthState::SignedOut).send_token);
        sync.page_signed_in_itself();
        CHECK_FALSE(sync.plan(AuthState::SigningIn).send_token);
        const auto step = sync.plan(AuthState::SignedOut);
        CHECK(step.send_token);
        CHECK_FALSE(step.signed_in);
        CHECK(step.playback == Action::SignedOut);
    }

    SECTION("MusicKit sign-in that saved cleanly triggers SignedIn reload") {
        REQUIRE(sync.plan(AuthState::SignedOut).send_token);
        sync.page_signed_in_itself();
        const auto step = sync.plan(AuthState::SignedIn);
        CHECK(step.send_token);
        CHECK(step.signed_in);
        CHECK(step.playback == Action::SignedIn);
    }
}
