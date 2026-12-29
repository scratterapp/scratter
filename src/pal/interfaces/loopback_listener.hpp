#pragma once

// Loopback TCP server for the sign-in page in a daemon without CEF (#289). It doesn't check who a
// client is: use loopback_peer_is_this_user() before reading a byte.
// stop() may be called from any thread and ends every wait; everything else belongs to one thread.

#include "loopback_peer.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <system_error>

namespace am::pal {

// If the client sent bytes nobody read, the OS may drop the connection along with the answer.
class LoopbackConnection {
  public:
    ~LoopbackConnection();
    LoopbackConnection(LoopbackConnection&&) noexcept;
    LoopbackConnection& operator=(LoopbackConnection&&) noexcept;
    LoopbackConnection(const LoopbackConnection&) = delete;
    LoopbackConnection& operator=(const LoopbackConnection&) = delete;

    [[nodiscard]] std::uint16_t peer_port() const noexcept;
    [[nodiscard]] LoopbackFamily peer_family() const noexcept;

    // Returns 0 when the client has closed its side.
    [[nodiscard]] std::expected<std::size_t, std::error_code>
    read(std::span<char> buffer, std::chrono::steady_clock::time_point deadline);

    [[nodiscard]] std::expected<void, std::error_code>
    write(std::string_view bytes, std::chrono::steady_clock::time_point deadline);

  private:
    struct Impl;
    explicit LoopbackConnection(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;

    friend class LoopbackListener;
};

class LoopbackListener {
  public:
    // Listens on 127.0.0.1 and, where the PC has it, on ::1 with the same port (#162). Each has a
    // socket of its own that no other program can share, never one on [::] for both. If another
    // program has the port on ::1, it picks another port, and fails if it can't find one.
    [[nodiscard]] static std::expected<LoopbackListener, std::error_code> open();

    ~LoopbackListener();
    LoopbackListener(LoopbackListener&&) noexcept;
    LoopbackListener& operator=(LoopbackListener&&) noexcept;
    LoopbackListener(const LoopbackListener&) = delete;
    LoopbackListener& operator=(const LoopbackListener&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept;

    // Whether it has ::1 too. If not, never send a browser to a *.localhost name: it may try ::1
    // first, where another user's program could answer. False until the platform's half of #162 is
    // written.
    [[nodiscard]] bool has_ipv6() const noexcept;

    // Any address but 127.0.0.1 or ::1 is closed unread: a program connecting from 127.0.0.2 with a
    // browser's port would pass loopback_peer_is_this_user().
    // The connection may not outlive the listener.
    [[nodiscard]] std::expected<LoopbackConnection, std::error_code>
    accept(std::chrono::steady_clock::time_point deadline);

    void stop() noexcept;

  private:
    struct Impl;
    explicit LoopbackListener(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
