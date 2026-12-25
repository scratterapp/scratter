#pragma once

// Control IPC between am-ui and scratterd (spec 3.2.1). Each send() arrives as exactly one
// receive(). Nothing blocks: on WouldBlock wait for the callback, and drain receive() until
// WouldBlock. Messages sent before a hang-up still come out before PeerClosed.
// Everything runs on the reactor's thread. A channel or listener may be destroyed from inside its
// own callback, so implementations must hold callbacks by shared_ptr (or move them out) and not
// touch Impl after they return.
// Only the same user may connect, and the UI only talks to a daemon of the same user. On Windows
// the connect() check, not the DACL, is what stops another user posing as the daemon.

#include "common/app_name.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>

namespace am::pal {

class Reactor;

inline constexpr std::string_view kDaemonEndpoint = am::common::kDaemonName;

enum class IoStatus : std::uint8_t {
    Done,
    WouldBlock,
    PeerClosed,
};

struct ReceiveResult {
    IoStatus status;
    std::size_t bytes;
};

// Destroy before the reactor.
class IpcChannel {
  public:
    using Callback = std::move_only_function<void()>;

    // Doesn't wait. Errors on both platforms: no daemon: connection_refused or
    // no_such_file_or_directory; busy: resource_unavailable_try_again; another user's daemon:
    // permission_denied.
    [[nodiscard]] static std::expected<IpcChannel, std::error_code>
    connect(Reactor& reactor, std::string_view endpoint);

    ~IpcChannel();
    IpcChannel(IpcChannel&&) noexcept;
    IpcChannel& operator=(IpcChannel&&) noexcept;
    IpcChannel(const IpcChannel&) = delete;
    IpcChannel& operator=(const IpcChannel&) = delete;

    // Empty messages fail with invalid_argument: on a Linux socket one looks like a hang-up.
    [[nodiscard]] std::expected<IoStatus, std::error_code> send(std::span<const std::byte> message);

    // A message that doesn't fit is thrown away (message_size); the channel stays usable.
    [[nodiscard]] std::expected<ReceiveResult, std::error_code>
    receive(std::span<std::byte> buffer);

    void set_readable_callback(Callback callback);
    void set_writable_callback(Callback callback);

  private:
    friend class IpcListener;
    struct Impl;
    explicit IpcChannel(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// Destroy before the reactor.
class IpcListener {
  public:
    using Callback = std::move_only_function<void()>;

    // address_in_use if something is already listening. A crashed daemon's leftover socket file is
    // replaced.
    [[nodiscard]] static std::expected<IpcListener, std::error_code>
    listen(Reactor& reactor, std::string_view endpoint);

    ~IpcListener();
    IpcListener(IpcListener&&) noexcept;
    IpcListener& operator=(IpcListener&&) noexcept;
    IpcListener(const IpcListener&) = delete;
    IpcListener& operator=(const IpcListener&) = delete;

    // nullopt when nobody is waiting. permission_denied turns one client away; others may still be
    // waiting.
    [[nodiscard]] std::expected<std::optional<IpcChannel>, std::error_code> accept();

    void set_accept_callback(Callback callback);

  private:
    struct Impl;
    explicit IpcListener(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
