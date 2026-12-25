# Must be included before any target, so instrumented and uninstrumented code never mix.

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
    # ASan can't be combined with /RTC1 or incremental linking. C is enabled first so SDL3 loses
    # them too.
    enable_language(C)
    foreach(lang C CXX)
        string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_${lang}_FLAGS_DEBUG "${CMAKE_${lang}_FLAGS_DEBUG}")
    endforeach()
    foreach(kind EXE SHARED MODULE)
        string(REGEX REPLACE "/INCREMENTAL(:YES)?( |$)" "/INCREMENTAL:NO " CMAKE_${kind}_LINKER_FLAGS_DEBUG
            "${CMAKE_${kind}_LINKER_FLAGS_DEBUG}")
    endforeach()
    add_compile_options(/fsanitize=address)
    return()
endif()

if(AM_ENABLE_ASAN)
    # vptr checks need RTTI.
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
