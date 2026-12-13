#pragma once

// The daemon's log lines (#316): what it prints to stderr, with
// a clock time at the front so the page's
// "page: am:state buffering" lines and the "audio: N late audio buffers" lines
// can be lined up.
//
//   log_line("playing song %llu\n", id);   // 12:34:56.789 playing song 42
//
// The time is UTC, to the millisecond: the same on every machine and in every
// time zone, and no zone database or OS call to get it. The whole line goes
// out in one write, so lines from different threads don't mix. Not for the
// audio thread: it formats into a buffer and writes to a file.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>

namespace am::daemon {

// "HH:MM:SS.mmm " and a NUL: the time of day of `at`, UTC.
inline constexpr std::size_t kLogTimeSize = 14;

[[nodiscard]] inline std::array<char, kLogTimeSize>
log_time(std::chrono::system_clock::time_point at) {
    using namespace std::chrono;
    const auto since_epoch = floor<milliseconds>(at.time_since_epoch());
    const hh_mm_ss<milliseconds> time_of_day{since_epoch - floor<days>(since_epoch)};
    std::array<char, kLogTimeSize> text{};
    std::snprintf(text.data(), text.size(), "%02d:%02d:%02d.%03d ",
                  static_cast<int>(time_of_day.hours().count()),
                  static_cast<int>(time_of_day.minutes().count()),
                  static_cast<int>(time_of_day.seconds().count()),
                  static_cast<int>(time_of_day.subseconds().count()));
    return text;
}

// Prints the time and then the printf-style message to stderr. A line longer
// than the buffer is cut, and still ends in a newline.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
inline void log_line(const char* format, ...) {
    std::array<char, 1024> line{};
    const auto time = log_time(std::chrono::system_clock::now());
    std::size_t used = time.size() - 1;
    std::copy_n(time.data(), used, line.data());
    std::va_list args;
    va_start(args, format);
    const int wrote = std::vsnprintf(line.data() + used, line.size() - used, format, args);
    va_end(args);
    if (wrote >= 0) {
        used += static_cast<std::size_t>(wrote);
    } else {
        // vsnprintf couldn't format it: still leave a whole line.
        used += static_cast<std::size_t>(std::snprintf(line.data() + used, line.size() - used,
                                                       "(log line couldn't be formatted)\n"));
    }
    if (used >= line.size()) {
        used = line.size() - 1;
        line[used - 1] = '\n';
    }
    std::fwrite(line.data(), 1, used, stderr);
}

} // namespace am::daemon
