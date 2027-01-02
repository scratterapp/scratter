# Every library FetchContent downloads, and its version. Declaring one downloads nothing: the
# FetchContent_MakeAvailable() next to the code that uses it does. CI's cache of the downloads
# (.github/actions/configure) is keyed by this file, so a version belongs nowhere else.
include(FetchContent)

FetchContent_Declare(
    SDL3
    # release-3.4.18, by commit.
    URL https://github.com/libsdl-org/SDL/archive/829a65d769d935c4852f8159e964312c0957260a.tar.gz
    URL_HASH SHA256=48e15cf1a6928453d77afa955d1fdfbbca9169e2bc3d76d111acb9b8bb076d66
    SYSTEM
)

FetchContent_Declare(
    imgui
    # v1.92.9b, by commit.
    URL https://github.com/ocornut/imgui/archive/f1cc2ae15e53a861a874c3034aae6798fde194ab.tar.gz
    URL_HASH SHA256=f30be7f3e2136615b1848a9afb72f6dfd8a60820ddf1c1a85997bf3b722e7cfc
    SYSTEM
)

FetchContent_Declare(
    SDL3_image
    # Cloned, unlike the others: its archive holds symlinks, which Windows won't
    # unpack without developer mode or admin rights.
    GIT_REPOSITORY https://github.com/libsdl-org/SDL_image.git
    # release-3.4.10, by commit.
    GIT_TAG 9c8724d8d375b5576571ab1da7dd4ae384406308
    # None of its submodules: they're the vendored decoders turned off above,
    # and cloning them took most of the time configuring did.
    GIT_SUBMODULES ""
    SYSTEM
)

FetchContent_Declare(
    freetype
    # VER-2-14-3, by commit.
    URL https://github.com/freetype/freetype/archive/0a0221a1347e2f1e07c395263540026e9a0aa7c7.tar.gz
    URL_HASH SHA256=11cd478953fc1d382f20a233b8e2aed6c31b47cbf0568c4bdb3334bcc1550698
    SYSTEM
)

FetchContent_Declare(
    nghttp2
    # v1.71.0, by commit.
    URL https://github.com/nghttp2/nghttp2/archive/80dcb8140af050fac91a7e6af4fc6dd013404bd1.tar.gz
    URL_HASH SHA256=9af1a23010509f5d8218643336ea3ee1aaf9f2ad26d1fe352af72e3fe17d6de2
    SYSTEM
    EXCLUDE_FROM_ALL
)

FetchContent_Declare(
    zlib
    # v1.4, by commit.
    URL https://github.com/madler/zlib/archive/99623ef7097352da7993ba614161fd6a311e046e.tar.gz
    URL_HASH SHA256=f0d590dd90243a12f551ee13359bf6c634249c55b316fa2b7dbecabe7ae9a904
    SYSTEM
    EXCLUDE_FROM_ALL
)

FetchContent_Declare(
    curl
    # curl-8_23_0, by commit.
    URL https://github.com/curl/curl/archive/3163ec065643ba20709f190111f42c3e1fe95273.tar.gz
    URL_HASH SHA256=9dc0b74994d293d99dd57ec46193b8c9017298b8bc2481d026ef5a2b5edeb759
    SYSTEM
    EXCLUDE_FROM_ALL
)

FetchContent_Declare(
    simdjson
    # v4.6.11, by commit.
    URL https://github.com/simdjson/simdjson/archive/f5de14f09256982933af2849beb43778bd421ca7.tar.gz
    URL_HASH SHA256=9157ef4acb368d727873b4dd592f7b1d67d19fcb9201e8bc5a6b093e54e5171a
    SYSTEM
    EXCLUDE_FROM_ALL
)

# Only the headers that describe a Widevine CDM's interface, never a CDM. A git commit, not an
# archive: this site's archives can change their hash. No CMakeLists.txt; src/pal uses the folder.
FetchContent_Declare(
    chromium_cdm
    GIT_REPOSITORY https://chromium.googlesource.com/chromium/cdm
    # main on 2026-07-06.
    GIT_TAG d6c4e1ea4c8fc3dcd98ac3ab5a981f63067223a4
)

FetchContent_Declare(
    Catch2
    # v3.9.1, by commit: a tag can be moved to other code, a commit can't.
    URL https://github.com/catchorg/Catch2/archive/644821ce28cb25d7992a4d0375b1d83214392592.tar.gz
    URL_HASH SHA256=5536f5e936466e3d0ef6350630d17d976fee2dee3cc44940e77a769cafab1904
    SYSTEM
)

# To update, take the newest stable nuget.org/packages/Microsoft.Web.WebView2 and its SHA-256.
set(am_webview2_version 1.0.4370.26)
FetchContent_Declare(
    webview2_sdk
    URL "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/${am_webview2_version}/microsoft.web.webview2.${am_webview2_version}.nupkg"
    URL_HASH SHA256=1c0dacac84b70109b3fd42f90c53a0ba942abc3a87590d7a4e0ccd86e4a06cf4
    # CMake only unpacks a download whose name ends in .zip.
    DOWNLOAD_NAME "microsoft.web.webview2.${am_webview2_version}.zip"
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
