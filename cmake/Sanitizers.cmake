# Sanitizer flags are added to every target in the build, including the test
# framework, so instrumented and uninstrumented code never mix. This file is
# included before any target is created.
#
#   AM_ENABLE_ASAN  AddressSanitizer + UndefinedBehaviorSanitizer (linux-asan preset)
#   AM_ENABLE_TSAN  ThreadSanitizer (linux-tsan preset)
#   AM_ENABLE_RTSAN RealtimeSanitizer (linux-rtsan preset): aborts on an
#                   allocation, lock or blocking call inside a function marked
#                   AM_NONBLOCKING (src/common/nonblocking.hpp). Clang 20 or newer.

set(am_sanitizers_on 0)
foreach(option AM_ENABLE_ASAN AM_ENABLE_TSAN AM_ENABLE_RTSAN)
    if(${option})
        math(EXPR am_sanitizers_on "${am_sanitizers_on} + 1")
    endif()
endforeach()
if(am_sanitizers_on GREATER 1)
    message(FATAL_ERROR "Only one of AM_ENABLE_ASAN, AM_ENABLE_TSAN and AM_ENABLE_RTSAN can be enabled")
endif()

if(am_sanitizers_on EQUAL 0)
    return()
endif()

if(MSVC)
    message(FATAL_ERROR "Sanitizers are currently supported only with Clang/GCC")
endif()

if(AM_ENABLE_ASAN)
    # vptr checks need RTTI, which the project builds without.
    set(AM_SANITIZER_FLAGS
        -fsanitize=address,undefined
        -fno-sanitize=vptr
        -fno-sanitize-recover=undefined
    )
elseif(AM_ENABLE_TSAN)
    set(AM_SANITIZER_FLAGS -fsanitize=thread)
else()
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 20)
        message(FATAL_ERROR "AM_ENABLE_RTSAN needs Clang 20 or newer")
    endif()
    set(AM_SANITIZER_FLAGS -fsanitize=realtime)
endif()

add_compile_options(${AM_SANITIZER_FLAGS} -fno-omit-frame-pointer)
add_link_options(${AM_SANITIZER_FLAGS})
