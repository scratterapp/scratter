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

#include <catch2/catch_test_macros.hpp>

#include <libsecret/secret.h>
#include <systemd/sd-bus.h>

#include <atomic>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

using am::pal::CredentialVault;
using am::pal::kMusicUserTokenSecret;
using am::test::PrivateBus;
using am::test::ScopedEnv;
using am::test::TempDir;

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

// How the simulated keyring answers when it isn't rejecting every call with
// one error.
struct KeyringBehavior {
    bool dismiss_create = false;
    std::optional<std::string> secret;
    std::string search_error;
};

// Plays a keyring on `bus`, on its own thread. Either answers every call with
// the D-Bus error `error_name`, or speaks enough of the Secret Service API to
// store, look up and dismiss prompts according to `behavior`.
class BrokenKeyring {
  public:
    BrokenKeyring(const PrivateBus& bus, std::string error_name)
        : error_name_(std::move(error_name)) {
        start(bus);
    }

    BrokenKeyring(const PrivateBus& bus, KeyringBehavior behavior)
        : behavior_(std::move(behavior)) {
        start(bus);
    }

    ~BrokenKeyring() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
        sd_bus_flush_close_unref(bus_);
    }
    BrokenKeyring(const BrokenKeyring&) = delete;
    BrokenKeyring& operator=(const BrokenKeyring&) = delete;

    [[nodiscard]] bool running() const { return bus_ != nullptr; }

  private:
    void start(const PrivateBus& bus) {
        if (sd_bus_new(&bus_) < 0 || sd_bus_set_address(bus_, bus.address().c_str()) < 0 ||
            sd_bus_set_bus_client(bus_, 1) < 0 || sd_bus_start(bus_) < 0 ||
            sd_bus_add_filter(bus_, nullptr, &BrokenKeyring::answer, this) < 0 ||
            sd_bus_request_name(bus_, "org.freedesktop.secrets", 0) < 0) {
            bus_ = sd_bus_flush_close_unref(bus_);
            return;
        }
        thread_ = std::thread([this] {
            while (!stop_.load()) {
                if (sd_bus_process(bus_, nullptr) > 0) {
                    continue;
                }
                sd_bus_wait(bus_, 50'000); // microseconds, so stop_ is seen soon
            }
        });
    }

    static int answer(sd_bus_message* m, void* data, sd_bus_error* /*error*/) {
        auto* self = static_cast<BrokenKeyring*>(data);
        if (!sd_bus_message_is_method_call(m, nullptr, nullptr)) {
            return 0; // signals from the bus itself, such as NameAcquired
        }
        if (self->error_name_.empty()) {
            return self->simulate(m);
        }
        sd_bus_reply_method_errorf(m, self->error_name_.c_str(), "the test's broken keyring");
        return 1;
    }

    // Minimal Secret Service implementation in "plain" session mode: handles
    // OpenSession, CreateItem (either saving the secret or answering with a
    // prompt that gets dismissed), Prompt, SearchItems and GetSecrets.
    int simulate(sd_bus_message* m) {
        const std::string_view member = sd_bus_message_get_member(m);
        if (member == "OpenSession") {
            // Only accept "plain" so the secret travels as-is on the test bus;
            // libsecret tries DH first and falls back to "plain" on NotSupported.
            const char* algorithm = nullptr;
            if (sd_bus_message_read(m, "s", &algorithm) >= 0 && algorithm != nullptr &&
                std::string_view(algorithm) != "plain") {
                sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.NotSupported",
                                           "plain session only in the test's keyring");
            } else {
                sd_bus_reply_method_return(m, "vo", "s", "", kSession);
            }
        } else if (member == "CreateItem") {
            if (behavior_.dismiss_create) {
                sd_bus_reply_method_return(m, "oo", "/", kPrompt);
            } else {
                const void* bytes = nullptr;
                size_t length = 0;
                if (sd_bus_message_skip(m, "a{sv}") >= 0 &&
                    sd_bus_message_enter_container(m, SD_BUS_TYPE_STRUCT, "oayays") > 0 &&
                    sd_bus_message_skip(m, "oay") >= 0 &&
                    sd_bus_message_read_array(m, 'y', &bytes, &length) >= 0 && bytes != nullptr) {
                    behavior_.secret.emplace(static_cast<const char*>(bytes), length);
                }
                sd_bus_reply_method_return(m, "oo", kItem, "/");
            }
        } else if (member == "Prompt") {
            sd_bus_reply_method_return(m, "");
            sd_bus_emit_signal(bus_, kPrompt, "org.freedesktop.Secret.Prompt", "Completed", "bv", 1,
                               "o", "/");
        } else if (member == "SearchItems") {
            if (!behavior_.search_error.empty()) {
                sd_bus_reply_method_errorf(m, behavior_.search_error.c_str(),
                                           "the test's broken keyring");
            } else if (behavior_.secret.has_value()) {
                sd_bus_reply_method_return(m, "aoao", 1, kItem, 0);
            } else {
                sd_bus_reply_method_return(m, "aoao", 0, 0);
            }
        } else if (member == "GetSecrets") {
            sd_bus_message* reply = nullptr;
            if (sd_bus_message_new_method_return(m, &reply) >= 0) {
                sd_bus_message_open_container(reply, SD_BUS_TYPE_ARRAY, "{o(oayays)}");
                if (behavior_.secret.has_value()) {
                    sd_bus_message_open_container(reply, SD_BUS_TYPE_DICT_ENTRY, "o(oayays)");
                    sd_bus_message_append(reply, "o", kItem);
                    sd_bus_message_open_container(reply, SD_BUS_TYPE_STRUCT, "oayays");
                    sd_bus_message_append(reply, "o", kSession);
                    sd_bus_message_append_array(reply, 'y', nullptr, 0);
                    sd_bus_message_append_array(reply, 'y', behavior_.secret->data(),
                                                behavior_.secret->size());
                    sd_bus_message_append(reply, "s", "text/plain");
                    sd_bus_message_close_container(reply);
                    sd_bus_message_close_container(reply);
                }
                sd_bus_message_close_container(reply);
                sd_bus_send(bus_, reply, nullptr);
                sd_bus_message_unref(reply);
            }
        } else {
            sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.UnknownMethod",
                                       "not in the test's keyring");
        }
        return 1;
    }

    static constexpr const char* kSession = "/org/freedesktop/secrets/session/s1";
    static constexpr const char* kItem = "/org/freedesktop/secrets/collection/login/1";
    static constexpr const char* kPrompt = "/org/freedesktop/secrets/prompt/p1";

    std::string error_name_;
    KeyringBehavior behavior_;
    sd_bus* bus_ = nullptr;
    std::thread thread_;
    std::atomic<bool> stop_{false};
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
    const BrokenKeyring keyring(bus, error_name);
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
    const BrokenKeyring keyring(bus, std::move(behavior));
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
    const BrokenKeyring keyring(bus, std::move(behavior));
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
    const BrokenKeyring keyring(bus, std::move(behavior));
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
    const BrokenKeyring keyring(bus, KeyringBehavior{});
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
