#pragma once

// Stands in for the desktop's tray on a private bus: it owns org.kde.StatusNotifierWatcher and
// records who registers. It answers on a thread of its own, so a test may block meanwhile. A
// refusing one turns every registration down.

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <systemd/sd-bus.h>

namespace am::test {

class StatusNotifierWatcher {
  public:
    explicit StatusNotifierWatcher(bool refuses = false) : refuses_(refuses) {
        static const sd_bus_vtable vtable[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_METHOD("RegisterStatusNotifierItem", "s", "", on_register, 0),
            SD_BUS_VTABLE_END,
        };
        constexpr const char* name = "org.kde.StatusNotifierWatcher";
        if (sd_bus_open_user(&bus_) < 0) {
            return;
        }
        if (sd_bus_add_object_vtable(bus_, nullptr, "/StatusNotifierWatcher", name, vtable, this) <
                0 ||
            sd_bus_request_name(bus_, name, 0) < 0) {
            return;
        }
        thread_ = std::thread([this] { serve(); });
    }

    // Gives the name up and waits for the bus to say so, so that the next one can take it.
    ~StatusNotifierWatcher() {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
            (void)sd_bus_release_name(bus_, "org.kde.StatusNotifierWatcher");
        }
        sd_bus_flush_close_unref(bus_);
    }
    StatusNotifierWatcher(const StatusNotifierWatcher&) = delete;
    StatusNotifierWatcher& operator=(const StatusNotifierWatcher&) = delete;

    [[nodiscard]] bool running() const { return thread_.joinable(); }

    // The names registered so far.
    [[nodiscard]] std::vector<std::string> registered() {
        const std::lock_guard guard(mutex_);
        return registered_;
    }

  private:
    static int on_register(sd_bus_message* call, void* userdata, sd_bus_error*) {
        const char* service = nullptr;
        if (const int r = sd_bus_message_read(call, "s", &service); r < 0) {
            return r;
        }
        auto& self = *static_cast<StatusNotifierWatcher*>(userdata);
        const int r = self.refuses_
                          ? sd_bus_reply_method_errorf(call, SD_BUS_ERROR_ACCESS_DENIED, "refused")
                          : sd_bus_reply_method_return(call, nullptr);
        // Recorded only once the icon answers a call sent after our reply. It reads what we send
        // in order, so a name in the record means it has read our answer.
        char* id = nullptr;
        if (sd_bus_get_property_string(self.bus_, service, "/StatusNotifierItem",
                                       "org.kde.StatusNotifierItem", "Id", nullptr, &id) >= 0) {
            free(id);
            const std::lock_guard guard(self.mutex_);
            self.registered_.emplace_back(service);
        }
        return r;
    }

    void serve() {
        while (!stop_) {
            const int r = sd_bus_process(bus_, nullptr);
            if (r < 0) {
                return;
            }
            if (r == 0) {
                (void)sd_bus_wait(bus_, 10'000);
            }
        }
    }

    const bool refuses_;
    sd_bus* bus_ = nullptr;
    std::mutex mutex_;
    std::vector<std::string> registered_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

} // namespace am::test
