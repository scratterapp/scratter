#pragma once

// The one argument every benchmark takes: how much work to do, in its own
// unit (seconds of audio, parses, round trips, updates).

#include <charconv>
#include <cmath>
#include <optional>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace am::bench {

// argv[1] as a finite number above zero, or `fallback` when there's no
// argv[1]. Nothing when argv[1] is anything else ("5x", "nan", "inf"), so the
// caller can print its usage.
template <typename T>
[[nodiscard]] std::optional<T> positive_arg_or(int argc, char** argv, T fallback) {
    if (argc < 2) {
        return fallback;
    }
    const std::string_view text = argv[1];
    T value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || !(value > T{})) {
        return std::nullopt;
    }
    if constexpr (std::is_floating_point_v<T>) {
        if (!std::isfinite(value)) {
            return std::nullopt;
        }
    }
    return value;
}

} // namespace am::bench
