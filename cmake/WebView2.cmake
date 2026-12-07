# The WebView2 SDK, for the Windows web view (src/pal/win32/webview2_view.cpp,
# #200): WebView2.h and the static loader, WebView2LoaderStatic.lib. Agreed on
# #200: it comes from Microsoft's Microsoft.Web.WebView2 NuGet package, pinned
# by URL and SHA-256, and only the Windows build fetches it. The runtime is the
# Evergreen WebView2 that Windows already has, kept current by Edge's updater;
# we never ship it. The package's license (LICENSE.txt in it) is BSD-style.
#
# Makes am_webview2_sdk, an interface target with the headers (as system
# headers, so our warnings stay out of them) and the static loader for the
# target CPU, which needs version.lib (the package's build/Common.targets says
# so) besides advapi32, ole32, shell32 and user32, which MSVC links by default.
# With am_win32_headers' WIN32_LEAN_AND_MEAN, include <objbase.h> before
# WebView2.h.
#
# To update: take the newest stable version from
# https://www.nuget.org/packages/Microsoft.Web.WebView2, download its .nupkg
# and put its SHA-256 here.
include_guard(GLOBAL)
include(FetchContent)

# block() keeps the variables here out of the directory that includes this.
block()
    set(version 1.0.4370.26)
    FetchContent_Declare(
        webview2_sdk
        URL "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/${version}/microsoft.web.webview2.${version}.nupkg"
        URL_HASH SHA256=1c0dacac84b70109b3fd42f90c53a0ba942abc3a87590d7a4e0ccd86e4a06cf4
        # A .nupkg is a zip, but CMake only unpacks a download whose name says so.
        DOWNLOAD_NAME "microsoft.web.webview2.${version}.zip"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(webview2_sdk)

    # The package has a loader for each CPU Windows runs on.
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
