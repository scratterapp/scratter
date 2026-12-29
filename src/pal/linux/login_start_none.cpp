// src/pal/interfaces/login_start.hpp, not written yet on this platform (#444).

#include "login_start.hpp"

namespace am::pal {

std::expected<bool, std::error_code> login_start_enabled() {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

std::expected<void, std::error_code> enable_login_start(const std::filesystem::path&,
                                                        std::span<const std::string>) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

std::expected<void, std::error_code> disable_login_start() {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

} // namespace am::pal
