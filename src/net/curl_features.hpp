#pragma once

// has_curl_feature() tests unsigned bits, avoiding bitwise arithmetic on signed ints.

namespace am::net {

[[nodiscard]] constexpr bool has_curl_feature(int features, int feature) noexcept {
    return (static_cast<unsigned>(features) & static_cast<unsigned>(feature)) != 0U;
}

} // namespace am::net
