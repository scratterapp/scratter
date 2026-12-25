#pragma once

// Turns the OS's quit signals into a callback on the reactor thread. Create it before starting any
// other thread: Linux blocks the signals and a thread only inherits that from its creator. On
// Windows it takes the reactor's wake callback.

#include <expected>
#include <functional>
#include <memory>
#include <system_error>

namespace am::pal {

class Reactor;

class ShutdownSignal {
  public:
    using Callback = std::move_only_function<void()>;

    [[nodiscard]] static std::expected<ShutdownSignal, std::error_code> watch(Reactor& reactor,
                                                                              Callback on_shutdown);

    // Takes the signals back from a library that caught them since watch(): Chromium on Windows
    // adds a console handler that kills the process on the spot.
    [[nodiscard]] std::expected<void, std::error_code> reclaim();

    // Destroy before the reactor, not from inside its own callback.
    ~ShutdownSignal();
    ShutdownSignal(ShutdownSignal&&) noexcept;
    ShutdownSignal& operator=(ShutdownSignal&&) noexcept;
    ShutdownSignal(const ShutdownSignal&) = delete;
    ShutdownSignal& operator=(const ShutdownSignal&) = delete;

  private:
    struct Impl;
    explicit ShutdownSignal(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
