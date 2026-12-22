// src/pal/interfaces/loopback_listener.hpp, not written yet on this platform
// (#289): open() always fails with function_not_supported, so there's no
// sign-in page without CEF.

#include "loopback_listener.hpp"

namespace am::pal {

struct LoopbackConnection::Impl {};
struct LoopbackListener::Impl {};

std::expected<LoopbackListener, std::error_code> LoopbackListener::open() {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

// open() never makes a LoopbackListener, so nothing below ever runs. The
// members still need definitions for what uses them to link.
LoopbackListener::~LoopbackListener() = default;
LoopbackListener::LoopbackListener(LoopbackListener&&) noexcept = default;
LoopbackListener& LoopbackListener::operator=(LoopbackListener&&) noexcept = default;

std::uint16_t LoopbackListener::port() const noexcept { return 0; }
std::expected<LoopbackConnection, std::error_code>
LoopbackListener::accept(std::chrono::steady_clock::time_point) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}
void LoopbackListener::stop() noexcept {}

LoopbackConnection::~LoopbackConnection() = default;
LoopbackConnection::LoopbackConnection(LoopbackConnection&&) noexcept = default;
LoopbackConnection& LoopbackConnection::operator=(LoopbackConnection&&) noexcept = default;

std::uint16_t LoopbackConnection::peer_port() const noexcept { return 0; }
std::expected<std::size_t, std::error_code>
LoopbackConnection::read(std::span<char>, std::chrono::steady_clock::time_point) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}
std::expected<void, std::error_code>
LoopbackConnection::write(std::string_view, std::chrono::steady_clock::time_point) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

} // namespace am::pal
