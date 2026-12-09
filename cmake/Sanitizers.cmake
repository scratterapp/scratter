# Sanitizer flags are added to every target in the build, including the test
# framework, so instrumented and uninstrumented code never mix. This file is
# included before any target is created.
#
#   AM_ENABLE_ASAN  AddressSanitizer + UndefinedBehaviorSanitizer (linux-asan
#                   preset). With MSVC, AddressSanitizer alone
#                   (windows-msvc-asan preset): MSVC has no UBSan, and no leak
#                   checking on Windows.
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
    if(NOT AM_ENABLE_ASAN)
        message(FATAL_ERROR "MSVC only has AddressSanitizer (AM_ENABLE_ASAN)")
    endif()
    # Under /fsanitize=address MSVC's standard library annotates std::string and
    # std::vector, so a write into their unused capacity is reported as a
    # container-overflow (#276). Not one through SecureZeroMemory, though: on
    # x64 that's an inline rep stosb, which ASan doesn't instrument.
    #
    # The flag can't be combined with the runtime checks (/RTC1) or incremental
    # linking that CMake's Debug defaults add, so those come out. SDL3 (am-ui) is C, so C is enabled here first to get its
    # defaults too; C enabled later would bring /RTC1 back for it.
    enable_language(C)
    foreach(lang C CXX)
        string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_${lang}_FLAGS_DEBUG "${CMAKE_${lang}_FLAGS_DEBUG}")
    endforeach()
    foreach(kind EXE SHARED MODULE)
        string(REGEX REPLACE "/INCREMENTAL(:YES)?( |$)" "/INCREMENTAL:NO " CMAKE_${kind}_LINKER_FLAGS_DEBUG
            "${CMAKE_${kind}_LINKER_FLAGS_DEBUG}")
    endforeach()
    # The runtime (clang_rt.asan_dynamic-x86_64.dll) sits next to cl.exe, so the
    # programs find it on the PATH of a Developer PowerShell; the
    # windows-msvc-asan test preset puts it on PATH for ctest too.
    add_compile_options(/fsanitize=address)
    return()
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
