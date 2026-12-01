// Tests for what the Linux keyring vault (src/pal/linux/secret_vault.cpp) does
// when there's no keyring, or the keyring answers with an error.
//
// test_credential_vault.cpp checks the vault against a real keyring, but a real
// keyring can't safely be made to fail: locking the login keyring from a test
// would lock it for the person at the desktop too. So each test here starts its
// own private D-Bus bus (a dbus-daemon that can't start any services), points
// this process at it, and plays a broken keyring on it with sd-bus: every call
// gets the same error back.
//
// GLib connects to the session bus once and keeps that connection for the life
// of the process, so only the first of these tests in a process gets the bus it
// asked for. ctest runs each test case in a process of its own, which is how
// they're meant to run. Running the program by hand, the second and later ones
// print AM_TEST_SKIPPED and pass; give it one test's name to run that one.
//
// They also need dbus-daemon (the `dbus` package). Without it they skip the
// same way.

#include "credential_vault.hpp"
#include "private_bus.hpp"
#include "test_keyring.hpp"

#include <catch2/catch_test_macros.hpp>

#include <libsecret/secret.h>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

using am::pal::CredentialVault;
using am::pal::kMusicUserTokenSecret;
using am::test::KeyringBehavior;
using am::test::PrivateBus;
using am::test::ScopedEnv;
using am::test::TempDir;
using am::test::TestKeyring;

namespace {

// False, after saying so, if an earlier test in this process already picked
// the session bus (see the top of the file).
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

// Drops libsecret's hold on the bus at the end of a test, before the bus goes
// away: GLib ends the process when the session bus closes a connection it
// still uses. Declare it after the PrivateBus, so it runs first.
struct ForgetSecretService {
    ForgetSecretService() = default;
    ~ForgetSecretService() { secret_service_disconnect(); }
    ForgetSecretService(const ForgetSecretService&) = delete;
    ForgetSecretService& operator=(const ForgetSecretService&) = delete;
};

// Whether the private bus started, or says why this test can't run here.
bool bus_or_skip(const PrivateBus& bus) {
    if (!bus.running()) {
        WARN("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return false;
    }
    return true;
}

// Opens a vault against a keyring that answers every call with `error_name`,
// and checks that store, load and remove all report `expected`.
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
    REQUIRE(vault.has_value()); // something owns the name, so open() is happy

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
    // GDBus sends a GError with no D-Bus name of its own under a name built
    // from its domain and code, and turns that name back into the same GError
    // on arrival. Code 19 is G_IO_ERROR_CANCELLED.
    static_assert(G_IO_ERROR_CANCELLED == 19);
    check_every_call_fails_with("cancelled",
                                "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code19",
                                std::errc::operation_canceled);
}

TEST_CASE("any other keyring error is an I/O error", "[vault]") {
    check_every_call_fails_with("other", "org.example.Broken", std::errc::io_error);
}

TEST_CASE("storing past a dismissed prompt is permission denied", "[vault]") {
    // When the keyring needs the user's OK (to unlock, or to create the login
    // keyring) and they close the prompt, libsecret 0.21.4 still reports
    // success though nothing was saved (#111). The vault must detect that and
    // report permission_denied.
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
    // If an earlier secret is already saved, a dismissed prompt leaves the old
    // value in place. Reading it back must see that the new secret didn't land
    // rather than treating any non-empty read-back as success.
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
