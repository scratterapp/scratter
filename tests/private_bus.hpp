#pragma once

// A private D-Bus session bus, with no services it can start, for one test. Needs dbus-daemon;
// running() is false without it.

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include <spawn.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace am::test {

namespace fs = std::filesystem;

class ScopedEnv {
  public:
    ScopedEnv(const char* name, const std::string& value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            old_ = old;
        }
        setenv(name, value.c_str(), 1);
    }
    ScopedEnv(const char* name, std::nullopt_t) : name_(name) {
        if (const char* old = std::getenv(name)) {
            old_ = old;
        }
        unsetenv(name);
    }
    ~ScopedEnv() {
        if (old_) {
            setenv(name_, old_->c_str(), 1);
        } else {
            unsetenv(name_);
        }
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

  private:
    const char* name_;
    std::optional<std::string> old_;
};

class TempDir {
  public:
    explicit TempDir(std::string_view test)
        : path_(fs::temp_directory_path() /
                ("am_bus." + std::string(test) + "." + std::to_string(getpid()))) {
        std::error_code error;
        fs::remove_all(path_, error);
        fs::create_directories(path_, error);
    }
    ~TempDir() {
        std::error_code error;
        fs::remove_all(path_, error);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const fs::path& path() const { return path_; }

  private:
    fs::path path_;
};

class PrivateBus {
  public:
    explicit PrivateBus(std::string_view test) : dir_(test) {
        const fs::path socket = dir_.path() / "bus";
        address_ = "unix:path=" + socket.string();
        const fs::path config = dir_.path() / "bus.conf";
        {
            std::ofstream out(config);
            out << "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration "
                   "1.0//EN\" \"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n"
                   "<busconfig>\n"
                   "  <type>session</type>\n"
                   "  <listen>"
                << address_
                << "</listen>\n"
                   "  <auth>EXTERNAL</auth>\n"
                   "  <policy context=\"default\">\n"
                   "    <allow send_destination=\"*\" eavesdrop=\"true\"/>\n"
                   "    <allow eavesdrop=\"true\"/>\n"
                   "    <allow own=\"*\"/>\n"
                   "  </policy>\n"
                   "</busconfig>\n";
        }

        const std::string config_arg = "--config-file=" + config.string();
        char program[] = "dbus-daemon";
        char nofork[] = "--nofork";
        char* argv[] = {program, const_cast<char*>(config_arg.c_str()), nofork, nullptr};
        if (posix_spawnp(&pid_, program, nullptr, nullptr, argv, environ) != 0) {
            pid_ = -1;
            return;
        }
        // Wait until it accepts a connection: the socket file appears a moment before listen().
        bool ready = false;
        for (int i = 0; i < 500 && !ready; ++i) {
            ready = accepts_connections(socket);
            if (!ready) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (!ready) {
            stop_daemon();
            return;
        }
        env_.emplace("DBUS_SESSION_BUS_ADDRESS", address_);
    }

    ~PrivateBus() { stop(); }
    PrivateBus(const PrivateBus&) = delete;
    PrivateBus& operator=(const PrivateBus&) = delete;

    [[nodiscard]] bool running() const { return pid_ > 0; }
    [[nodiscard]] const std::string& address() const { return address_; }

    void stop() {
        env_.reset();
        stop_daemon();
    }

  private:
    [[nodiscard]] static bool accepts_connections(const fs::path& socket) {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const std::string path = socket.string();
        if (path.size() >= sizeof(address.sun_path)) {
            return false;
        }
        path.copy(address.sun_path, path.size());
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return false;
        }
        const bool connected =
            ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
        ::close(fd);
        return connected;
    }

    void stop_daemon() {
        if (pid_ > 0) {
            kill(pid_, SIGTERM);
            int status = 0;
            waitpid(pid_, &status, 0);
            pid_ = -1;
        }
    }

    TempDir dir_;
    std::string address_;
    pid_t pid_ = -1;
    std::optional<ScopedEnv> env_;
};

} // namespace am::test
