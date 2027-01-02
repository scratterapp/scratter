cmake_minimum_required(VERSION 3.25)

# The project's name. It can't contain "Apple" or "Apple Music". The daemon
# binary and the runtime names in src/common/app_name.hpp follow it.
set(AM_APP_NAME "scratter")
string(TOLOWER "${AM_APP_NAME}" am_app_name_lower)
if(am_app_name_lower MATCHES "apple")
    message(FATAL_ERROR "AM_APP_NAME (${AM_APP_NAME}) can't contain \"Apple\": Scratter isn't an Apple product")
endif()

project(${AM_APP_NAME} VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(AM_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(AM_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(AM_ENABLE_RTSAN "Enable RealtimeSanitizer on the AM_NONBLOCKING functions (Clang 20+)" OFF)
option(AM_ENABLE_COVERAGE "Instrument the build for code coverage" OFF)
option(AM_BUILD_FUZZERS "Build the libFuzzer targets in tests/ (Clang only)" OFF)
# Songs play through the system's own browser: WebView2 on Windows, always, and
# QtWebEngine on Linux. This is off by default, so a build without Qt still has
# the tone, the window and the tests, but plays no songs.
option(AM_WITH_QTWEBENGINE "Play songs through the system's QtWebEngine (Linux, #426)" OFF)
if(AM_WITH_QTWEBENGINE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "AM_WITH_QTWEBENGINE is for Linux.")
endif()
# A player of the daemon's own, without a browser (#187): the system's FFmpeg
# and the installed Widevine. Unfinished: it can't seek, play previews or sign in.
option(AM_WITH_NATIVE_PLAYER "Play songs in the daemon, without a browser (Linux, #187)" OFF)
if(AM_WITH_NATIVE_PLAYER AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "AM_WITH_NATIVE_PLAYER is for Linux.")
endif()
if(AM_WITH_NATIVE_PLAYER AND AM_WITH_QTWEBENGINE)
    message(FATAL_ERROR
        "AM_WITH_NATIVE_PLAYER and AM_WITH_QTWEBENGINE are both players. Turn one off.")
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(MsvcRuntime)
include(BuildSpeed)
include(Dependencies)
include(CompilerWarnings)
include(Sanitizers)
include(Coverage)
include(Hardening)

add_library(am_common INTERFACE)
target_include_directories(am_common INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(am_common INTERFACE AM_APP_NAME="${AM_APP_NAME}")

add_subdirectory(src/pal)
add_subdirectory(src/net)

# What the Apple Music player page tells the daemon (its am: console lines,
# #4), apart from the daemon so the tests and the fuzzer can use it. No browser.
add_library(am_page_events STATIC src/daemon/browser_host/page_events.cpp)
target_include_directories(am_page_events PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(am_page_events PUBLIC am_common PRIVATE simdjson::simdjson)
am_enable_warnings(am_page_events)

# What plays, and the switches and seeks on their way (#143,
# src/daemon/playback.hpp), apart from the daemon so the tests can drive it.
# No browser and no platform code; am_pal only for media_controls.hpp's TrackInfo.
add_library(am_playback STATIC src/daemon/playback.cpp)
target_link_libraries(am_playback PUBLIC am_page_events am_pal am_common)
am_enable_warnings(am_playback)

# The native player, apart from the daemon so the tests can use it.
if(AM_WITH_NATIVE_PLAYER)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
                      libavformat libavcodec libavutil libswresample)
    add_library(am_native_player STATIC
        src/daemon/native_player/aac_decoder.cpp
        src/daemon/native_player/song_reader.cpp
        src/daemon/native_player/song_worker.cpp
    )
    target_link_libraries(am_native_player PUBLIC am_page_events am_net am_pal am_common
                                           PRIVATE PkgConfig::FFMPEG)
    am_enable_warnings(am_native_player)
endif()

set(AM_DAEMON_TARGET "${AM_APP_NAME}d")
add_executable(${AM_DAEMON_TARGET}
    src/daemon/main_daemon.cpp
    src/daemon/control_server.cpp
)
target_link_libraries(${AM_DAEMON_TARGET} PRIVATE am_playback am_page_events am_net am_pal am_common)
am_enable_warnings(${AM_DAEMON_TARGET})
# The window the daemon starts when the desktop asks to see the player (MPRIS
# Raise, issue #41): its file name, with .exe on Windows. It sits next to the
# daemon, in the build folder and once installed.
target_compile_definitions(${AM_DAEMON_TARGET} PRIVATE AM_UI_NAME="$<TARGET_FILE_NAME:am-ui>")
# On Windows the daemon gets am-ui's icon too: its tray icon (#319,
# src/pal/interfaces/tray_icon.hpp) is the first icon in the exe, and Task
# Manager shows it.
if(WIN32)
    target_sources(${AM_DAEMON_TARGET} PRIVATE packaging/windows/am-ui.rc)
endif()

if(WIN32 OR AM_WITH_QTWEBENGINE)
    # WebView2 on Windows (#200), QtWebEngine on Linux (#426), both through the
    # PAL web view.
    target_sources(${AM_DAEMON_TARGET} PRIVATE src/daemon/browser_host/web_view_host.cpp)
    if(AM_WITH_QTWEBENGINE)
        target_link_libraries(${AM_DAEMON_TARGET} PRIVATE am_pal_qt)
    endif()
elseif(AM_WITH_NATIVE_PLAYER)
    target_sources(${AM_DAEMON_TARGET} PRIVATE src/daemon/native_player/native_host.cpp)
    target_link_libraries(${AM_DAEMON_TARGET} PRIVATE am_native_player)
else()
    # Stands in for a player, and says how to turn one on.
    target_sources(${AM_DAEMON_TARGET} PRIVATE src/daemon/browser_host/browser_host_off.cpp)
endif()

# A command-line remote for the daemon (play, pause, volume, status), for
# testing by hand and from tests before am-ui exists.
add_executable(amctl tools/amctl/main_amctl.cpp)
target_include_directories(amctl PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools")
target_link_libraries(amctl PRIVATE am_pal am_common)
am_enable_warnings(amctl)

# The Apple Music API from the command line: saves the developer token in
# the keyring and searches the catalog with it.
add_executable(amapi tools/amapi/main_amapi.cpp)
target_link_libraries(amapi PRIVATE am_net am_pal am_common)
if(AM_WITH_NATIVE_PLAYER)
    # For its licence command, which loads the CDM through am_pal.
    target_compile_definitions(amapi PRIVATE AM_WITH_NATIVE_PLAYER)
endif()
am_enable_warnings(amapi)

# am-ui's connection to the daemon and its telemetry reader, kept apart from
# the window so tests can use it without a screen. No graphics library here.
find_package(Threads REQUIRED)
add_library(am_client_core STATIC
    src/client/daemon_link.cpp
    src/client/ui_state.cpp
)
target_link_libraries(am_client_core PUBLIC am_pal am_common Threads::Threads)
am_enable_warnings(am_client_core)

# The app window, am-ui. Its CMakeLists.txt also fetches SDL3 and Dear ImGui.
add_subdirectory(src/client)

# `cmake --install`: the programs, and the launcher entry and icon on Linux or
# the Start Menu shortcut on Windows.
if(LINUX)
    add_subdirectory(packaging/linux)
elseif(WIN32)
    add_subdirectory(packaging/windows)
endif()

enable_testing()
add_subdirectory(tests)
add_subdirectory(bench)
