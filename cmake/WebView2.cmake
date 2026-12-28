# WebView2 SDK (#200), pinned in cmake/Dependencies.cmake. The runtime ships with Windows; never
# ship it. Include <objbase.h> before WebView2.h.
include_guard(GLOBAL)

block()
    FetchContent_MakeAvailable(webview2_sdk)

    if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "ARM64")
        set(cpu arm64)
    elseif(CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "X86")
        set(cpu x86)
    else()
        set(cpu x64)
    endif()

    set(native "${webview2_sdk_SOURCE_DIR}/build/native")
    foreach(file include/WebView2.h ${cpu}/WebView2LoaderStatic.lib)
        if(NOT EXISTS "${native}/${file}")
            message(FATAL_ERROR "The WebView2 SDK ${am_webview2_version} has no build/native/${file}")
        endif()
    endforeach()

    add_library(am_webview2_sdk INTERFACE)
    target_include_directories(am_webview2_sdk SYSTEM INTERFACE "${native}/include")
    target_link_libraries(am_webview2_sdk INTERFACE "${native}/${cpu}/WebView2LoaderStatic.lib" version)
endblock()
