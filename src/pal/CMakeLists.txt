set(AM_PAL_SOURCES)

if(LINUX)
    list(APPEND AM_PAL_SOURCES
        linux/alsa_sink.cpp
        linux/browser_files.cpp
        linux/browser_sandbox.cpp
        linux/device_reservation.cpp
        linux/epoll_reactor.cpp
        linux/pipewire_sink.cpp
        linux/rtkit_priority.cpp
        linux/secret_vault.cpp
        linux/signalfd_shutdown.cpp
        linux/unix_seqpacket_ipc.cpp
        linux/mpris_controls.cpp
        linux/posix_shm.cpp
        linux/loopback_peer.cpp
        linux/loopback_listener.cpp
        linux/process_launch.cpp
        linux/daemon_launch.cpp
        linux/login_start.cpp
        linux/status_notifier.cpp
        linux/crash_dumps.cpp
        linux/settings_files.cpp
    )
    if(AM_WITH_NATIVE_PLAYER)
        list(APPEND AM_PAL_SOURCES linux/cdm_host.cpp)
    endif()
    if(NOT AM_WITH_QTWEBENGINE) # else am_pal_qt has it, below
        list(APPEND AM_PAL_SOURCES linux/web_view_none.cpp)
    endif()
elseif(WIN32)
    list(APPEND AM_PAL_SOURCES
        win32/wasapi_sink.cpp
        win32/browser_files.cpp
        win32/dpapi_vault.cpp
        win32/iocp_reactor.cpp
        win32/mmcss_priority.cpp
        win32/named_pipe_ipc.cpp
        win32/smtc_controls.cpp
        win32/win32_shm.cpp
        win32/console_shutdown.cpp
        win32/loopback_peer.cpp
        win32/loopback_listener.cpp
        win32/process_launch.cpp
        win32/daemon_launch.cpp
        win32/login_start.cpp
        win32/webview2_view.cpp
        win32/tray_menu.cpp
        win32/notify_icon.cpp
        win32/crash_dumps.cpp
        win32/settings_files.cpp
    )
else()
    message(FATAL_ERROR "Unsupported platform: only Linux and Windows are supported")
endif()

add_library(am_pal STATIC ${AM_PAL_SOURCES})
target_include_directories(am_pal PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
    "${CMAKE_CURRENT_SOURCE_DIR}/interfaces"
)
target_link_libraries(am_pal PUBLIC am_common)
if(AM_WITH_QTWEBENGINE)
    target_compile_definitions(am_pal PRIVATE AM_WITH_QTWEBENGINE) # pipewire_sink.cpp
    # The web view, apart from am_pal so only the daemon loads QtWebEngine, and
    # am-ui and the tools start without it.
    # 6.8 is the first that asks about all of a page's permissions in one place.
    find_package(Qt6 6.8 REQUIRED COMPONENTS WebEngineCore)
    add_library(am_pal_qt STATIC linux/qt_web_view.cpp)
    target_link_libraries(am_pal_qt PUBLIC am_pal PRIVATE Qt6::WebEngineCore)
    # It asks allows() about a redirect only once that's on its way, so the
    # daemon also puts the sites in the player page's own policy.
    target_compile_definitions(am_pal_qt PUBLIC AM_WEB_VIEW_ASKS_LATE)
    am_enable_warnings(am_pal_qt)
endif()

if(AM_WITH_NATIVE_PLAYER)
    # Chromium's header for talking to a Widevine CDM (cmake/Dependencies.cmake),
    # and dlopen() to load one. The test's stand-in CDM uses the header too.
    FetchContent_MakeAvailable(chromium_cdm)
    add_library(am_cdm_header INTERFACE)
    target_include_directories(am_cdm_header SYSTEM INTERFACE "${chromium_cdm_SOURCE_DIR}")
    target_link_libraries(am_pal PRIVATE am_cdm_header ${CMAKE_DL_LIBS})
endif()

if(WIN32)
    # One set of Windows header settings for every target that links am_pal, so
    # <windows.h> is lean, doesn't define min/max macros, and resolves the -W/-A
    # API names to their wide forms. _WIN32_WINNT/WINVER pin the SDK to Windows
    # 10, which is what the IOCP and WASAPI code targets. Its own target so
    # the object libraries below can use it without linking am_pal.
    add_library(am_win32_headers INTERFACE)
    target_compile_definitions(am_win32_headers INTERFACE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
    )
    target_link_libraries(am_pal PUBLIC am_win32_headers)

    # thread, runtimeobject has WinRT activation for the media controls (SMTC),
    # crypt32 has DPAPI (CryptProtectData) for the vault, iphlpapi has the TCP
    # tables for loopback_peer.cpp, and ws2_32 is Winsock, for that and the
    # sign-in page's server (loopback_listener.cpp). COM, Credential Manager and
    # the rest come from libraries MSVC links by default.
    target_link_libraries(am_pal PRIVATE avrt runtimeobject crypt32 iphlpapi ws2_32)

    # A screen's DPI and a menu's rounded corners, for the tray menu
    # (win32/tray_menu.hpp).
    target_link_libraries(am_pal PRIVATE shcore dwmapi)

    # The WebView2 SDK, fetched from NuGet (cmake/WebView2.cmake), for
    # win32/webview2_view.cpp (#200).
    include(WebView2)
    target_link_libraries(am_pal PRIVATE am_webview2_sdk)

    # For test programs only (tests/CMakeLists.txt links it into each): a
    # crash or failed REQUIRE prints to stderr and exits instead of opening a
    # dialog that waits for a click (#267). An object library, so its object
    # goes into the program even though nothing calls it.
    add_library(am_pal_quiet_crashes OBJECT win32/quiet_crashes.cpp)
    target_link_libraries(am_pal_quiet_crashes PRIVATE am_win32_headers)
    am_enable_warnings(am_pal_quiet_crashes)

    # For am-ui only (#353): sets its AppUserModelID before main(). An object
    # library for the same reason as above. scratterd sets its own in
    # win32/smtc_controls.cpp.
    add_library(am_pal_app_user_model_id OBJECT win32/app_user_model_id_startup.cpp)
    target_link_libraries(am_pal_app_user_model_id PRIVATE am_win32_headers am_common)
    am_enable_warnings(am_pal_app_user_model_id)
endif()

if(LINUX)
    # PipeWire comes from the system (Arch: pipewire, Ubuntu: libpipewire-0.3-dev).
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
    target_link_libraries(am_pal PRIVATE PkgConfig::PIPEWIRE)

    # ALSA fallback and direct hw: exclusive sink (Arch: alsa-lib, Ubuntu: libasound2-dev).
    # GLOBAL so test_alsa_recovery can link it too.
    pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET GLOBAL alsa)
    target_link_libraries(am_pal PRIVATE PkgConfig::ALSA)

    # libsecret talks to the desktop keyring for the credential vault
    # (Arch: libsecret, Ubuntu: libsecret-1-dev). GLOBAL so the vault's
    # failure tests can link it too.
    pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET GLOBAL libsecret-1)
    target_link_libraries(am_pal PRIVATE PkgConfig::LIBSECRET)

    # sd-bus, part of libsystemd, publishes the MPRIS media controls on D-Bus
    # (Arch: systemd-libs, Ubuntu: libsystemd-dev). GLOBAL so the MPRIS
    # tests can link it too.
    pkg_check_modules(LIBSYSTEMD REQUIRED IMPORTED_TARGET GLOBAL libsystemd)
    target_link_libraries(am_pal PRIVATE PkgConfig::LIBSYSTEMD)
endif()
am_enable_warnings(am_pal)
