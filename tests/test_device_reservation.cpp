// Tests for src/pal/linux/device_reservation.hpp: borrowing a sound card over
// the org.freedesktop.ReserveDevice1 protocol. Each test runs its own private
// session bus, and plays the card's current owner (WirePlumber, on a desktop)
// on a second connection.

#include "common/app_name.hpp"
#include "pal/linux/device_reservation.hpp"
#include "private_bus.hpp"

#include <catch2/catch_test_macros.hpp>
#include <systemd/sd-bus.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <expected>
#include <optional>
#include <system_error>
#include <string>
#include <thread>

using am::pal::linux_audio::DeviceReservation;
using am::pal::linux_audio::hw_card_id;
using am::pal::linux_audio::reservation_name;

namespace {

struct BusUnref {
    void operator()(sd_bus* bus) const noexcept { sd_bus_flush_close_unref(bus); }
};
using Bus = std::unique_ptr<sd_bus, BusUnref>;

[[nodiscard]] Bus open_bus() {
    sd_bus* raw = nullptr;
    if (sd_bus_open_user(&raw) < 0) {
        return nullptr;
    }
    return Bus(raw);
}

// Whether anyone owns `name` on the session bus, asked from a connection of
// its own.
[[nodiscard]] bool name_has_owner(const std::string& name) {
    const Bus bus = open_bus();
    REQUIRE(bus);
    sd_bus_error error{};
    sd_bus_message* reply = nullptr;
    const int r = sd_bus_call_method(bus.get(), "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                     "org.freedesktop.DBus", "NameHasOwner", &error, &reply, "s",
                                     name.c_str());
    sd_bus_error_free(&error);
    REQUIRE(r >= 0);
    int has_owner = 0;
    REQUIRE(sd_bus_message_read(reply, "b", &has_owner) >= 0);
    sd_bus_message_unref(reply);
    return has_owner != 0;
}

// Plays the card's owner: holds the reservation name and answers
// RequestRelease with `agree`, on a thread of its own.
class FakeOwner {
  public:
    FakeOwner(int card, bool agree) : agree_(agree) {
        bus_ = open_bus();
        REQUIRE(bus_);
        const std::string path = "/org/freedesktop/ReserveDevice1/Audio" + std::to_string(card);
        REQUIRE(sd_bus_add_object_vtable(bus_.get(), nullptr, path.c_str(),
                                         "org.freedesktop.ReserveDevice1", kVtable, this) >= 0);
        REQUIRE(sd_bus_request_name(bus_.get(), reservation_name(card).c_str(),
                                    SD_BUS_NAME_ALLOW_REPLACEMENT) >= 0);
        thread_ = std::thread([this] {
            while (!quit_.load()) {
                if (sd_bus_process(bus_.get(), nullptr) > 0) {
                    continue;
                }
                (void)sd_bus_wait(bus_.get(), 20'000);
            }
        });
    }
    ~FakeOwner() {
        quit_.store(true);
        thread_.join();
    }
    FakeOwner(const FakeOwner&) = delete;
    FakeOwner& operator=(const FakeOwner&) = delete;

    [[nodiscard]] int asked() const { return asked_.load(); }

  private:
    static int request_release(sd_bus_message* call, void* self, sd_bus_error* /*error*/) {
        auto* owner = static_cast<FakeOwner*>(self);
        std::int32_t priority = 0;
        if (const int r = sd_bus_message_read(call, "i", &priority); r < 0) {
            return r;
        }
        owner->asked_.fetch_add(1);
        return sd_bus_reply_method_return(call, "b", owner->agree_ ? 1 : 0);
    }

    static constexpr sd_bus_vtable kVtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("RequestRelease", "i", "b", request_release, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_VTABLE_END,
    };

    bool agree_;
    Bus bus_;
    std::atomic<bool> quit_{false};
    std::atomic<int> asked_{0};
    std::thread thread_;
};

} // namespace

TEST_CASE("hw_card_id finds the card in a direct hardware device name", "[audio][reservation]") {
    CHECK(hw_card_id("hw:0,1") == "0");
    CHECK(hw_card_id("hw:1") == "1");
    CHECK(hw_card_id("hw:CARD=PCH,DEV=0") == "PCH");
    CHECK(hw_card_id("hw:PCH,0") == "PCH");
    CHECK_FALSE(hw_card_id("default").has_value());
    CHECK_FALSE(hw_card_id("null").has_value());
    CHECK_FALSE(hw_card_id("plughw:0,0").has_value());
    CHECK_FALSE(hw_card_id("hw:").has_value());
    CHECK(reservation_name(0) == "org.freedesktop.ReserveDevice1.Audio0");
}

TEST_CASE("a free card is reserved until the reservation goes", "[audio][reservation]") {
    const am::test::PrivateBus bus("reserve-free");
    REQUIRE(bus.running());
    {
        const std::expected<DeviceReservation, std::error_code> reservation =
            DeviceReservation::acquire(3);
        REQUIRE(reservation.has_value());
        CHECK(name_has_owner(reservation_name(3)));
    }
    CHECK_FALSE(name_has_owner(reservation_name(3)));
}

TEST_CASE("a card's owner is asked to let go, and gets it back afterwards",
          "[audio][reservation]") {
    const am::test::PrivateBus bus("reserve-agree");
    REQUIRE(bus.running());
    const FakeOwner owner(0, /*agree=*/true);
    {
        const std::expected<DeviceReservation, std::error_code> reservation =
            DeviceReservation::acquire(0);
        REQUIRE(reservation.has_value());
        CHECK(owner.asked() == 1);
    }
    // Once we let go, the name is free for the owner to take back.
    CHECK_FALSE(name_has_owner(reservation_name(0)));
}

TEST_CASE("while we hold a card, we answer RequestRelease at once with no",
          "[audio][reservation]") {
    // WirePlumber asks this straight after handing the card over, and
    // ignores the card coming free until it has an answer. Without a prompt
    // answer it missed our quitting and never reopened the card.
    const am::test::PrivateBus bus("reserve-answer");
    REQUIRE(bus.running());
    const std::expected<DeviceReservation, std::error_code> reservation =
        DeviceReservation::acquire(2);
    REQUIRE(reservation.has_value());

    const Bus asker = open_bus();
    REQUIRE(asker);
    REQUIRE(sd_bus_set_method_call_timeout(asker.get(), 1'000'000) >= 0);
    sd_bus_error error{};
    sd_bus_message* reply = nullptr;
    const int r = sd_bus_call_method(
        asker.get(), reservation_name(2).c_str(), "/org/freedesktop/ReserveDevice1/Audio2",
        "org.freedesktop.ReserveDevice1", "RequestRelease", &error, &reply, "i", std::int32_t{-20});
    sd_bus_error_free(&error);
    REQUIRE(r >= 0);
    int released = 1;
    REQUIRE(sd_bus_message_read(reply, "b", &released) >= 0);
    sd_bus_message_unref(reply);
    CHECK(released == 0);
    CHECK(name_has_owner(reservation_name(2)));

    char* app = nullptr;
    REQUIRE(sd_bus_get_property_string(
                asker.get(), reservation_name(2).c_str(), "/org/freedesktop/ReserveDevice1/Audio2",
                "org.freedesktop.ReserveDevice1", "ApplicationName", &error, &app) >= 0);
    sd_bus_error_free(&error);
    CHECK(std::string(app) == std::string(am::common::kAppName));
    free(app); // NOLINT(cppcoreguidelines-no-malloc) -- sd-bus allocates it with malloc.
}

TEST_CASE("an owner that says no keeps the card, and we report it busy", "[audio][reservation]") {
    const am::test::PrivateBus bus("reserve-refuse");
    REQUIRE(bus.running());
    const FakeOwner owner(1, /*agree=*/false);
    const auto refused = DeviceReservation::acquire(1);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == std::errc::device_or_resource_busy);
    CHECK(owner.asked() == 1);
    CHECK(name_has_owner(reservation_name(1)));
}

TEST_CASE("without a session bus there's nothing to reserve", "[audio][reservation]") {
    const am::test::ScopedEnv no_bus("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/bus");
    const auto unreserved = DeviceReservation::acquire(0);
    REQUIRE_FALSE(unreserved.has_value());
    CHECK(unreserved.error() == std::errc::not_connected);
}
