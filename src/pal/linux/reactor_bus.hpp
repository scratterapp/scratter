#pragma once

// A connection to the D-Bus session bus, over sd-bus, with its fd watched by the reactor, so every
// handler runs on the reactor thread.

#include "pal/linux/flag_bits.hpp"
#include "reactor.hpp"

#include <cstdio>
#include <expected>
#include <string>
#include <system_error>
#include <utility>

#include <poll.h>
#include <systemd/sd-bus.h>

namespace am::pal {

[[nodiscard]] inline std::error_code from_sd_bus(int result) noexcept {
    return {-result, std::system_category()};
}

struct ReactorBus {
    // `owner` and `without` go into the log line about a lost connection.
    ReactorBus(Reactor& r, const char* owner, const char* without)
        : reactor(r), owner_name(owner), goes_without(without) {}

    ~ReactorBus() { close(); }

    // The reactor holds `this`.
    ReactorBus(const ReactorBus&) = delete;
    ReactorBus& operator=(const ReactorBus&) = delete;

    // False without a session bus.
    [[nodiscard]] bool open() noexcept { return sd_bus_open_user(&bus) >= 0; }

    // Flags 0: fail if taken rather than queue. close() releases it.
    [[nodiscard]] int request_name(std::string name) {
        const int r = sd_bus_request_name(bus, name.c_str(), 0);
        if (r >= 0) {
            claimed = std::move(name);
        }
        return r;
    }

    // Once the setup is done.
    [[nodiscard]] std::expected<void, std::error_code> watch() {
        const int r = sd_bus_get_fd(bus);
        if (r < 0) {
            return std::unexpected(from_sd_bus(r));
        }
        fd = r;
        if (auto watched = reactor.watch(NativeHandle{fd}, {.readable = true},
                                         [this](const IoEvent&) { pump(); });
            !watched) {
            return std::unexpected(watched.error());
        }
        watching = true;

        // Setup calls may have read other messages; the fd won't signal those.
        pump();
        return {};
    }

    void pump() {
        if (bus == nullptr) {
            return;
        }
        for (;;) {
            const int r = sd_bus_process(bus, nullptr);
            if (r < 0) {
                std::fprintf(stderr, "%s: lost the D-Bus connection (%s), carrying on without %s\n",
                             owner_name, from_sd_bus(r).message().c_str(), goes_without);
                close();
                return;
            }
            if (r == 0) {
                break;
            }
        }
        update_interest();
    }

    // Ask for "writable" only while output is queued, or the reactor wakes constantly.
    void update_interest() {
        if (bus == nullptr) {
            return;
        }
        const int events = sd_bus_get_events(bus);
        const bool writable = events > 0 && has_any_flag(events, POLLOUT);
        if (writable != want_writable) {
            want_writable = writable;
            (void)reactor.modify(NativeHandle{fd}, {.readable = true, .writable = writable});
        }
    }

    // Releases the name first so the next open() can take it. Safe to call twice.
    void close() {
        if (bus == nullptr) {
            return;
        }
        if (watching) {
            (void)reactor.unwatch(NativeHandle{fd});
            watching = false;
        }
        if (!claimed.empty()) {
            (void)sd_bus_release_name(bus, claimed.c_str());
            claimed.clear();
        }
        bus = sd_bus_flush_close_unref(bus);
    }

    Reactor& reactor;
    const char* owner_name;
    const char* goes_without;

    sd_bus* bus = nullptr;
    int fd = -1;
    bool watching = false;
    bool want_writable = false;
    std::string claimed;
};

} // namespace am::pal
