#pragma once

// Marks audio-thread functions for RealtimeSanitizer (linux-rtsan), which aborts on an allocation,
// lock or blocking call inside one. Goes after the parameter list, like noexcept.

#include <string_view>

#if defined(__clang__) && __clang_major__ >= 20
#define AM_NONBLOCKING [[clang::nonblocking]]
#else
#define AM_NONBLOCKING
#endif

#if defined(__has_feature)
#if __has_feature(realtime_sanitizer)
#define AM_HAS_RTSAN 1
#endif
#endif

#ifdef AM_HAS_RTSAN
#include <sanitizer/rtsan_interface.h>
#endif

namespace am::common {

class [[nodiscard]] AllowBlocking {
  public:
    explicit AllowBlocking(std::string_view /*why*/) noexcept {}

  private:
#ifdef AM_HAS_RTSAN
    __rtsan::ScopedDisabler disabler_;
#endif
};

} // namespace am::common
