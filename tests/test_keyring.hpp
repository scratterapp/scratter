#pragma once

// A keyring for tests, played with sd-bus on a PrivateBus (private_bus.hpp):
// the Secret Service API's org.freedesktop.secrets, on a thread of its own.
// It either answers every call with one D-Bus error, for the vault's error
// paths (test_secret_vault.cpp), or holds one secret in memory, so a test
// can hand the daemon a developer token or a sign-in without the real keyring
// (test_daemon.cpp). It answers whatever item is asked for with that secret,
// unless KeyringBehavior::only_name says which item holds it.
//
// Needs libsystemd's sd-bus, and dbus-daemon for the PrivateBus.

#include "private_bus.hpp"

#include <systemd/sd-bus.h>

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace am::test {

// How the simulated keyring answers when it isn't rejecting every call with
// one error.
struct KeyringBehavior {
    bool dismiss_create = false;
    std::optional<std::string> secret;
    std::string search_error;
    // How long a read of the secret takes, like a keyring waiting on its
    // unlock prompt.
    std::chrono::milliseconds secret_delay{0};
    // When set, only the item with this "name" attribute holds the secret
    // (pal::kDeveloperTokenSecret, say); a search for any other finds nothing.
    std::string only_name;
    // With only_name, the secret every other item holds (a sign-in's
    // Music-User-Token beside the developer token, say). Without it, a
    // search for another item finds nothing.
    std::optional<std::string> other_secret;
    // When set, deleting the item (a sign-out) fails with this D-Bus error,
    // like a keyring whose unlock prompt was dismissed; reads still work.
    std::string delete_error;
};

// Plays a keyring on `bus`, on its own thread. Either answers every call with
// the D-Bus error `error_name`, or speaks enough of the Secret Service API to
// store, look up and dismiss prompts according to `behavior`.
class TestKeyring {
  public:
    TestKeyring(const PrivateBus& bus, std::string error_name)
        : error_name_(std::move(error_name)) {
        start(bus);
    }

    TestKeyring(const PrivateBus& bus, KeyringBehavior behavior) : behavior_(std::move(behavior)) {
        start(bus);
    }

    ~TestKeyring() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
        sd_bus_flush_close_unref(bus_);
    }
    TestKeyring(const TestKeyring&) = delete;
    TestKeyring& operator=(const TestKeyring&) = delete;

    [[nodiscard]] bool running() const { return bus_ != nullptr; }

    // How many times a client has read the secret (GetSecrets).
    [[nodiscard]] int secret_reads() const { return secret_reads_.load(); }

    // How many times a client has asked to delete the item, refused or not.
    [[nodiscard]] int deletes() const { return deletes_.load(); }

  private:
    void start(const PrivateBus& bus) {
        if (sd_bus_new(&bus_) < 0 || sd_bus_set_address(bus_, bus.address().c_str()) < 0 ||
            sd_bus_set_bus_client(bus_, 1) < 0 || sd_bus_start(bus_) < 0 ||
            sd_bus_add_filter(bus_, nullptr, &TestKeyring::answer, this) < 0 ||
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
        auto* self = static_cast<TestKeyring*>(data);
        if (!sd_bus_message_is_method_call(m, nullptr, nullptr)) {
            return 0; // signals from the bus itself, such as NameAcquired
        }
        if (self->error_name_.empty()) {
            return self->simulate(m);
        }
        sd_bus_reply_method_errorf(m, self->error_name_.c_str(), "the test's broken keyring");
        return 1;
    }

    // The "name" attribute a SearchItems call asks for, or "".
    static std::string searched_name(sd_bus_message* m) {
        std::string name;
        if (sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{ss}") <= 0) {
            return name;
        }
        const char* key = nullptr;
        const char* value = nullptr;
        while (sd_bus_message_read(m, "{ss}", &key, &value) > 0) {
            if (std::string_view(key) == "name") {
                name = value;
            }
        }
        sd_bus_message_exit_container(m);
        return name;
    }

    // The first item a GetSecrets call asks for, or "".
    static std::string asked_item(sd_bus_message* m) {
        std::string item;
        if (sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "o") <= 0) {
            return item;
        }
        const char* path = nullptr;
        if (sd_bus_message_read(m, "o", &path) > 0 && path != nullptr) {
            item = path;
        }
        return item;
    }

    // Minimal Secret Service implementation in "plain" session mode: handles
    // OpenSession, CreateItem (either saving the secret or answering with a
    // prompt that gets dismissed), Prompt, SearchItems, GetSecrets and Delete.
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
            const bool other_item =
                !behavior_.only_name.empty() && searched_name(m) != behavior_.only_name;
            if (!other_item && !behavior_.search_error.empty()) {
                sd_bus_reply_method_errorf(m, behavior_.search_error.c_str(),
                                           "the test's broken keyring");
            } else if (!other_item && behavior_.secret.has_value()) {
                sd_bus_reply_method_return(m, "aoao", 1, kItem, 0);
            } else if (other_item && behavior_.other_secret.has_value()) {
                sd_bus_reply_method_return(m, "aoao", 1, kOtherItem, 0);
            } else {
                sd_bus_reply_method_return(m, "aoao", 0, 0);
            }
        } else if (member == "GetSecrets") {
            secret_reads_.fetch_add(1);
            std::this_thread::sleep_for(behavior_.secret_delay);
            const bool other_item = asked_item(m) == kOtherItem;
            const std::optional<std::string>& secret =
                other_item ? behavior_.other_secret : behavior_.secret;
            sd_bus_message* reply = nullptr;
            if (sd_bus_message_new_method_return(m, &reply) >= 0) {
                sd_bus_message_open_container(reply, SD_BUS_TYPE_ARRAY, "{o(oayays)}");
                if (secret.has_value()) {
                    sd_bus_message_open_container(reply, SD_BUS_TYPE_DICT_ENTRY, "o(oayays)");
                    sd_bus_message_append(reply, "o", other_item ? kOtherItem : kItem);
                    sd_bus_message_open_container(reply, SD_BUS_TYPE_STRUCT, "oayays");
                    sd_bus_message_append(reply, "o", kSession);
                    sd_bus_message_append_array(reply, 'y', nullptr, 0);
                    sd_bus_message_append_array(reply, 'y', secret->data(), secret->size());
                    sd_bus_message_append(reply, "s", "text/plain");
                    sd_bus_message_close_container(reply);
                    sd_bus_message_close_container(reply);
                }
                sd_bus_message_close_container(reply);
                sd_bus_send(bus_, reply, nullptr);
                sd_bus_message_unref(reply);
            }
        } else if (member == "Delete") {
            // Item.Delete: "/" for no prompt. After it, searches find nothing.
            deletes_.fetch_add(1);
            if (!behavior_.delete_error.empty()) {
                sd_bus_reply_method_errorf(m, behavior_.delete_error.c_str(),
                                           "the test's broken keyring");
            } else {
                behavior_.secret.reset();
                sd_bus_reply_method_return(m, "o", "/");
            }
        } else {
            sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.UnknownMethod",
                                       "not in the test's keyring");
        }
        return 1;
    }

    static constexpr const char* kSession = "/org/freedesktop/secrets/session/s1";
    static constexpr const char* kItem = "/org/freedesktop/secrets/collection/login/1";
    static constexpr const char* kOtherItem = "/org/freedesktop/secrets/collection/login/2";
    static constexpr const char* kPrompt = "/org/freedesktop/secrets/prompt/p1";

    std::string error_name_;
    KeyringBehavior behavior_;
    sd_bus* bus_ = nullptr;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> secret_reads_{0};
    std::atomic<int> deletes_{0};
};

} // namespace am::test
