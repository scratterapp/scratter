// Each test plays a broken keyring on a private bus. GLib keeps one session bus connection per
// process, so run by hand only the first test runs; ctest gives each its own process.

#include "credential_vault.hpp"
#include "client/catalog_search.hpp"
#include "client/user_library.hpp"
#include "daemon/token_reader.hpp"
#include "private_bus.hpp"
#include "test_keyring.hpp"
#include "made_up_token.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <expected>
#include <libsecret/secret.h>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if __has_feature(address_sanitizer)
#include <sanitizer/lsan_interface.h>
#endif

using am::common::PlaybackProblem;
using am::pal::CredentialVault;
using am::pal::kMusicUserTokenSecret;
using am::test::KeyringBehavior;
using am::test::PrivateBus;
using am::test::ScopedEnv;
using am::test::TempDir;
using am::test::TestKeyring;

namespace {

bool first_bus_test() {
    static bool used = false;
    if (used) {
        WARN("AM_TEST_SKIPPED: an earlier test already connected this process to a bus; "
             "run this one on its own (ctest does)");
        return false;
    }
    used = true;
    return true;
}

// GLib ends the process when a bus it still uses closes, so declare this after the PrivateBus.
struct ForgetSecretService {
    ForgetSecretService() = default;
    ~ForgetSecretService() { secret_service_disconnect(); }
    ForgetSecretService(const ForgetSecretService&) = delete;
    ForgetSecretService& operator=(const ForgetSecretService&) = delete;
};

// libsecret 0.21.4 leaks 24 bytes in a lookup whose prompt was dismissed. Not in lsan.supp, which
// would hide a secret load() forgets to free.
struct IgnoreLibsecretLeak {
#if __has_feature(address_sanitizer)
    __lsan::ScopedDisabler disabled;
#endif
};

bool bus_or_skip(const PrivateBus& bus) {
    if (!bus.running()) {
        WARN("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return false;
    }
    return true;
}

void check_every_call_fails_with(std::string_view test, const char* error_name,
                                 std::errc expected) {
    if (!first_bus_test()) {
        return;
    }
    const PrivateBus bus(test);
    if (!bus_or_skip(bus)) {
        return;
    }
    const TestKeyring keyring(bus, error_name);
    REQUIRE(keyring.running());
    const ForgetSecretService forget;

    auto vault = CredentialVault::open("am-vault-test");
    REQUIRE(vault.has_value()); // something owns the name, so open() succeeds

    auto stored = vault->store(kMusicUserTokenSecret, "token");
    REQUIRE_FALSE(stored.has_value());
    CHECK(stored.error() == expected);

    auto loaded = vault->load(kMusicUserTokenSecret);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error() == expected);

    auto removed = vault->remove(kMusicUserTokenSecret);
    REQUIRE_FALSE(removed.has_value());
    CHECK(removed.error() == expected);
}

} // namespace

TEST_CASE("an empty or cut-short service name is rejected", "[vault]") {
    using namespace std::string_view_literals;
    auto empty = CredentialVault::open("");
    REQUIRE_FALSE(empty.has_value());
    CHECK(empty.error() == std::errc::invalid_argument);

    auto cut_short = CredentialVault::open("am\0vault"sv);
    REQUIRE_FALSE(cut_short.has_value());
    CHECK(cut_short.error() == std::errc::invalid_argument);
}

TEST_CASE("there's no vault without a session bus", "[vault]") {
    if (!first_bus_test()) {
        return;
    }
    const TempDir dir("no-bus");
    const ScopedEnv env("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + (dir.path() / "none").string());

    auto vault = CredentialVault::open("am-vault-test");
    REQUIRE_FALSE(vault.has_value());
    CHECK(vault.error() == std::errc::function_not_supported);
}

TEST_CASE("there's no vault when nothing on the bus keeps secrets", "[vault]") {
    if (!first_bus_test()) {
        return;
    }
    const PrivateBus bus("no-keyring");
    if (!bus_or_skip(bus)) {
        return;
    }
    const ForgetSecretService forget;
    auto vault = CredentialVault::open("am-vault-test");
    REQUIRE_FALSE(vault.has_value());
    CHECK(vault.error() == std::errc::function_not_supported);
}

TEST_CASE("a locked keyring is permission denied", "[vault]") {
    check_every_call_fails_with("locked", "org.freedesktop.Secret.Error.IsLocked",
                                std::errc::permission_denied);
}

TEST_CASE("a keyring that went away is reported as no vault", "[vault]") {
    check_every_call_fails_with("gone", "org.freedesktop.DBus.Error.ServiceUnknown",
                                std::errc::function_not_supported);
}

TEST_CASE("a keyring that left the bus is reported as no vault", "[vault]") {
    check_every_call_fails_with("left", "org.freedesktop.DBus.Error.NameHasNoOwner",
                                std::errc::function_not_supported);
}

TEST_CASE("a cancelled call is reported as cancelled", "[vault]") {
    // GDBus turns a GError without a D-Bus name into one built from domain and code, and back
    // again. 19 is G_IO_ERROR_CANCELLED.
    static_assert(G_IO_ERROR_CANCELLED == 19);
    check_every_call_fails_with("cancelled",
                                "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code19",
                                std::errc::operation_canceled);
}

TEST_CASE("any other keyring error is an I/O error", "[vault]") {
    check_every_call_fails_with("other", "org.example.Broken", std::errc::io_error);
}

TEST_CASE("reading past a dismissed prompt is permission denied", "[vault]") {
    if (!first_bus_test()) {
        return;
    }
    const PrivateBus bus("dismissed-read");
    if (!bus_or_skip(bus)) {
        return;
    }
    KeyringBehavior behavior;
    behavior.locked = true;
    behavior.secret = "token";
    const TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    const ForgetSecretService forget;
    auto vault = CredentialVault::open("am-vault-test");
    REQUIRE(vault.has_value());
    const auto loaded = [&] {
        [[maybe_unused]] const IgnoreLibsecretLeak ignore;
        return vault->load(kMusicUserTokenSecret);
    }();
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error() == std::errc::permission_denied);
}

TEST_CASE("storing past a dismissed prompt is permission denied", "[vault]") {
    if (!first_bus_test()) {
        return;
    }
    const PrivateBus bus("dismissed");
    if (!bus_or_skip(bus)) {
        return;
    }
    KeyringBehavior behavior;
    behavior.dismiss_create = true;
    const TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    const ForgetSecretService forget;
    auto vault = CredentialVault::open("am-vault-test");
    REQUIRE(vault.has_value());
    auto stored = vault->store(kMusicUserTokenSecret, "token");
    REQUIRE_FALSE(stored.has_value());
    CHECK(stored.error() == std::errc::permission_denied);
}

TEST_CASE("overwriting past a dismissed prompt is permission denied", "[vault]") {
    if (!first_bus_test()) {
        return;
    }
    const PrivateBus bus("dismissed-overwrite");
    if (!bus_or_skip(bus)) {
        return;
    }
    KeyringBehavior behavior;
    behavior.dismiss_create = true;
    behavior.secret = "old-token";
    const TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    const ForgetSecretService forget;
    auto vault = CredentialVault::open("am-vault-test");
    REQUIRE(vault.has_value());

    auto stored = vault->store(kMusicUserTokenSecret, "new-token");
    REQUIRE_FALSE(stored.has_value());
    CHECK(stored.error() == std::errc::permission_denied);

    auto loaded = vault->load(kMusicUserTokenSecret);
    REQUIRE(loaded.has_value());
    CHECK(*loaded == "old-token");
}

TEST_CASE("a keyring error during store verification is propagated", "[vault]") {
    if (!first_bus_test()) {
        return;
    }
    const PrivateBus bus("verify-error");
    if (!bus_or_skip(bus)) {
        return;
    }
    KeyringBehavior behavior;
    behavior.search_error = "org.freedesktop.DBus.Error.ServiceUnknown";
    const TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    const ForgetSecretService forget;
    auto vault = CredentialVault::open("am-vault-test");
    REQUIRE(vault.has_value());

    auto stored = vault->store(kMusicUserTokenSecret, "token");
    REQUIRE_FALSE(stored.has_value());
    CHECK(stored.error() == std::errc::function_not_supported);
}

TEST_CASE("storing and replacing a secret succeeds", "[vault]") {
    if (!first_bus_test()) {
        return;
    }
    const PrivateBus bus("store-round-trip");
    if (!bus_or_skip(bus)) {
        return;
    }
    const TestKeyring keyring(bus, KeyringBehavior{});
    REQUIRE(keyring.running());
    const ForgetSecretService forget;
    auto vault = CredentialVault::open("am-vault-test");
    REQUIRE(vault.has_value());

    REQUIRE(vault->store(kMusicUserTokenSecret, "first-token").has_value());
    auto loaded = vault->load(kMusicUserTokenSecret);
    REQUIRE(loaded.has_value());
    CHECK(*loaded == "first-token");

    REQUIRE(vault->store(kMusicUserTokenSecret, "second-token").has_value());
    loaded = vault->load(kMusicUserTokenSecret);
    REQUIRE(loaded.has_value());
    CHECK(*loaded == "second-token");
}

namespace {

// What a song hears when it asks a keyring like that for the developer token.
std::optional<std::expected<std::string, am::daemon::MissingToken>>
developer_token_from(std::string_view test, KeyringBehavior behavior) {
    if (!first_bus_test()) {
        return std::nullopt;
    }
    const PrivateBus bus(test);
    if (!bus_or_skip(bus)) {
        return std::nullopt;
    }
    const TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    const ForgetSecretService forget;
    [[maybe_unused]] const IgnoreLibsecretLeak ignore;
    return am::daemon::read_saved_developer_token();
}

std::string token_until(std::chrono::days from_now) {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return am::test::made_up_token(now - std::chrono::days{30}, now + from_now, "TEAM456XYZ");
}

} // namespace

TEST_CASE("a song gets the saved developer token", "[vault][token-reader]") {
    KeyringBehavior behavior;
    behavior.secret = token_until(std::chrono::days{60});
    if (const auto token = developer_token_from("token", behavior)) {
        REQUIRE(token->has_value());
        CHECK(**token == *behavior.secret);
    }
}

TEST_CASE("a developer token about to run out still plays", "[vault][token-reader]") {
    KeyringBehavior behavior;
    behavior.secret = token_until(std::chrono::days{2});
    if (const auto token = developer_token_from("token-soon", behavior)) {
        CHECK(token->has_value());
    }
}

TEST_CASE("a dismissed prompt keeps the developer token's keyring shut", "[vault][token-reader]") {
    KeyringBehavior behavior;
    behavior.locked = true;
    behavior.secret = "token";
    if (const auto token = developer_token_from("token-locked", behavior)) {
        REQUIRE_FALSE(token->has_value());
        CHECK(token->error().problem == PlaybackProblem::KeyringLocked);
    }
}

TEST_CASE("a keyring with no developer token isn't shut", "[vault][token-reader]") {
    if (const auto token = developer_token_from("token-none", {})) {
        REQUIRE_FALSE(token->has_value());
        CHECK(token->error().problem == PlaybackProblem::NoToken);
        CHECK(token->error().why.contains("no developer token is saved"));
    }
}

TEST_CASE("something else in the developer token's place isn't used", "[vault][token-reader]") {
    KeyringBehavior behavior;
    behavior.secret = "not a token";
    if (const auto token = developer_token_from("token-broken", behavior)) {
        REQUIRE_FALSE(token->has_value());
        CHECK(token->error().problem == PlaybackProblem::NoToken);
        CHECK(token->error().why.contains("isn't one"));
    }
}

TEST_CASE("an expired developer token isn't used", "[vault][token-reader]") {
    KeyringBehavior behavior;
    behavior.secret = token_until(std::chrono::days{-1});
    if (const auto token = developer_token_from("token-expired", behavior)) {
        REQUIRE_FALSE(token->has_value());
        CHECK(token->error().problem == PlaybackProblem::NoToken);
        CHECK(token->error().why.contains("expired"));
    }
}

TEST_CASE("a broken keyring isn't a dismissed prompt", "[vault][token-reader]") {
    KeyringBehavior behavior;
    behavior.search_error = "org.example.Broken";
    if (const auto token = developer_token_from("token-error", behavior)) {
        REQUIRE_FALSE(token->has_value());
        CHECK(token->error().problem == PlaybackProblem::NoToken);
    }
}

TEST_CASE("without a keyring there's no developer token", "[vault][token-reader]") {
    if (!first_bus_test()) {
        return;
    }
    const TempDir dir("token-no-bus");
    const ScopedEnv env("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + (dir.path() / "none").string());
    const auto token = am::daemon::read_saved_developer_token();
    REQUIRE_FALSE(token.has_value());
    CHECK(token.error().problem == PlaybackProblem::NoKeyring);
}

namespace {

// What `read` gives with a keyring like that.
template <typename Read>
auto with_keyring(std::string_view test, KeyringBehavior behavior, Read read)
    -> std::optional<decltype(read())> {
    if (!first_bus_test()) {
        return std::nullopt;
    }
    const PrivateBus bus(test);
    if (!bus_or_skip(bus)) {
        return std::nullopt;
    }
    const TestKeyring keyring(bus, std::move(behavior));
    REQUIRE(keyring.running());
    const ForgetSecretService forget;
    [[maybe_unused]] const IgnoreLibsecretLeak ignore;
    return read();
}

// What Search and the library get from a keyring like that.
std::optional<std::expected<std::string, std::string>>
window_token_from(std::string_view test, KeyringBehavior behavior, am::client::TokenWait wait,
                  std::string saved_later = {}) {
    return with_keyring(test, std::move(behavior), [&] {
        auto vault = CredentialVault::open(am::pal::kVaultService);
        REQUIRE(vault.has_value());
        std::thread daemon;
        if (!saved_later.empty()) {
            daemon = std::thread([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds{100});
                CHECK(vault->store(am::pal::kDeveloperTokenSecret, saved_later).has_value());
            });
        }
        auto token = am::client::developer_token_from_vault(*vault, wait);
        if (daemon.joinable()) {
            daemon.join();
        }
        return token;
    });
}

am::client::TokenWait short_wait(bool downloads) {
    return {.downloads = downloads, .tries = 3, .pause = std::chrono::milliseconds{1}};
}

} // namespace

TEST_CASE("the window waits for a token still being downloaded", "[vault][window-token]") {
    const std::string token = token_until(std::chrono::days{7});
    const am::client::TokenWait wait{
        .downloads = true, .tries = 500, .pause = std::chrono::milliseconds{20}};
    if (const auto got = window_token_from("window-later", {}, wait, token)) {
        REQUIRE(got->has_value());
        CHECK(**got == token);
    }
}

TEST_CASE("the window gives up on a download in plain words", "[vault][window-token]") {
    if (const auto got = window_token_from("window-none", {}, short_wait(true))) {
        REQUIRE_FALSE(got->has_value());
        CHECK_FALSE(got->error().contains("token"));
    }
}

TEST_CASE("the window lets Apple judge a downloaded token's age", "[vault][window-token]") {
    KeyringBehavior behavior;
    behavior.secret = token_until(std::chrono::days{-1});
    if (const auto got = window_token_from("window-clock", behavior, short_wait(true))) {
        REQUIRE(got->has_value());
        CHECK(**got == *behavior.secret);
    }
}

TEST_CASE("the window doesn't ask again after a dismissed prompt", "[vault][window-token]") {
    KeyringBehavior behavior;
    behavior.locked = true;
    behavior.secret = "token";
    const am::client::TokenWait wait{
        .downloads = true, .tries = 3, .pause = std::chrono::milliseconds{20}};
    if (const auto got = window_token_from("window-locked", behavior, wait)) {
        REQUIRE_FALSE(got->has_value());
        CHECK(got->error().contains("keyring"));
    }
}

TEST_CASE("closing the window ends the wait for a download", "[vault][window-token]") {
    std::stop_source closing;
    closing.request_stop();
    const am::client::TokenWait wait{.downloads = true,
                                     .tries = 100,
                                     .pause = std::chrono::minutes{1},
                                     .stop = closing.get_token()};
    if (const auto got = window_token_from("window-closed", {}, wait)) {
        CHECK_FALSE(got->has_value());
    }
}

TEST_CASE("an old token gets fewer tries than none", "[vault][window-token]") {
    KeyringBehavior behavior;
    behavior.secret = token_until(std::chrono::days{-1});
    const am::client::TokenWait wait{.downloads = true,
                                     .tries = 1'000'000,
                                     .tries_with_old_one = 2,
                                     .pause = std::chrono::milliseconds{1}};
    if (const auto got = window_token_from("window-old", behavior, wait)) {
        REQUIRE(got->has_value());
        CHECK(**got == *behavior.secret);
    }
}

TEST_CASE("the library asks someone signed out to sign in first", "[vault][window-token]") {
    const auto got = with_keyring("library-signed-out", {},
                                  [] { return am::client::library_tokens_from_keyring(); });
    if (got) {
        REQUIRE_FALSE(got->has_value());
        CHECK(got->error().starts_with("Sign in"));
    }
}

TEST_CASE("the library names a dismissed prompt, not a missing sign-in", "[vault][window-token]") {
    KeyringBehavior behavior;
    behavior.locked = true;
    behavior.secret = "token";
    const auto got = with_keyring("library-locked", behavior,
                                  [] { return am::client::library_tokens_from_keyring(); });
    if (got) {
        REQUIRE_FALSE(got->has_value());
        CHECK(got->error().starts_with("Can't read the keyring"));
    }
}

TEST_CASE("the window tells a developer to save a token", "[vault][window-token]") {
    if (const auto got = window_token_from("window-by-hand", {}, short_wait(false))) {
        REQUIRE_FALSE(got->has_value());
        CHECK(got->error().contains("amapi token import"));
    }
}

TEST_CASE("the window tells a developer the token expired", "[vault][window-token]") {
    KeyringBehavior behavior;
    behavior.secret = token_until(std::chrono::days{-1});
    if (const auto got = window_token_from("window-expired", behavior, short_wait(false))) {
        REQUIRE_FALSE(got->has_value());
        CHECK(got->error().contains("expired on"));
    }
}

TEST_CASE("the window tells a developer the token is broken", "[vault][window-token]") {
    KeyringBehavior behavior;
    behavior.secret = "not a token";
    if (const auto got = window_token_from("window-broken", behavior, short_wait(false))) {
        REQUIRE_FALSE(got->has_value());
        CHECK(got->error().contains("broken"));
    }
}
