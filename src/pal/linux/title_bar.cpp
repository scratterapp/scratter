#include "title_bar.hpp"

namespace am::pal {

std::expected<void, std::error_code> set_title_bar_colors(void* /*native_window*/,
                                                          TitleBarColor /*background*/,
                                                          TitleBarColor /*text*/) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

} // namespace am::pal
