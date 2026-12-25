# WebView2 SDK (#200), pinned by URL and SHA-256. The runtime ships with Windows; never ship it.
# Include <objbase.h> before WebView2.h. To update, take the newest stable
# nuget.org/packages/Microsoft.Web.WebView2 and its SHA-256.
include_guard(GLOBAL)
include(FetchContent)

block()
    set(version 1.0.4370.26)
    FetchContent_Declare(
        webview2_sdk
        URL "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/${version}/microsoft.web.webview2.${version}.nupkg"
        URL_HASH SHA256=1c0dacac84b70109b3fd42f90c53a0ba942abc3a87590d7a4e0ccd86e4a06cf4
        # CMake only unpacks a download whose name ends in .zip.
        DOWNLOAD_NAME "microsoft.web.webview2.${version}.zip"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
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
            message(FATAL_ERROR "The WebView2 SDK ${version} has no build/native/${file}")
        endif()
    endforeach()

    add_library(am_webview2_sdk INTERFACE)
    target_include_directories(am_webview2_sdk SYSTEM INTERFACE "${native}/include")
    target_link_libraries(am_webview2_sdk INTERFACE "${native}/${cpu}/WebView2LoaderStatic.lib" version)
endblock()
