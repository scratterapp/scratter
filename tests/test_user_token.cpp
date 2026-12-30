#include "daemon/user_token.hpp"

#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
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
    CHECK_FALSE(user_token.take_finished());

    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    CHECK_FALSE(user_token.take_finished());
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
        CHECK(user_token.sign_out() == CommandStatus::Failed);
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
    CHECK(user_token.state() == AuthState::SignedIn);
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(*removes == 1);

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
    CHECK(user_token.problem() == AuthProblem::VaultRefused);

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
    CHECK_FALSE(user_token.read_again_if_refused());
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK(*reads == 2);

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
    CHECK(user_token.sign_out() == CommandStatus::Failed);
    gate->release();
    REQUIRE(wait_for_finish(*reactor, user_token));

    CHECK(user_token.sign_out() == CommandStatus::Ok);
    CHECK(user_token.sign_out() == CommandStatus::Ok);
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(*removes == 1);
}

TEST_CASE("a sign-in starts only from SignedOut", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    {
        UserToken user_token(*reactor, vault_with(signed_in()));
        CHECK_FALSE(user_token.begin_sign_in());
        user_token.start_reading();
        REQUIRE(wait_for_finish(*reactor, user_token));
        CHECK_FALSE(user_token.begin_sign_in());
        CHECK(user_token.state() == AuthState::SignedIn);
        CHECK_FALSE(user_token.take_finished());
    }
    {
        UserToken user_token(*reactor, vault_with(signed_out()));
        user_token.start_reading();
        REQUIRE(wait_for_finish(*reactor, user_token));
        CHECK(user_token.begin_sign_in());
        CHECK(user_token.state() == AuthState::SigningIn);
        CHECK(user_token.take_finished());
        CHECK_FALSE(user_token.take_finished());
        CHECK_FALSE(user_token.begin_sign_in());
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
    // save_sign_in() takes the token by rvalue reference and wipes it, which is what this checks.
    CHECK(token.empty()); // NOLINT(bugprone-use-after-move)
    CHECK(user_token.state() == AuthState::SigningIn);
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
    CHECK_FALSE(wait_for_finish(*reactor, user_token));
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
    CHECK(user_token.take_finished());
    CHECK(*removes == 0);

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
    std::vector<AuthState> states;
    REQUIRE(wait_for_finish(*reactor, user_token, states));
    for (const AuthState state : states) {
        CHECK(state != AuthState::SignedIn);
    }
    CHECK(user_token.state() == AuthState::SignedOut);
    CHECK(user_token.problem() == AuthProblem::None);
    CHECK(user_token.token().empty());
    CHECK(*removes == 1);
    CHECK_FALSE(user_token.take_finished());
    CHECK(user_token.begin_sign_in());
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
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    CHECK(user_token.problem() == AuthProblem::VaultRefused);
    CHECK(user_token.token() == "music-user-token");
    CHECK_FALSE(user_token.take_finished());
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
    CHECK(user_token.problem() == AuthProblem::VaultRefused);
    CHECK(user_token.token().empty());
    CHECK_FALSE(user_token.take_finished());
    CHECK(user_token.begin_sign_in());
    CHECK(*removes == 0);
}

TEST_CASE("signing in works again after a sign-out during a refused save", "[user-token]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto saves = std::make_shared<Saves>();
    saves->refuse = true;
    auto removes = std::make_shared<std::atomic<int>>(0);
    UserToken user_token(*reactor, saving_vault(saves, removes));
    user_token.start_reading();
    REQUIRE(wait_for_finish(*reactor, user_token));
    REQUIRE(user_token.begin_sign_in());
    (void)user_token.take_finished();
    REQUIRE(user_token.save_sign_in("first-token"));
    CHECK(user_token.sign_out() == CommandStatus::Ok);
    REQUIRE(wait_for_finish(*reactor, user_token));
    REQUIRE(user_token.state() == AuthState::SignedOut);

    {
        std::lock_guard lock(saves->mutex);
        saves->refuse = false;
    }
    REQUIRE(user_token.begin_sign_in());
    (void)user_token.take_finished();
    REQUIRE(user_token.save_sign_in("second-token"));
    REQUIRE(wait_for_finish(*reactor, user_token));
    CHECK(user_token.state() == AuthState::SignedIn);
    CHECK(user_token.token() == "second-token");
    CHECK(*removes == 0);
}

namespace {

struct Renewal {
    std::expected<am::pal::Reactor, std::error_code> reactor = am::pal::Reactor::create();
    std::shared_ptr<Saves> saves = std::make_shared<Saves>();
    std::shared_ptr<std::atomic<int>> removes = std::make_shared<std::atomic<int>>(0);
    std::shared_ptr<Gate> gate = std::make_shared<Gate>();
    std::optional<UserToken> user_token;

    Renewal() {
        REQUIRE(reactor.has_value());
        UserToken::Vault vault = saving_vault(saves, removes, gate);
        vault.read = [] { return signed_in(); };
        user_token.emplace(*reactor, std::move(vault));
        user_token->start_reading();
        REQUIRE(wait_for_finish(*reactor, *user_token));
        REQUIRE(user_token->token() == "user-token");
    }

    // A renewal is never reported, so this waits for the thread and not for a finish.
    void let_saves_finish() {
        gate->release();
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (user_token->busy() && std::chrono::steady_clock::now() < deadline) {
            REQUIRE(reactor->run_once(50ms));
            CHECK_FALSE(user_token->take_finished());
        }
        CHECK_FALSE(user_token->busy());
    }

    [[nodiscard]] int saved() const {
        std::lock_guard lock(saves->mutex);
        return saves->count;
    }
    [[nodiscard]] std::string last_saved() const {
        std::lock_guard lock(saves->mutex);
        return saves->last;
    }
};

} // namespace

TEST_CASE("a renewed token is used at once and saved quietly (#300)", "[user-token]") {
    Renewal f;
    std::string token = "renewed";
    const bool saved = f.user_token->save_renewed(std::move(token));
    CHECK(saved);
    CHECK(token.empty()); // NOLINT(bugprone-use-after-move): wiped
    CHECK(f.user_token->token() == "renewed");
    CHECK(f.user_token->state() == AuthState::SignedIn);
    f.let_saves_finish();
    CHECK(f.saved() == 1);
    CHECK(f.last_saved() == "renewed");
    CHECK(f.user_token->token() == "renewed");
    CHECK(f.user_token->problem() == AuthProblem::None);
}

TEST_CASE("a token renewed during a save is saved after it", "[user-token]") {
    Renewal f;
    CHECK(f.user_token->save_renewed("second"));
    CHECK(f.user_token->save_renewed("third"));
    CHECK(f.user_token->save_renewed("fourth"));
    f.let_saves_finish();
    CHECK(f.saved() == 2);
    CHECK(f.last_saved() == "fourth");
    CHECK(f.user_token->token() == "fourth");
}

TEST_CASE("a renewal the vault refuses keeps the user signed in", "[user-token]") {
    Renewal f;
    f.saves->refuse = true;
    CHECK(f.user_token->save_renewed("renewed"));
    f.let_saves_finish();
    CHECK(f.user_token->state() == AuthState::SignedIn);
    CHECK(f.user_token->problem() == AuthProblem::None);
    CHECK(f.user_token->token() == "renewed");
}

TEST_CASE("a sign-out while a renewed token is saved takes it out again", "[user-token]") {
    Renewal f;
    REQUIRE(f.user_token->save_renewed("renewed"));
    CHECK(f.user_token->sign_out() == CommandStatus::Ok);
    CHECK_FALSE(f.user_token->save_renewed("too-late"));
    f.gate->release();
    REQUIRE(wait_for_finish(*f.reactor, *f.user_token));
    CHECK(f.user_token->state() == AuthState::SignedOut);
    CHECK(f.user_token->token().empty());
    CHECK(f.saved() == 1);
    CHECK(*f.removes == 1);
}

TEST_CASE("only a new token for a signed-in user counts as renewed", "[user-token]") {
    Renewal f;
    CHECK_FALSE(f.user_token->save_renewed("user-token"));
    CHECK_FALSE(f.user_token->save_renewed(""));
    CHECK(f.user_token->token() == "user-token");
    CHECK_FALSE(f.user_token->busy());

    REQUIRE(f.user_token->sign_out() == CommandStatus::Ok);
    CHECK(f.user_token->sign_out() == CommandStatus::Ok); // joins the first
    CHECK_FALSE(f.user_token->save_renewed("renewed"));
    REQUIRE(wait_for_finish(*f.reactor, *f.user_token));
    CHECK_FALSE(f.user_token->save_renewed("renewed"));
    CHECK(f.user_token->state() == AuthState::SignedOut);
    CHECK(f.user_token->token().empty());
    CHECK(f.saved() == 0);
    CHECK(*f.removes == 1);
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
    }
    gate->release();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!done->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(done->load());
    // done is set inside the read; give the thread time to finish what follows it.
    (void)reactor->run_once(200ms);
    CHECK_FALSE(woke);
}

TEST_CASE("the keyring's sign-in round-trips under a throwaway service", "[user-token]") {
    const std::string service = std::string(am::pal::kVaultService) + "-test-user-token-" +
                                std::to_string(std::random_device{}());
    auto vault = am::pal::CredentialVault::open(service);
    if (!vault) {
        CHECK(vault.error() == std::errc::function_not_supported);
        WARN("no password store here (" << vault.error().message() << "), skipping");
        return;
    }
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

    SECTION("a sign-in from the browser page that saved cleanly triggers a SignedIn reload") {
        REQUIRE(sync.plan(AuthState::SignedOut).send_token);
        CHECK_FALSE(sync.plan(AuthState::SigningIn).send_token);
        const auto step = sync.plan(AuthState::SignedIn);
        CHECK(step.send_token);
        CHECK(step.signed_in);
        CHECK(step.playback == Action::SignedIn);
    }
}
