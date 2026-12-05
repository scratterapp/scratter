#pragma once

// Marks code that runs on the audio thread, so RealtimeSanitizer can check it.
//
// AM_NONBLOCKING goes after a function's parameter list, like noexcept:
//
//     void render(std::span<float> out) noexcept AM_NONBLOCKING { ... }
//
// With Clang 20 or newer it's [[clang::nonblocking]]. In the linux-rtsan
// build (-fsanitize=realtime), calling such a function makes the rest of
// that call, and everything it calls, a real-time context: an allocation, a
// lock or a blocking system call in it aborts the test with a stack trace.
// GCC and MSVC don't have the attribute, so there it's nothing.
//
// A call the audio thread can't avoid (ALSA's own ioctls, say) goes in a
// scope that holds an AllowBlocking, which says why:
//
//     const am::common::AllowBlocking writes{"snd_pcm_writei is how audio reaches ALSA"};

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

// While one is alive, RealtimeSanitizer doesn't check this thread. Outside
// the linux-rtsan build it does nothing. The reason is for the reader.
class [[nodiscard]] AllowBlocking {
  public:
    explicit AllowBlocking(std::string_view /*why*/) noexcept {}

  private:
#ifdef AM_HAS_RTSAN
    __rtsan::ScopedDisabler disabler_;
#endif
};

} // namespace am::common
