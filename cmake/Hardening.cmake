# Must be included before any target. _FORTIFY_SOURCE is only for optimized builds: glibc warns
# without -O, and -Werror would stop there.

option(AM_HARDENING "Build with compiler and linker hardening flags" ON)

if(NOT AM_HARDENING)
    return()
endif()

include(CheckPIESupported)
check_pie_supported()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(_am_x86_64 FALSE)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(_am_x86_64 TRUE)
endif()

if(MSVC)
    add_compile_options(/guard:cf)
    add_link_options(/guard:cf)
    if(_am_x86_64)
        add_link_options(/CETCOMPAT)
    endif()
    return()
endif()

add_compile_options(
    -fstack-protector-strong
    -fstack-clash-protection
    "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=3>"
)
add_compile_definitions(_GLIBCXX_ASSERTIONS)
if(_am_x86_64)
    add_compile_options(-fcf-protection=full)
endif()
add_link_options(-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
