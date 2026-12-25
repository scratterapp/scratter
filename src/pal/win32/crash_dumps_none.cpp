// src/pal/interfaces/crash_dumps.hpp, not written yet on this platform (#299).

#include "crash_dumps.hpp"

namespace am::pal {

std::expected<void, std::error_code> turn_off_crash_dumps() {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

} // namespace am::pal
