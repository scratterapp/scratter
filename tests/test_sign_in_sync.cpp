// What the player page is told about the Apple ID sign-in, and what ends one
// (src/daemon/sign_in_sync.hpp, #203), with a made-up vault and no browser.

#include "daemon/sign_in_sync.hpp"

#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::common::AuthProblem;
using am::common::AuthState;
using am::common::CommandStatus;
using am::daemon::PageEvent;
using am::daemon::PageSignIn;
using am::daemon::SavedUserToken;
using am::daemon::SignInHooks;
using am::daemon::SignInSync;
using am::daemon::UserToken;
using Action = am::daemon::PageAuthStep::PlaybackAction;
using Tokens = std::vector<std::string>;

// What the vault was asked to do. The mutex is for the UserToken's thread.
struct VaultCalls {
    std::mutex mutex;
    Tokens saved;
    int removes = 0;
    bool refuse_remove = false;
    bool refuse_save = false;
    Tokens order; // "save <token>" and "remove", as they happened
};

UserToken::Vault vault(AuthState found, const std::shared_ptr<VaultCalls>& calls) {
    return {.read =
                [found] {
                    return SavedUserToken{.state = found,
                                          .token = found == AuthState::SignedIn ? "user-token" : "",
                                          .problem = {},
                                          .refused = false};
                },
            .remove = [calls] -> std::expected<void, std::string> {
                std::lock_guard lock(calls->mutex);
                ++calls->removes;
                calls->order.emplace_back("remove");
                if (calls->refuse_remove) {
                    return std::unexpected("the keyring is locked");
                }
                return {};
            },
            .save = [calls](const std::string& token) -> std::expected<void, std::string> {
                std::lock_guard lock(calls->mutex);
                if (calls->refuse_save) {
                    return std::unexpected("the keyring is locked");
                }
                calls->saved.push_back(token);
                calls->order.push_back("save " + token);
                return {};
            }};
}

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

// Runs the reactor until `user_token` has no vault call left, or 5 s. How
// often it had something for the clients; nothing if it never finished.
std::optional<int> wait_until_idle(am::pal::Reactor& reactor, UserToken& user_token) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    int news = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!user_token.busy()) {
            return news;
        }
        if (!reactor.run_once(50ms)) {
            break;
        }
        if (user_token.take_finished()) {
            ++news;
        }
    }
    return std::nullopt;
}

// What the daemon would have done.
struct Page {
    bool there = true;
    bool takes_tokens = true;
    Tokens given; // every token handed to the page, "" for signed out
    int cancels = 0;
    int forgets = 0;
    std::vector<bool> saved; // what the sign-in page was told

    SignInHooks hooks() {
        return {.has_page = [this] { return there; },
                .set_page_token =
                    [this](std::string&& token) {
                        given.push_back(std::move(token));
                        return takes_tokens;
                    },
                .cancel_sign_in = [this] { ++cancels; },
                .sign_in_saved = [this](bool ok) { saved.push_back(ok); },
                .forget_waiting = [this] { ++forgets; }};
    }
};

struct Fixture {
    std::shared_ptr<VaultCalls> calls = std::make_shared<VaultCalls>();
    std::expected<am::pal::Reactor, std::error_code> reactor = am::pal::Reactor::create();
    Page page;
    std::unique_ptr<UserToken> user_token;
    std::unique_ptr<SignInSync> sign_in;

    // Starts with the vault still unread.
    explicit Fixture(AuthState found) {
        REQUIRE(reactor.has_value());
        user_token = std::make_unique<UserToken>(*reactor, vault(found, calls));
        sign_in = std::make_unique<SignInSync>(*user_token, page.hooks());
    }

    void read() {
        user_token->start_reading();
        REQUIRE(wait_for_finish(*reactor, *user_token));
    }

    void finish() { REQUIRE(wait_for_finish(*reactor, *user_token)); }

    // Signed out, the page told so, and a sign-in open.
    void open_sign_in() {
        read();
        CHECK(sign_in->sync() == Action::None);
        REQUIRE(user_token->begin_sign_in());
        CHECK(sign_in->sync() == Action::None);
    }
};

PageEvent answer(PageSignIn how, std::string token = {}, std::string text = {}) {
    PageEvent event;
    event.kind = am::daemon::PageEventKind::SignIn;
    event.sign_in = how;
    event.user_token = std::move(token);
    event.text = std::move(text);
    return event;
}

PageEvent renewal(std::string token) {
    PageEvent event;
    event.kind = am::daemon::PageEventKind::UserToken;
    event.user_token = std::move(token);
    return event;
}

} // namespace

TEST_CASE("the page hears nothing until the keyring has been read", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    CHECK(f.sign_in->sync() == Action::None);
    CHECK(f.page.given.empty());

    f.read();
    CHECK(f.sign_in->sync() == Action::SignedIn);
    CHECK(f.page.given == Tokens{"user-token"});
    CHECK(f.sign_in->sync() == Action::None); // up to date
    CHECK(f.page.given.size() == 1);
}

TEST_CASE("a page is told signed out at the start, without stopping anything", "[sign-in-sync]") {
    for (const AuthState found : {AuthState::SignedOut, AuthState::Unavailable}) {
        Fixture f(found);
        f.read();
        CHECK(f.sign_in->sync() == Action::None);
        CHECK(f.page.given == Tokens{""});
    }
}

TEST_CASE("with no browser nothing is handed over, and a new one is told", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    f.page.there = false;
    f.read();
    CHECK(f.sign_in->sync() == Action::None);
    CHECK(f.page.given.empty());

    f.page.there = true;
    f.sign_in->new_page();
    CHECK(f.page.given == Tokens{"user-token"});
    CHECK(f.sign_in->sync() == Action::None); // no song to load again

    f.sign_in->new_page(); // another new page is told again
    CHECK(f.page.given == Tokens{"user-token", "user-token"});
}

TEST_CASE("a page that couldn't be given the token isn't tried again", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    f.page.takes_tokens = false;
    f.read();
    CHECK(f.sign_in->sync() == Action::None);
    f.page.takes_tokens = true;
    CHECK(f.sign_in->sync() == Action::None);
    CHECK(f.page.given.size() == 1);
}

TEST_CASE("a sign-in is saved, then handed to the page", "[sign-in-sync]") {
    Fixture f(AuthState::SignedOut);
    f.open_sign_in();

    PageEvent event = answer(PageSignIn::SignedIn, "new-token");
    f.sign_in->answered(event);
    CHECK(event.user_token.empty());
    CHECK(f.page.forgets == 1);
    CHECK(f.sign_in->sync() == Action::None); // still being saved
    CHECK(f.page.given == Tokens{""});

    f.finish();
    CHECK(f.calls->saved == Tokens{"new-token"});
    CHECK(f.sign_in->sync() == Action::SignedIn);
    CHECK(f.page.given == Tokens{"", "new-token"});
}

TEST_CASE("a sign-in that is closed or fails leaves the page signed out", "[sign-in-sync]") {
    const std::pair<PageSignIn, AuthProblem> endings[] = {
        {PageSignIn::Cancelled, AuthProblem::SignInCancelled},
        {PageSignIn::Failed, AuthProblem::SignInFailed}};
    for (const auto& [how, problem] : endings) {
        Fixture f(AuthState::SignedOut);
        f.open_sign_in();
        CHECK(f.user_token->awaiting_sign_in());

        PageEvent event = answer(how, {}, "MusicKit said no");
        f.sign_in->answered(event);
        CHECK(f.user_token->state() == AuthState::SignedOut);
        CHECK(f.user_token->problem() == problem);
        CHECK_FALSE(f.user_token->awaiting_sign_in());
        CHECK(f.page.forgets == 1);
        CHECK(f.sign_in->sync() == Action::None);
        CHECK(f.page.given == Tokens{""});
    }
}

TEST_CASE("the sign-in page hears whether the keyring kept the token, once", "[sign-in-sync]") {
    for (const bool refuses : {false, true}) {
        CAPTURE(refuses);
        Fixture f(AuthState::SignedOut);
        f.calls->refuse_save = refuses;
        f.open_sign_in();
        PageEvent event = answer(PageSignIn::SignedIn, "new-token");
        f.sign_in->answered(event);
        (void)f.sign_in->sync();
        CHECK(f.page.saved.empty()); // not before the keyring has answered
        f.finish();
        (void)f.sign_in->sync();
        (void)f.sign_in->sync();
        CHECK(f.page.saved == std::vector<bool>{!refuses});
    }
}

TEST_CASE("signing out takes the token from the keyring and the page", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    f.read();
    CHECK(f.sign_in->sync() == Action::SignedIn);

    const auto signed_out = f.sign_in->sign_out();
    CHECK(signed_out.status == CommandStatus::Ok);
    CHECK_FALSE(signed_out.answer_now);
    CHECK(f.page.cancels == 0);
    CHECK(f.page.forgets == 0);

    f.finish();
    CHECK(f.sign_in->sync() == Action::SignedOut);
    CHECK(f.page.given == Tokens{"user-token", ""});
}

TEST_CASE("a sign-out the keyring refuses leaves the page signed in", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    f.calls->refuse_remove = true;
    f.read();
    CHECK(f.sign_in->sync() == Action::SignedIn);
    CHECK(f.sign_in->sign_out().status == CommandStatus::Ok);
    f.finish();
    CHECK(f.sign_in->sync() == Action::None);
    CHECK(f.page.given == Tokens{"user-token"});
}

TEST_CASE("a sign-out with nobody signed in, or nothing read yet", "[sign-in-sync]") {
    Fixture f(AuthState::SignedOut);
    auto answered = f.sign_in->sign_out(); // still Checking
    CHECK(answered.status == CommandStatus::Failed);
    CHECK_FALSE(answered.answer_now);

    f.read();
    answered = f.sign_in->sign_out();
    CHECK(answered.status == CommandStatus::Ok);
    CHECK(answered.answer_now);
    CHECK(f.page.cancels == 0);
    CHECK(f.calls->removes == 0);
}

TEST_CASE("a sign-out during a sign-in closes it, and late answers change nothing",
          "[sign-in-sync]") {
    Fixture f(AuthState::SignedOut);
    f.open_sign_in();

    const auto signed_out = f.sign_in->sign_out();
    CHECK(signed_out.status == CommandStatus::Ok);
    CHECK_FALSE(signed_out.answer_now);
    CHECK(f.page.cancels == 1);
    CHECK(f.page.forgets == 1);
    CHECK_FALSE(f.user_token->awaiting_sign_in()); // so a late failure isn't logged

    PageEvent late = answer(PageSignIn::SignedIn, "late-token");
    f.sign_in->answered(late);
    CHECK(late.user_token.empty());
    PageEvent failed = answer(PageSignIn::Failed, {}, "too late");
    f.sign_in->answered(failed);
    CHECK(f.page.forgets == 3); // a late answer still forgets whoever is waiting

    CHECK(f.user_token->state() == AuthState::SignedOut);
    CHECK(f.user_token->problem() == AuthProblem::None);
    CHECK(f.sign_in->sync() == Action::None);
    CHECK(f.page.given == Tokens{""}); // it never had the late token
    CHECK(f.calls->saved.empty());
    CHECK(f.page.saved == std::vector<bool>{false}); // the late token isn't kept
}

TEST_CASE("a sign-out while the token is being saved takes it out again", "[sign-in-sync]") {
    Fixture f(AuthState::SignedOut);
    f.open_sign_in();
    PageEvent event = answer(PageSignIn::SignedIn, "new-token");
    f.sign_in->answered(event);
    CHECK_FALSE(f.user_token->awaiting_sign_in());

    CHECK(f.sign_in->sign_out().status == CommandStatus::Ok);
    CHECK(f.page.cancels == 0); // the page stays up to hear how it went (#512)
    CHECK(f.sign_in->sync() == Action::None);
    CHECK(f.page.saved.empty());
    f.finish(); // the save, then the remove it starts

    CHECK(f.user_token->state() == AuthState::SignedOut);
    CHECK(f.calls->removes == 1);
    CHECK(f.sign_in->sync() == Action::None);
    CHECK(f.page.given == Tokens{""});
    CHECK(f.page.saved == std::vector<bool>{false});
}

TEST_CASE("a sign-out the keyring refuses after a save says it's signed in", "[sign-in-sync]") {
    Fixture f(AuthState::SignedOut);
    f.open_sign_in();
    PageEvent event = answer(PageSignIn::SignedIn, "new-token");
    f.sign_in->answered(event);
    {
        const std::lock_guard lock(f.calls->mutex);
        f.calls->refuse_remove = true;
    }
    CHECK(f.sign_in->sign_out().status == CommandStatus::Ok);
    f.finish();

    // The token is still in the keyring, and the page says what the app does.
    CHECK(f.user_token->state() == AuthState::SignedIn);
    (void)f.sign_in->sync();
    CHECK(f.page.saved == std::vector<bool>{true});
}

TEST_CASE("a renewed token goes into the keyring and to the host (#300)", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    f.read();
    CHECK(f.sign_in->sync() == Action::SignedIn);

    PageEvent event = renewal("renewed-token");
    f.sign_in->renewed(event);
    CHECK(event.user_token.empty());
    CHECK(f.user_token->token() == "renewed-token");
    CHECK(f.page.given == Tokens{"user-token", "renewed-token"});
    // Where sign-in stands didn't change: clients hear nothing, the song plays on.
    CHECK(wait_until_idle(*f.reactor, *f.user_token) == 0);
    CHECK(f.calls->saved == Tokens{"renewed-token"});
    CHECK(f.sign_in->sync() == Action::None);
    CHECK(f.page.given.size() == 2);
    f.sign_in->new_page(); // and a new page gets the new one
    CHECK(f.page.given.back() == "renewed-token");

    PageEvent same = renewal("renewed-token");
    f.sign_in->renewed(same);
    CHECK(same.user_token.empty());
    CHECK_FALSE(f.user_token->busy());
    CHECK(f.page.given.size() == 3);
}

TEST_CASE("a renewed token nobody is signed in for is dropped (#300)", "[sign-in-sync]") {
    for (const AuthState found : {AuthState::SignedOut, AuthState::Unavailable}) {
        Fixture f(found);
        f.read();
        CHECK(f.sign_in->sync() == Action::None);
        PageEvent event = renewal("renewed-token");
        f.sign_in->renewed(event);
        CHECK(event.user_token.empty());
        CHECK_FALSE(f.user_token->busy());
        CHECK(f.calls->saved.empty());
        CHECK(f.page.given == Tokens{""});
    }
}

TEST_CASE("a renewed token doesn't undo a sign-out (#300)", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    f.read();
    CHECK(f.sign_in->sync() == Action::SignedIn);

    SECTION("one that comes while signing out") {
        CHECK(f.sign_in->sign_out().status == CommandStatus::Ok);
        PageEvent late = renewal("renewed-token");
        f.sign_in->renewed(late);
        f.finish();
        CHECK(f.calls->order == Tokens{"remove"});
    }
    SECTION("a sign-out while it's being saved takes it out after") {
        PageEvent event = renewal("renewed-token");
        f.sign_in->renewed(event);
        const auto signed_out = f.sign_in->sign_out();
        CHECK(signed_out.status == CommandStatus::Ok);
        CHECK_FALSE(signed_out.answer_now);
        PageEvent late = renewal("renewed-again");
        f.sign_in->renewed(late);
        // Clients hear once: how the sign-out went.
        CHECK(wait_until_idle(*f.reactor, *f.user_token) == 1);
        CHECK(f.calls->order == Tokens{"save renewed-token", "remove"});
    }
    CHECK(f.user_token->state() == AuthState::SignedOut);
    CHECK(f.sign_in->sync() == Action::SignedOut);
    CHECK(f.page.given.back().empty());
}

TEST_CASE("renewals in quick succession save the newest (#300)", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    f.read();
    CHECK(f.sign_in->sync() == Action::SignedIn);
    PageEvent first = renewal("renewed-1");
    f.sign_in->renewed(first);
    PageEvent second = renewal("renewed-2");
    f.sign_in->renewed(second);
    REQUIRE(wait_until_idle(*f.reactor, *f.user_token));
    CHECK(f.calls->saved == Tokens{"renewed-1", "renewed-2"});
    CHECK(f.user_token->token() == "renewed-2");
}

TEST_CASE("a renewed token the keyring won't keep is still used (#300)", "[sign-in-sync]") {
    Fixture f(AuthState::SignedIn);
    f.read();
    CHECK(f.sign_in->sync() == Action::SignedIn);
    f.calls->refuse_save = true;
    PageEvent event = renewal("renewed-token");
    f.sign_in->renewed(event);
    CHECK(wait_until_idle(*f.reactor, *f.user_token) == 0);
    CHECK(f.user_token->state() == AuthState::SignedIn);
    CHECK(f.user_token->problem() == AuthProblem::None);
    CHECK(f.user_token->token() == "renewed-token");
}
