#pragma once

// libcurl says what it was built with as bits of an int
// (curl_version_info_data::features), named by int macros (CURL_VERSION_HTTP2
// is 1 << 16). Testing one with & would be bitwise arithmetic on signed
// values, so has_curl_feature() tests the unsigned bits instead.

namespace am::net {

// Whether `features` (curl_version_info()->features) has any bit of `feature`.
[[nodiscard]] constexpr bool has_curl_feature(int features, int feature) noexcept {
    return (static_cast<unsigned>(features) & static_cast<unsigned>(feature)) != 0U;
}

} // namespace am::net
