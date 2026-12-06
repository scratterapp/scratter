# The WebView2 SDK, for the Windows web view (src/pal/win32/webview2_view.cpp,
# #200): WebView2.h and the static loader, WebView2LoaderStatic.lib. Agreed on
# #200: it comes from Microsoft's Microsoft.Web.WebView2 NuGet package, pinned
# by URL and SHA-256, and only the Windows build fetches it. The runtime is the
# Evergreen WebView2 that Windows already has, kept current by Edge's updater;
# we never ship it. The package's license (LICENSE.txt in it) is BSD-style.
#
# Makes am_webview2_sdk, an interface target with the headers (as system
# headers, so our warnings stay out of them) and the x64 static loader, which
# needs version.lib (the package's build/Common.targets says so) besides
# advapi32, ole32, shell32 and user32, which MSVC links by default. With
# am_win32_headers' WIN32_LEAN_AND_MEAN, include <objbase.h> before WebView2.h.
#
# To update: take the newest stable version from
# https://www.nuget.org/packages/Microsoft.Web.WebView2, download its .nupkg
# and put its SHA-256 here.
include_guard(GLOBAL)
include(FetchContent)

set(AM_WEBVIEW2_VERSION 1.0.4370.26)
FetchContent_Declare(
    webview2_sdk
    URL "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/${AM_WEBVIEW2_VERSION}/microsoft.web.webview2.${AM_WEBVIEW2_VERSION}.nupkg"
    URL_HASH SHA256=1c0dacac84b70109b3fd42f90c53a0ba942abc3a87590d7a4e0ccd86e4a06cf4
    # A .nupkg is a zip, but CMake only unpacks a download whose name says so.
    DOWNLOAD_NAME "microsoft.web.webview2.${AM_WEBVIEW2_VERSION}.zip"
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(webview2_sdk)

set(am_webview2_native "${webview2_sdk_SOURCE_DIR}/build/native")
foreach(am_webview2_file include/WebView2.h x64/WebView2LoaderStatic.lib)
    if(NOT EXISTS "${am_webview2_native}/${am_webview2_file}")
        message(FATAL_ERROR "The WebView2 SDK ${AM_WEBVIEW2_VERSION} has no "
                            "build/native/${am_webview2_file}")
    endif()
endforeach()

add_library(am_webview2_sdk INTERFACE)
target_include_directories(am_webview2_sdk SYSTEM INTERFACE "${am_webview2_native}/include")
target_link_libraries(am_webview2_sdk INTERFACE
    "${am_webview2_native}/x64/WebView2LoaderStatic.lib"
    version
)
