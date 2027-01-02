# Tests use Catch2 v3, fetched and built with the rest of the project so it gets
# the same sanitizer flags. Exceptions are off project-wide, so a failed REQUIRE
# aborts the test case instead of throwing.
set(CATCH_CONFIG_DISABLE_EXCEPTIONS ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(Catch2)

# Build Catch2 itself without exceptions too, so it matches the code it tests.
foreach(target Catch2 Catch2WithMain)
    if(MSVC)
        target_compile_options(${target} PRIVATE /EHs-c-)
        target_compile_definitions(${target} PRIVATE _HAS_EXCEPTIONS=0)
    else()
        target_compile_options(${target} PRIVATE -fno-exceptions)
    endif()
endforeach()

list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)

# One executable per file. Add a file's name here once it has at least one
# TEST_CASE (ctest fails on a test binary with none).
set(AM_TESTS
    test_sanity
    test_crc32c
    test_arena_allocator
    test_ipc_framing
    test_ipc_messages
    test_spsc_concurrency
    test_telemetry_seqlock
    test_resampler_drift
    test_audio_path
    test_equalizer
    test_latest_value
    test_spectrum
    test_amctl_args
    test_credential_vault
    test_media_controls
    test_reactor
    test_realtime
    test_frame_pacer
    test_live_redraw
    test_quit_key
    test_now_playing_text
    test_library
    test_queue_fetch
    test_queue_text
    test_cover_colors
    test_http_client
    test_track_metadata
    test_catalog_parser
    test_developer_token
    test_music_api
    test_token_update
    test_player_page
    test_catalog_search
    test_user_library
    test_page_events
    test_https_url
    test_cover_image
    test_cover_fetcher
    test_page_policy
    test_page_scripts
    test_page_log
    test_sign_in_server
    test_sign_in_http
    test_page_session
    test_web_view_page
    test_sign_in_page_host
    test_token_reader
    test_token_swap
    test_page_token
    test_token_updater
    test_play_queue
    test_tick_deadline
    test_browser_warm_up
    test_playback
    test_control_server
    test_user_token
    test_sign_in_sync
    test_imgui_flags
    test_theme
    test_popup_watch
    test_web_view
    test_loopback_peer
    test_settings
    test_window_settings
    test_window_place
    test_recent_searches
    test_web_audio_ring
    test_smtc_first_track
    test_hot_path_allocations
    test_tray_icon
    test_daemon_starter
    test_daemon_link_slow
    test_tray_actions
)

# Platform-specific tests. test_epoll_reactor, test_pipewire_sink and
# test_unix_seqpacket_ipc are Linux-only, and so is test_mpris_controls, which
# talks D-Bus to the MPRIS code. test_status_notifier plays the desktop's tray
# on a private D-Bus bus. test_browser_files checks where the
# browser's files are and that its sandbox can start, test_secret_vault plays a
# broken keyring on a private D-Bus bus,
# test_device_reservation plays WirePlumber holding a sound card on one, and
# test_signalfd_shutdown sends itself SIGINT and SIGTERM, and plays logind at a
# logout (#649). test_posix_shm covers
# the ways /dev/shm can refuse a mapping, and test_launch_ui what test_daemon's
# MPRIS Raise doesn't reach in launch_ui(). test_flag_bits checks how the
# Linux code tests and joins POSIX and PipeWire flags. test_loopback_peer_linux
# reads /proc/net/tcp's lines and makes real loopback connections, and
# test_loopback_listener_linux makes them to the sign-in page's server (#289).
# test_daemon_launch starts /bin/sh as if it were the daemon (#444).
if(LINUX)
    list(APPEND AM_TESTS test_epoll_reactor test_pipewire_sink test_alsa_sink test_device_reservation
         test_unix_seqpacket_ipc test_mpris_controls test_browser_files test_secret_vault
         test_signalfd_shutdown test_posix_shm test_launch_ui test_flag_bits test_loopback_peer_linux
         test_status_notifier test_daemon_launch
         test_loopback_listener_linux test_settings_files test_crash_dumps_linux test_alsa_recovery
         test_qt_web_view_proxy test_login_start)
endif()

# The Windows counterparts of test_epoll_reactor, test_unix_seqpacket_ipc and
# test_pipewire_sink: watching handles with the IOCP reactor, plus the Windows
# specifics of its wakeup and timer, the named pipe channel and the WASAPI sink,
# and test_console_shutdown (Ctrl-C with a second console handler).
# test_quiet_crashes checks that a crashing test exits instead of waiting on a
# dialog (see the end of this file). test_webview2_view drives the real
# WebView2; Linux's web view stub defines only create(), so these cases can't
# link there. test_web_view_host drives the daemon's WebView2 host (#200) on it,
# offline. test_app_user_model_id checks the ID scratterd and am-ui give themselves.
# test_notify_icon puts the tray icon (#319) in the real tray for a moment and
# takes it out again. test_daemon_launch_win32 starts cmd.exe as if it were the
# daemon (#407). test_loopback_peer_win32 reads Windows's TCP tables and makes
# real loopback connections, and test_loopback_listener_win32 makes them to the
# sign-in page's server (#289). test_settings_files_win32 makes the real settings
# folder (#385), and leaves it as it is. test_login_start_win32 writes the login entry (#444) into a
# registry key of its own.
if(WIN32)
    list(APPEND AM_TESTS test_iocp_reactor test_named_pipe_ipc test_wasapi_sink test_console_shutdown
         test_quiet_crashes test_webview2_view test_web_view_host test_app_user_model_id
         test_notify_icon test_daemon_launch_win32 test_loopback_peer_win32
         test_loopback_listener_win32 test_settings_files_win32 test_crash_dumps_win32
         test_login_start_win32)
endif()

# The daemon's own player (#187). test_cdm_host and test_song_worker load a
# stand-in for the Widevine CDM.
if(AM_WITH_NATIVE_PLAYER)
    list(APPEND AM_TESTS test_cdm_host test_song_playback test_song_reader test_aac_decoder
         test_song_feed test_song_worker test_native_host)
endif()

# The Linux web view on the system's QtWebEngine (#426), driven for real, and
# the daemon's host on it.
if(AM_WITH_QTWEBENGINE)
    list(APPEND AM_TESTS test_qt_web_view test_web_view_host)
endif()


# ThreadSanitizer's runtime defines operator new itself, so the allocation
# counter can't replace it there.
if(AM_ENABLE_TSAN)
    list(REMOVE_ITEM AM_TESTS test_hot_path_allocations)
endif()

foreach(test ${AM_TESTS})
    add_executable(${test} ${test}.cpp)
    target_link_libraries(${test} PRIVATE am_pal am_common Catch2::Catch2WithMain)
    am_enable_warnings(${test})
    # libsecret leaks a little memory of its own on the error paths
    # test_secret_vault takes on purpose, and tests/lsan.supp matches those leaks
    # by libsecret's frame in the allocation stack. ASan's default fast unwinder
    # follows frame pointers, and a GLib built without them (CachyOS's, for one)
    # ends the stack at g_malloc0, so the suppression can't see libsecret and the
    # tests abort at exit (#169). Unwinding in full makes it match; it slows every
    # allocation, so it's only on for this test.
    set(extra_properties "")
    if(AM_ENABLE_ASAN AND test STREQUAL "test_secret_vault")
        set(extra_properties ENVIRONMENT_MODIFICATION
                             "ASAN_OPTIONS=string_append::fast_unwind_on_malloc=0")
    endif()
    # Its exclusive cases take the whole sound card, so one case at a time.
    if(test STREQUAL "test_wasapi_sink")
        list(APPEND extra_properties RESOURCE_LOCK sound_card)
    endif()
    # The longest ones. ctest starts them first, so none is left running alone at the end.
    if(test MATCHES "^test_(audio_path|resampler_drift|spsc_concurrency)$")
        list(APPEND extra_properties COST 100)
    endif()
    # Registers each TEST_CASE as its own ctest test. PRE_TEST lists them when
    # ctest runs instead of at build time. A test that can't run here (say, it
    # needs root) prints AM_TEST_SKIPPED and returns instead of calling Catch2's
    # SKIP(), which aborts in a no-exceptions build; ctest reports it as Skipped.
    catch_discover_tests(${test} DISCOVERY_MODE PRE_TEST
                         PROPERTIES SKIP_REGULAR_EXPRESSION "AM_TEST_SKIPPED" ${extra_properties})
endforeach()

if(AM_WITH_NATIVE_PLAYER)
    add_library(fake_cdm MODULE fake_cdm.cpp)
    target_link_libraries(fake_cdm PRIVATE am_cdm_header)
    am_enable_warnings(fake_cdm)
    target_compile_definitions(test_cdm_host PRIVATE AM_FAKE_CDM="$<TARGET_FILE:fake_cdm>")
    add_dependencies(test_cdm_host fake_cdm)
    target_link_libraries(test_song_playback PRIVATE am_net)
    # These two make their own test files with FFmpeg.
    target_link_libraries(test_song_reader PRIVATE am_native_player PkgConfig::FFMPEG)
    target_link_libraries(test_aac_decoder PRIVATE am_native_player PkgConfig::FFMPEG)
    target_compile_definitions(test_song_worker PRIVATE AM_FAKE_CDM="$<TARGET_FILE:fake_cdm>")
    add_dependencies(test_song_worker fake_cdm)
    target_link_libraries(test_song_worker PRIVATE am_native_player PkgConfig::FFMPEG)
    target_link_libraries(test_song_feed PRIVATE am_native_player)
    # The host, built the way the daemon builds it.
    target_sources(test_native_host PRIVATE
                   "${PROJECT_SOURCE_DIR}/src/daemon/native_player/native_host.cpp")
    target_link_libraries(test_native_host PRIVATE am_native_player)
endif()

if(AM_WITH_QTWEBENGINE)
    target_link_libraries(test_web_view PRIVATE am_pal_qt)
    target_link_libraries(test_qt_web_view PRIVATE am_pal_qt PkgConfig::LIBSYSTEMD)
    target_link_libraries(test_web_view_host PRIVATE am_pal_qt)
    # Only the daemon loads QtWebEngine: am-ui and amctl start without it.
    foreach(program am-ui amctl)
        if(TARGET ${program})
            add_test(NAME ${program}_loads_no_qt
                     COMMAND "${CMAKE_READELF}" -d "$<TARGET_FILE:${program}>")
            set_tests_properties(${program}_loads_no_qt PROPERTIES
                FAIL_REGULAR_EXPRESSION "libQt")
        endif()
    endforeach()
    # Again, with what a user may have set for their other Qt browsers.
    add_test(NAME qt_web_view_ignores_environment
             COMMAND test_qt_web_view "the environment can't change the browser's switches,the browser gets the switches it was asked for")
    set_tests_properties(qt_web_view_ignores_environment PROPERTIES
        ENVIRONMENT "QTWEBENGINE_CHROMIUM_FLAGS=--mute-audio;QTWEBENGINE_DISABLE_SANDBOX=1;QTWEBENGINE_REMOTE_DEBUGGING=0;QT_QPA_PLATFORMTHEME=gtk3"
        SKIP_REGULAR_EXPRESSION "AM_TEST_SKIPPED")
endif()

if(LINUX)
    # Plays the desktop's side of D-Bus with sd-bus directly.
    target_link_libraries(test_mpris_controls PRIVATE PkgConfig::LIBSYSTEMD)
    # And the desktop's tray, the same way.
    target_link_libraries(test_status_notifier PRIVATE PkgConfig::LIBSYSTEMD)
    # Plays a sound card's owner (WirePlumber) over D-Bus with sd-bus.
    target_link_libraries(test_device_reservation PRIVATE PkgConfig::LIBSYSTEMD)
    # Plays a sound card that breaks, in place of alsa-lib's playback calls.
    target_link_libraries(test_alsa_recovery PRIVATE PkgConfig::ALSA)
    # Plays a logout, in place of libsystemd's sd-login calls.
    target_link_libraries(test_signalfd_shutdown PRIVATE PkgConfig::LIBSYSTEMD)
    # Plays a broken keyring with sd-bus, and resets libsecret between tests.
    target_link_libraries(test_secret_vault PRIVATE am_client_library am_client_search am_net
                                                    PkgConfig::LIBSYSTEMD PkgConfig::LIBSECRET)
endif()

# am-ui's waits for the daemon's answers, against a fake daemon.
target_link_libraries(test_daemon_link_slow PRIVATE am_client_core)

# The HTTP client, against a server the test starts on 127.0.0.1 with plain
# sockets (Winsock on Windows).
target_link_libraries(test_http_client PRIVATE am_net)
if(WIN32)
    target_link_libraries(test_http_client PRIVATE ws2_32)
endif()

# The queue view's words read the library's and the search's pages
# (src/client/queue_text.hpp), which are made of the parser's types.
target_link_libraries(test_queue_text PRIVATE am_net)

# Joining ImGui's flags (src/client/views/imgui_flags.hpp) needs only ImGui's
# header.
target_link_libraries(test_imgui_flags PRIVATE am_imgui)

# Embedded fonts, WCHAR32 and emoji fallback (src/client/theme.cpp), headless.
target_link_libraries(test_theme PRIVATE am_client_theme)
target_link_libraries(test_popup_watch PRIVATE am_client_theme)
target_link_libraries(test_window_settings PRIVATE am_client_theme)
target_link_libraries(test_window_place PRIVATE am_client_theme SDL3::SDL3-static)
# SDL alone: LiveRedraw is an SDL event watcher.
target_link_libraries(test_live_redraw PRIVATE SDL3::SDL3-static)
target_link_libraries(test_quit_key PRIVATE SDL3::SDL3-static)

# The catalog parser, over the saved responses in tests/data/catalog/.
target_link_libraries(test_catalog_parser PRIVATE am_net)
target_compile_definitions(test_catalog_parser PRIVATE
    AM_CATALOG_SAMPLES="${CMAKE_CURRENT_SOURCE_DIR}/data/catalog")

# The developer token and the API requests, which are am_net's too.
target_link_libraries(test_developer_token PRIVATE am_net)
target_link_libraries(test_music_api PRIVATE am_net)
target_link_libraries(test_token_update PRIVATE am_net)
target_link_libraries(test_now_playing_text PRIVATE am_net)
target_compile_definitions(test_token_update PRIVATE AM_DOWNLOADS_TOKENS=$<BOOL:${AM_TOKEN_URL}>)
if(WIN32)
    target_link_libraries(test_token_update PRIVATE ws2_32)
    target_link_libraries(test_now_playing_text PRIVATE ws2_32)
endif()

# am-ui's catalog search, against the local HTTP server and the saved samples.
target_link_libraries(test_catalog_search PRIVATE am_client_search)
target_compile_definitions(test_catalog_search PRIVATE
    AM_CATALOG_SAMPLES="${CMAKE_CURRENT_SOURCE_DIR}/data/catalog")
if(WIN32)
    target_link_libraries(test_catalog_search PRIVATE ws2_32)
endif()

# The checks on a cover and fetching one (#320), with the pictures in
# tests/data/covers/.
target_compile_definitions(test_cover_image PRIVATE
    AM_COVER_SAMPLES="${CMAKE_CURRENT_SOURCE_DIR}/data/covers")
target_link_libraries(test_cover_fetcher PRIVATE am_client_covers)
target_compile_definitions(test_cover_fetcher PRIVATE
    AM_COVER_SAMPLES="${CMAKE_CURRENT_SOURCE_DIR}/data/covers")
if(WIN32)
    target_link_libraries(test_cover_fetcher PRIVATE ws2_32)
endif()

# am-ui's user library loader, against the local HTTP server.
target_link_libraries(test_user_library PRIVATE am_client_library)
if(WIN32)
    target_link_libraries(test_user_library PRIVATE ws2_32)
endif()

# The player page's am: lines (am_page_events), and which sites the hidden
# browser may load (a header).
target_link_libraries(test_page_events PRIVATE am_page_events)
target_link_libraries(test_page_log PRIVATE am_page_events)
# What the hidden browser's page is doing (page_session.hpp), and the
# WebView2 host's part of it on a fake view (web_view_page.hpp).
target_link_libraries(test_page_session PRIVATE am_page_events)
target_link_libraries(test_web_view_page PRIVATE am_page_events)
if(AM_WITH_QTWEBENGINE)
    target_link_libraries(test_web_view_page PRIVATE am_pal_qt) # for its AM_WEB_VIEW_ASKS_LATE
endif()
if(TARGET test_web_view_host)
    # The web view host itself, built the way the daemon builds it.
    target_sources(test_web_view_host PRIVATE
                   "${PROJECT_SOURCE_DIR}/src/daemon/browser_host/web_view_host.cpp")
    target_link_libraries(test_web_view_host PRIVATE am_page_events am_net)
endif()

# Zero allocations on the hot paths: allocation_counter.cpp replaces operator
# new and delete for this one program, and counts.
if(TARGET test_hot_path_allocations)
    target_sources(test_hot_path_allocations PRIVATE allocation_counter.cpp)
    target_link_libraries(test_hot_path_allocations PRIVATE am_page_events)
endif()

# test_sign_in_page_host replaces operator new too, to look for a token in what's
# freed. It stays in the ThreadSanitizer build for its threads, without that part.
target_compile_definitions(test_sign_in_page_host PRIVATE
                           AM_COUNTS_FREES=$<NOT:$<BOOL:${AM_ENABLE_TSAN}>>)

# Reading the developer token on its own thread (token_reader.hpp), and what
# the daemon says about a song (song_info.hpp, in test_track_metadata).
target_link_libraries(test_token_reader PRIVATE am_net)
# When the player page gets a newer one (token_swap.hpp).
target_link_libraries(test_token_swap PRIVATE am_net)
# What a song does without a good one (page_token.hpp).
target_link_libraries(test_page_token PRIVATE am_net am_page_events)
# Downloading a new one (token_updater.hpp), against the local HTTP server.
target_link_libraries(test_token_updater PRIVATE am_net)
if(WIN32)
    target_link_libraries(test_token_updater PRIVATE ws2_32)
endif()
# The Music-User-Token's vault calls (user_token.hpp).
target_link_libraries(test_user_token PRIVATE am_net)
# What the player page is told about sign-in (sign_in_sync.hpp).
target_link_libraries(test_sign_in_sync PRIVATE am_net)
target_link_libraries(test_track_metadata PRIVATE am_page_events)
# What plays, and the switches and seeks on their way (playback.hpp).
target_link_libraries(test_playback PRIVATE am_playback)
# The daemon's answers to clients (control_server.hpp), with Playback behind it.
target_sources(test_control_server PRIVATE "${PROJECT_SOURCE_DIR}/src/daemon/control_server.cpp")
target_link_libraries(test_control_server PRIVATE am_playback)

# amapi run as a process (Linux only for now: it uses posix_spawn, like
# test_daemon). It never gets as far as the keyring.
if(LINUX)
    add_executable(test_amapi test_amapi.cpp)
    target_link_libraries(test_amapi PRIVATE Catch2::Catch2WithMain)
    target_compile_definitions(test_amapi PRIVATE AM_AMAPI_PATH="$<TARGET_FILE:amapi>")
    add_dependencies(test_amapi amapi)
    am_enable_warnings(test_amapi)
    catch_discover_tests(test_amapi DISCOVERY_MODE PRE_TEST)
    if(AM_WITH_NATIVE_PLAYER)
        target_compile_definitions(test_amapi PRIVATE AM_WITH_NATIVE_PLAYER)
    endif()

    # Each of the two plays songs, so a build has one at most. Only configures:
    # the root CMakeLists.txt stops before it looks for anything.
    add_test(NAME cmake_refuses_two_players
             COMMAND "${CMAKE_COMMAND}" -S "${PROJECT_SOURCE_DIR}"
                     -B "${CMAKE_CURRENT_BINARY_DIR}/two_players"
                     "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
                     -DAM_WITH_NATIVE_PLAYER=ON -DAM_WITH_QTWEBENGINE=ON)
    set_tests_properties(cmake_refuses_two_players PROPERTIES
                         PASS_REGULAR_EXPRESSION "AM_WITH_NATIVE_PLAYER and AM_WITH_QTWEBENGINE")
endif()

# amctl's argument parser lives with amctl, in tools/.
target_include_directories(test_amctl_args PRIVATE "${PROJECT_SOURCE_DIR}/tools")

# run_child() starts a test's child process without a shell: posix_spawn on
# Linux, CreateProcessW on Windows. test_run_child checks it with
# run_child_probe as the child.
if(WIN32)
    add_library(am_test_run_child STATIC run_child_win32.cpp)
    target_link_libraries(am_test_run_child PRIVATE am_win32_headers)
else()
    add_library(am_test_run_child STATIC run_child_linux.cpp)
endif()
am_enable_warnings(am_test_run_child)

add_executable(run_child_probe run_child_probe.cpp)
am_enable_warnings(run_child_probe)

add_executable(test_run_child test_run_child.cpp)
target_link_libraries(test_run_child PRIVATE am_test_run_child Catch2::Catch2WithMain)
target_compile_definitions(test_run_child PRIVATE
    AM_RUN_CHILD_PROBE="$<TARGET_FILE:run_child_probe>")
add_dependencies(test_run_child run_child_probe)
am_enable_warnings(test_run_child)
catch_discover_tests(test_run_child DISCOVERY_MODE PRE_TEST)

# ShmMapping has a Linux (posix_shm.cpp) and a Windows (win32_shm.cpp)
# implementation, so its two-process test runs on both platforms.

# The second process for the two-process SeqLock test.
add_executable(shm_reader_child shm_reader_child.cpp)
target_link_libraries(shm_reader_child PRIVATE am_pal am_common)
am_enable_warnings(shm_reader_child)

add_executable(test_shm_mapping test_shm_mapping.cpp)
target_link_libraries(test_shm_mapping PRIVATE am_pal am_common am_test_run_child
                                               Catch2::Catch2WithMain)
target_compile_definitions(test_shm_mapping PRIVATE
    AM_SHM_READER_CHILD="$<TARGET_FILE:shm_reader_child>")
add_dependencies(test_shm_mapping shm_reader_child)
am_enable_warnings(test_shm_mapping)
catch_discover_tests(test_shm_mapping DISCOVERY_MODE PRE_TEST)

# Windows-only: the win32_shm.cpp specifics (owner/DACL, page-rounded size,
# invalid UTF-8 names) that the cross-platform test above doesn't cover.
if(WIN32)
    add_executable(test_win32_shm test_win32_shm.cpp)
    target_link_libraries(test_win32_shm PRIVATE am_pal am_common Catch2::Catch2WithMain)
    am_enable_warnings(test_win32_shm)
    # A test that can't run in this shell (the foreign-owner one needs an elevated
    # token) prints AM_TEST_SKIPPED instead of calling Catch2's SKIP(), which
    # aborts in a no-exceptions build. ctest reports such a test as Skipped.
    catch_discover_tests(test_win32_shm DISCOVERY_MODE PRE_TEST
                         PROPERTIES SKIP_REGULAR_EXPRESSION "AM_TEST_SKIPPED")

    # The media controls seen from the desktop's side, through Windows' own
    # session manager (the flyout's API), which needs WinRT. Skipped the same
    # way where there's no desktop session to find.
    add_executable(test_smtc_controls test_smtc_controls.cpp)
    target_link_libraries(test_smtc_controls PRIVATE am_pal am_common Catch2::Catch2WithMain
                                                     runtimeobject)
    am_enable_warnings(test_smtc_controls)
    catch_discover_tests(test_smtc_controls DISCOVERY_MODE PRE_TEST
                         PROPERTIES SKIP_REGULAR_EXPRESSION "AM_TEST_SKIPPED")

    # launch_ui() starting a stand-in window (launch_child), which reports the
    # arguments and standard input it got.
    add_executable(launch_child launch_child.cpp)
    target_link_libraries(launch_child PRIVATE am_win32_headers)
    am_enable_warnings(launch_child)

    add_executable(test_process_launch test_process_launch.cpp)
    target_link_libraries(test_process_launch PRIVATE am_pal am_common Catch2::Catch2WithMain)
    target_compile_definitions(test_process_launch PRIVATE
        AM_LAUNCH_CHILD="$<TARGET_FILE:launch_child>")
    add_dependencies(test_process_launch launch_child)
    am_enable_warnings(test_process_launch)
    catch_discover_tests(test_process_launch DISCOVERY_MODE PRE_TEST)

    # A failed REQUIRE and an STL assert, each in a hidden test case that
    # test_quiet_crashes runs in crash_child to see it exit instead of hang.
    add_executable(crash_child crash_child.cpp)
    target_link_libraries(crash_child PRIVATE Catch2::Catch2WithMain)
    am_enable_warnings(crash_child)
    target_compile_definitions(test_quiet_crashes PRIVATE
        AM_CRASH_CHILD="$<TARGET_FILE:crash_child>")
    add_dependencies(test_quiet_crashes crash_child)
endif()

if(LINUX)
    # Starts the daemon binary and talks to it, directly and through amctl.
    add_executable(test_daemon test_daemon.cpp)
    target_link_libraries(test_daemon PRIVATE am_pal am_common Catch2::Catch2WithMain
                                              PkgConfig::LIBSYSTEMD)
    target_compile_definitions(test_daemon PRIVATE
        AM_DAEMON_PATH="$<TARGET_FILE:${AM_DAEMON_TARGET}>"
        AM_AMCTL_PATH="$<TARGET_FILE:amctl>"
        # 1 when it has a browser (QtWebEngine) for songs and sign-in, which the
        # tests of them drive.
        AM_DAEMON_PLAYS_SONGS=$<BOOL:${AM_WITH_QTWEBENGINE}>
        # 1 when it has a player, so it takes a song rather than refuse it.
        AM_DAEMON_BUILT_IN=$<OR:$<BOOL:${AM_WITH_QTWEBENGINE}>,$<BOOL:${AM_WITH_NATIVE_PLAYER}>>)
    add_dependencies(test_daemon ${AM_DAEMON_TARGET} amctl)
    target_include_directories(test_daemon PRIVATE "${PROJECT_SOURCE_DIR}/tools")
    am_enable_warnings(test_daemon)
    # Without QtWebEngine a song can't load, so the test of what
    # follows a song prints AM_TEST_SKIPPED; ctest reports it as Skipped.
    catch_discover_tests(test_daemon DISCOVERY_MODE PRE_TEST
                         PROPERTIES SKIP_REGULAR_EXPRESSION "AM_TEST_SKIPPED")

    # am-ui's connection to the daemon (src/client/), against the real daemon.
    add_executable(test_daemon_link test_daemon_link.cpp)
    target_link_libraries(test_daemon_link PRIVATE am_client_core Catch2::Catch2WithMain)
    target_compile_definitions(test_daemon_link PRIVATE
        AM_DAEMON_PATH="$<TARGET_FILE:${AM_DAEMON_TARGET}>"
        # 1 when it has a player, so it takes a song rather than refuse it.
        AM_DAEMON_BUILT_IN=$<OR:$<BOOL:${AM_WITH_QTWEBENGINE}>,$<BOOL:${AM_WITH_NATIVE_PLAYER}>>)
    add_dependencies(test_daemon_link ${AM_DAEMON_TARGET})
    am_enable_warnings(test_daemon_link)
    catch_discover_tests(test_daemon_link DISCOVERY_MODE PRE_TEST)

    # A few seconds of the soak test (tools/soak/soak.py) against the tone with
    # no sound card, so the script keeps working with the daemon it measures.
    # The real run is hours long and by hand (see the script's own help).
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        # Each smoke test runs under with_runtime_dir.py, which gives it a
        # private $XDG_RUNTIME_DIR, like test_daemon, so the daemon's socket
        # can't clash with a real one. The folder is a new one in the temp
        # folder, not under the build tree: the socket path has to fit in 107
        # bytes, and a build tree in a git worktree is too deep for that.
        set(with_runtime_dir Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/with_runtime_dir.py")

        set(soak_dir "${CMAKE_CURRENT_BINARY_DIR}/soak_smoke")
        add_test(NAME soak_smoke
                 COMMAND ${with_runtime_dir} "${Python3_EXECUTABLE}"
                         "${PROJECT_SOURCE_DIR}/tools/soak/soak.py"
                         --build "$<TARGET_FILE_DIR:${AM_DAEMON_TARGET}>" --hours 0.002
                         --interval 1 --name soak_smoke --out "${soak_dir}/results"
                         -- --no-audio --tone)

        # The daemon end to end (tools/smoke/smoke.py): every amctl command
        # against the tone with no sound card, then a clean stop. The script
        # makes its own private $XDG_RUNTIME_DIR.
        add_test(NAME smoke
                 COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/smoke/smoke.py"
                         --build "$<TARGET_FILE_DIR:${AM_DAEMON_TARGET}>")
        set_tests_properties(smoke PROPERTIES LABELS smoke TIMEOUT 120)
        set_tests_properties(soak_smoke PROPERTIES COST 50)

        # The window relaunch test (tools/relaunch/relaunch.py, the phase 5
        # gate) with 4 windows instead of 50, the tone with no sound card, and
        # the window drawn offscreen like am_ui_opens_and_closes below. The
        # start-up times are reported but not held to the gate's budgets:
        # sanitizer and debug builds are meant to be slow.
        set(relaunch_dir "${CMAKE_CURRENT_BINARY_DIR}/relaunch")
        add_test(NAME relaunch_smoke
                 COMMAND ${with_runtime_dir} "${Python3_EXECUTABLE}"
                         "${PROJECT_SOURCE_DIR}/tools/relaunch/relaunch.py"
                         --build "$<TARGET_FILE_DIR:${AM_DAEMON_TARGET}>" --times 4
                         --name relaunch --out "${relaunch_dir}/results" --no-time-limits
                         -- --no-audio --tone)
        set_tests_properties(relaunch_smoke PROPERTIES
                             COST 50
                             ENVIRONMENT "SDL_VIDEO_DRIVER=offscreen;SDL_RENDER_DRIVER=software;SDL_FRAMEBUFFER_ACCELERATION=0")

        # The real window on a hidden X screen (tools/try_window/try_window.py),
        # where its programs are installed.
        find_program(AM_XVFB Xvfb)
        find_program(AM_XDOTOOL xdotool)
        find_program(AM_IMAGEMAGICK_IMPORT import)
        if(AM_XVFB AND AM_XDOTOOL AND AM_IMAGEMAGICK_IMPORT)
            add_test(NAME try_window
                     COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/try_window/try_window.py"
                             --build "$<TARGET_FILE_DIR:${AM_DAEMON_TARGET}>"
                             --out "${CMAKE_CURRENT_BINARY_DIR}/try_window"
                             "key space" "shot paused")
            set_tests_properties(try_window PROPERTIES LABELS smoke TIMEOUT 120
                                 PASS_REGULAR_EXPRESSION "state: +paused"
                                 FAIL_REGULAR_EXPRESSION "FAIL")
        endif()
    endif()
endif()

# Not a ctest test: saves a dummy secret so you can see it in Seahorse or
# Credential Manager.
add_executable(vault_demo manual/vault_demo.cpp)
target_link_libraries(vault_demo PRIVATE am_pal am_common)
am_enable_warnings(vault_demo)
set_target_properties(vault_demo PROPERTIES RUNTIME_OUTPUT_DIRECTORY manual)

# Not a ctest test: plays a sine through the speakers (see the file).
add_executable(play_sine manual/play_sine.cpp)
target_link_libraries(play_sine PRIVATE am_pal am_common)
am_enable_warnings(play_sine)
set_target_properties(play_sine PROPERTIES RUNTIME_OUTPUT_DIRECTORY manual)

# libFuzzer targets. libFuzzer ships with Clang and supplies its own main(), so
# these can't be Catch2 tests. Use the linux-fuzz preset, which turns this on
# together with ASan/UBSan. ctest only runs a short smoke run of each; the long
# run is a separate command (see the top of fuzz_ipc_framing.cpp and
# fuzz_catalog_parser.cpp).
if(AM_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "AM_BUILD_FUZZERS needs Clang (libFuzzer is part of it)")
    endif()

    foreach(fuzzer fuzz_ipc_framing fuzz_catalog_parser)
        add_executable(${fuzzer} ${fuzzer}.cpp)
        target_link_libraries(${fuzzer} PRIVATE am_common)
        target_compile_options(${fuzzer} PRIVATE -fsanitize=fuzzer)
        target_link_options(${fuzzer} PRIVATE -fsanitize=fuzzer)
        am_enable_warnings(${fuzzer})
    endforeach()
    add_test(NAME fuzz_ipc_framing COMMAND fuzz_ipc_framing -runs=100000)

    # Starts from the saved responses (libFuzzer reads every file in the
    # folder), so it mutates real-looking JSON instead of finding braces by
    # chance. It writes what it finds new into a corpus folder of its own in
    # the build, never into the samples.
    # The parser lives in am_net and simdjson, not in the fuzzer's own file, so
    # they need libFuzzer's coverage counters too, or it mutates blind.
    target_link_libraries(fuzz_catalog_parser PRIVATE am_net)
    target_compile_options(am_net PRIVATE -fsanitize=fuzzer-no-link)
    target_compile_options(simdjson PRIVATE -fsanitize=fuzzer-no-link)
    set(catalog_corpus "${CMAKE_CURRENT_BINARY_DIR}/fuzz_catalog_corpus")
    file(MAKE_DIRECTORY "${catalog_corpus}")
    add_test(NAME fuzz_catalog_parser
             COMMAND fuzz_catalog_parser -runs=100000 "${catalog_corpus}"
                     "${CMAKE_CURRENT_SOURCE_DIR}/data/catalog")

    # The player page's am: lines and the browser's address list. The
    # dictionary holds the contract's words, so the fuzzer gets past "am:"
    # and into the JSON quickly.
    add_executable(fuzz_page_events fuzz_page_events.cpp)
    target_link_libraries(fuzz_page_events PRIVATE am_page_events)
    target_compile_options(fuzz_page_events PRIVATE -fsanitize=fuzzer)
    target_link_options(fuzz_page_events PRIVATE -fsanitize=fuzzer)
    target_compile_options(am_page_events PRIVATE -fsanitize=fuzzer-no-link)
    am_enable_warnings(fuzz_page_events)
    add_test(NAME fuzz_page_events
             COMMAND fuzz_page_events -runs=100000
                     "-dict=${CMAKE_CURRENT_SOURCE_DIR}/data/page_events.dict")

    # The sign-in page's HTTP (#289). The dictionary holds whole header lines, so
    # the fuzzer gets past the request line quickly.
    add_executable(fuzz_sign_in_http fuzz_sign_in_http.cpp)
    target_link_libraries(fuzz_sign_in_http PRIVATE am_common)
    target_compile_options(fuzz_sign_in_http PRIVATE -fsanitize=fuzzer)
    target_link_options(fuzz_sign_in_http PRIVATE -fsanitize=fuzzer)
    am_enable_warnings(fuzz_sign_in_http)
    add_test(NAME fuzz_sign_in_http
             COMMAND fuzz_sign_in_http -runs=100000
                     "-dict=${CMAKE_CURRENT_SOURCE_DIR}/data/sign_in_http.dict")

    # A fetched cover's header checks and, past them, SDL_image's decoder,
    # starting from the pictures in data/covers/. SDL_image gets libFuzzer's
    # coverage counters too; the system's libjpeg and libpng don't.
    add_executable(fuzz_cover_image fuzz_cover_image.cpp
        ${PROJECT_SOURCE_DIR}/src/client/views/cover_art.cpp
        ${PROJECT_SOURCE_DIR}/src/client/views/drawing.cpp)
    target_link_libraries(fuzz_cover_image PRIVATE am_client_covers am_imgui SDL3_image::SDL3_image)
    target_compile_options(fuzz_cover_image PRIVATE -fsanitize=fuzzer)
    target_link_options(fuzz_cover_image PRIVATE -fsanitize=fuzzer)
    get_target_property(sdl_image_target SDL3_image::SDL3_image ALIASED_TARGET)
    target_compile_options(${sdl_image_target} PRIVATE -fsanitize=fuzzer-no-link)
    am_enable_warnings(fuzz_cover_image)
    set(cover_corpus "${CMAKE_CURRENT_BINARY_DIR}/fuzz_cover_corpus")
    file(MAKE_DIRECTORY "${cover_corpus}")
    add_test(NAME fuzz_cover_image
             COMMAND fuzz_cover_image -runs=100000 "${cover_corpus}"
                     "${CMAKE_CURRENT_SOURCE_DIR}/data/covers")
endif()

# The library view drawn by Dear ImGui with no window (see the file), so it
# needs ImGui but not SDL's video. Built from the view's own sources: am-ui is
# a program, not a library.
add_executable(test_library_view test_library_view.cpp test_library_sleeve.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/autoplay_button.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/albums_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/artist_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/cover_tile.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/home_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/library_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/library_sleeve.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/now_playing.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/spectrum.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/volume_input.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/queue_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/search_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/cover_art.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/repeat_button.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/shuffle_button.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/seek_bar.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/auth_chip.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/equalizer_panel.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/settings_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/song_menu.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/song_rows.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/drawing.cpp)
target_link_libraries(test_library_view PRIVATE am_client_core am_client_search am_client_library
                                                am_client_covers am_client_theme am_imgui SDL3_image::SDL3_image
                                                Catch2::Catch2WithMain)
target_compile_definitions(test_library_view PRIVATE
    AM_CATALOG_SAMPLES="${CMAKE_CURRENT_SOURCE_DIR}/data/catalog")
if(WIN32)
    target_link_libraries(test_library_view PRIVATE ws2_32)
endif()
am_enable_warnings(test_library_view)
catch_discover_tests(test_library_view)

# Covers decoded into textures on SDL's software renderer, so no window is
# needed. Built from the view's own sources, like the library view.
add_executable(test_cover_art test_cover_art.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/backdrop.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/cover_art.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/drawing.cpp)
target_link_libraries(test_cover_art PRIVATE am_client_covers am_imgui SDL3_image::SDL3_image
                                             Catch2::Catch2WithMain)
target_compile_definitions(test_cover_art PRIVATE
    AM_COVER_SAMPLES="${CMAKE_CURRENT_SOURCE_DIR}/data/covers"
    AM_WITH_TSAN=$<BOOL:${AM_ENABLE_TSAN}>)
if(WIN32)
    target_link_libraries(test_cover_art PRIVATE ws2_32)
endif()
am_enable_warnings(test_cover_art)
catch_discover_tests(test_cover_art PROPERTIES SKIP_REGULAR_EXPRESSION "AM_TEST_SKIPPED")

# The position bar on its own.
add_executable(test_seek_bar test_seek_bar.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/seek_bar.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/drawing.cpp)
target_link_libraries(test_seek_bar PRIVATE am_client_core am_imgui Catch2::Catch2WithMain)
am_enable_warnings(test_seek_bar)
catch_discover_tests(test_seek_bar)

# The now-playing view, drawn the same way.
add_executable(test_now_playing_view test_now_playing_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/auth_chip.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/now_playing.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/spectrum.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/volume_input.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/cover_art.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/repeat_button.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/shuffle_button.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/seek_bar.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/drawing.cpp)
target_link_libraries(test_now_playing_view PRIVATE am_client_core am_client_covers
                                                    am_client_theme am_imgui
                                                    SDL3_image::SDL3_image Catch2::Catch2WithMain)
if(WIN32)
    target_link_libraries(test_now_playing_view PRIVATE ws2_32)
endif()
am_enable_warnings(test_now_playing_view)
catch_discover_tests(test_now_playing_view)

# The mini player (#672), drawn the same way.
add_executable(test_mini_view test_mini_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/mini_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/now_playing.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/auth_chip.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/spectrum.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/volume_input.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/cover_art.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/repeat_button.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/shuffle_button.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/seek_bar.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/drawing.cpp)
target_link_libraries(test_mini_view PRIVATE am_client_core am_client_covers am_imgui
                                             SDL3_image::SDL3_image Catch2::Catch2WithMain)
if(WIN32)
    target_link_libraries(test_mini_view PRIVATE ws2_32)
endif()
am_enable_warnings(test_mini_view)
catch_discover_tests(test_mini_view)

# The queue pane (#359), drawn the same way.
add_executable(test_queue_view test_queue_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/queue_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/drawing.cpp)
target_link_libraries(test_queue_view PRIVATE am_client_core am_client_search am_client_library
                                              am_imgui Catch2::Catch2WithMain)
if(WIN32)
    target_link_libraries(test_queue_view PRIVATE ws2_32)
endif()
am_enable_warnings(test_queue_view)
catch_discover_tests(test_queue_view)

# The waiting view (#407), drawn the same way.
add_executable(test_waiting_view test_waiting_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/waiting_view.cpp
    ${PROJECT_SOURCE_DIR}/src/client/views/drawing.cpp)
target_link_libraries(test_waiting_view PRIVATE am_client_core am_imgui Catch2::Catch2WithMain)
if(WIN32)
    target_link_libraries(test_waiting_view PRIVATE ws2_32)
endif()
am_enable_warnings(test_waiting_view)
catch_discover_tests(test_waiting_view)

# Opens the app window with SDL's offscreen video driver and software renderer
# (no screen or GPU needed, so it runs in CI), draws a few frames and quits. Under
# linux-asan that also checks start-up and shutdown leak nothing. Without
# SDL_FRAMEBUFFER_ACCELERATION=0 the offscreen driver copies frames out through
# Mesa's EGL, which leaks a little of its own memory and fails that check.
# --name keeps them away from a running player and the real settings (#542), and
# XDG_STATE_HOME from that folder on Linux whatever they do.
add_test(NAME am_ui_opens_and_closes COMMAND am-ui --frames 5 --name am-test-window)
add_test(NAME am_ui_takes_another_vault
         COMMAND am-ui --frames 5 --name am-test-window-vault --vault am-test-no-entry)
# The slash makes a log file name that's refused, so no daemon is left running (#444).
add_test(NAME am_ui_daemon_only_says_what_went_wrong
         COMMAND am-ui --daemon-only --name am-test/refused)
set_tests_properties(am_ui_daemon_only_says_what_went_wrong PROPERTIES
                     PASS_REGULAR_EXPRESSION "couldn't start the daemon: ")
set_tests_properties(am_ui_opens_and_closes am_ui_takes_another_vault PROPERTIES
                     ENVIRONMENT "SDL_VIDEO_DRIVER=offscreen;SDL_RENDER_DRIVER=software;SDL_FRAMEBUFFER_ACCELERATION=0;XDG_STATE_HOME=${CMAKE_CURRENT_BINARY_DIR}/state")

# Asked for help, they say so on standard output and start nothing (#720).
foreach(program ${AM_DAEMON_TARGET} am-ui)
    add_test(NAME ${program}_help COMMAND ${program} --help)
    add_test(NAME ${program}_help_lists_options COMMAND ${program} -h)
    set_tests_properties(${program}_help_lists_options PROPERTIES
                         PASS_REGULAR_EXPRESSION "--vault SERVICE")
endforeach()

# Task Manager names a process by the FileDescription in its exe's version
# resource, and by the file name ("am-ui.exe") when there is none (#356). This
# reads it back from the built exe; src/client/CMakeLists.txt sets the name.
if(WIN32)
    add_test(NAME am_ui_names_itself
             COMMAND powershell -NoProfile -NonInteractive -Command
                     "$d = (Get-Item -LiteralPath '$<TARGET_FILE:am-ui>').VersionInfo.FileDescription; if ($d -ne '$<TARGET_PROPERTY:am-ui,AM_DISPLAY_NAME>') { Write-Output \"FileDescription is '$d'\"; exit 1 }")
endif()

# A release build has to start on a PC without the Visual C++ runtime (#408), so
# its programs mustn't ask for its DLLs. Only where they're linked statically
# (cmake/MsvcRuntime.cmake), so not in a debug build. dumpbin sits next to link.exe.
if(MSVC AND CMAKE_BUILD_TYPE STREQUAL "Release")
    cmake_path(GET CMAKE_LINKER PARENT_PATH am_msvc_bin)
    foreach(program ${AM_DAEMON_TARGET} am-ui amctl amapi)
        add_test(NAME ${program}_needs_no_vc_runtime
                 COMMAND ${CMAKE_COMMAND} "-DDUMPBIN=${am_msvc_bin}/dumpbin.exe"
                         "-DPROGRAM=$<TARGET_FILE:${program}>"
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/needs_no_vc_runtime.cmake")
    endforeach()
endif()

# tools/check_rules/check_rules.py checks the repo rules a compiler can't (no
# OS checks or platform headers outside src/pal/, NOLINTs that say why, test
# files registered here, no secrets tracked, doc paths that exist). CI's rules
# job runs the same; this is so a local ctest run catches a break before a push.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME check_rules_tests
             COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/check_rules/test_check_rules.py")
    add_test(NAME check_rules
             COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/check_rules/check_rules.py" all)
    # The parsing in the CI coverage check (tools/coverage/check_coverage.py).
    add_test(NAME check_coverage_tests
             COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/coverage/test_check_coverage.py")
    # The report the nightly mutation job prints (tools/mutation/mutation_report.py).
    add_test(NAME mutation_report_tests
             COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/mutation/test_mutation_report.py")
    # The CI numbers (tools/ci_report/ci_report.py), on made-up runs.
    add_test(NAME ci_report_tests
             COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/ci_report/test_ci_report.py")
    # Build speedups (cmake/BuildSpeed.cmake): compiler cache, lld and deps reuse.
    add_test(NAME build_speed_tests
             COMMAND Python3::Interpreter -I "${CMAKE_CURRENT_SOURCE_DIR}/test_build_speed.py")
    set_tests_properties(build_speed_tests PROPERTIES ENVIRONMENT "AM_CMAKE=${CMAKE_COMMAND}")
    # How the soak test measures a process tree and judges its numbers.
    add_test(NAME soak_tests
             COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/soak/test_soak.py")
    # Linux runs the same smoke test above, with a socket folder of its own.
    if(WIN32)
        add_test(NAME soak_smoke
                 COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/soak/soak.py"
                         --build "$<TARGET_FILE_DIR:${AM_DAEMON_TARGET}>" --hours 0.002
                         --interval 1 --name soak_smoke
                         --out "${CMAKE_CURRENT_BINARY_DIR}/soak_smoke/results"
                         -- --no-audio --tone)
        set_tests_properties(soak_smoke PROPERTIES TIMEOUT 120)
    endif()
    # What footprint.py makes of memory that's swapped out. It reads /proc.
    if(LINUX)
        add_test(NAME footprint_tests
                 COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/perf/test_footprint.py")
        # Which files clang-tidy checks on a pull request, in a Linux job.
        add_test(NAME tidy_affected_tests
                 COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/tidy/test_affected.py")
    endif()
endif()

# Runs the player page's script under Node with a fake MusicKit and checks the
# am: lines it prints (player_page.test.js), and the browser sign-in page's
# scripts the same way (sign_in_page.test.js). dump_player_page and
# dump_sign_in_page print the pages as the daemon serves them. Without Node 18
# or newer (node:test) the tests aren't added; CI's runners have it. The path
# is resolved through symlinks so a version manager's per-shell link (fnm)
# doesn't go stale in the cache, and a cached path that no longer exists is
# looked up again. dump_web_audio_bridge does the same for both web views'
# audio bridge scripts (src/pal/win32/web_audio_bridge.hpp, #200, and
# src/pal/linux/qt_web_view_script.hpp, #426): web_audio_bridge.test.js runs
# them with fakes. None of those headers uses platform types, so it builds and
# runs everywhere.
foreach(dump dump_player_page dump_sign_in_page dump_web_audio_bridge)
    add_executable(${dump} ${dump}.cpp)
    target_link_libraries(${dump} PRIVATE am_common)
    am_enable_warnings(${dump})
endforeach()
# The daemon's half of seek_pauses.test.js: the page's script runs under Node, and
# the daemon's playback code here, to measure the silence after a seek.
add_executable(seek_driver seek_driver.cpp)
target_link_libraries(seek_driver PRIVATE am_playback)
am_enable_warnings(seek_driver)
# The app's check of a downloaded token, for the token service's tests (tools/token_service/).
add_executable(take_token take_token.cpp)
target_link_libraries(take_token PRIVATE am_net)
am_enable_warnings(take_token)
if(AM_NODE_EXECUTABLE AND NOT EXISTS "${AM_NODE_EXECUTABLE}")
    unset(AM_NODE_EXECUTABLE CACHE)
endif()
find_program(AM_NODE_EXECUTABLE node)
set(am_node_version "")
if(AM_NODE_EXECUTABLE)
    file(REAL_PATH "${AM_NODE_EXECUTABLE}" am_node_path)
    execute_process(COMMAND "${am_node_path}" --version
                    OUTPUT_VARIABLE am_node_version
                    RESULT_VARIABLE am_node_result
                    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(NOT am_node_result EQUAL 0)
        set(am_node_version "")
    endif()
    string(REGEX REPLACE "^v" "" am_node_version "${am_node_version}")
endif()
if(NOT AM_NODE_EXECUTABLE)
    message(STATUS "Node.js not found: the page script tests (player_page_js, seek_pauses_js, sign_in_page_js, web_audio_bridge_js, "
                   "token_service_js) are left out")
elseif(NOT am_node_version MATCHES "^[0-9]+\\." OR am_node_version VERSION_LESS 18)
    message(STATUS "Node.js at ${am_node_path} is version '${am_node_version}', older than 18 "
                   "or unreadable: the page script tests (player_page_js, seek_pauses_js, sign_in_page_js, web_audio_bridge_js, "
                   "token_service_js) are left out")
else()
    add_test(NAME player_page_js
             COMMAND "${am_node_path}" "${CMAKE_CURRENT_SOURCE_DIR}/player_page.test.js"
                     "$<TARGET_FILE:dump_player_page>")
    add_test(NAME seek_pauses_js
             COMMAND "${am_node_path}" "${CMAKE_CURRENT_SOURCE_DIR}/seek_pauses.test.js"
                     "$<TARGET_FILE:dump_player_page>" "$<TARGET_FILE:seek_driver>")
    add_test(NAME web_audio_bridge_js
             COMMAND "${am_node_path}" "${CMAKE_CURRENT_SOURCE_DIR}/web_audio_bridge.test.js"
                     "$<TARGET_FILE:dump_web_audio_bridge>")
    add_test(NAME sign_in_page_js
             COMMAND "${am_node_path}" "${CMAKE_CURRENT_SOURCE_DIR}/sign_in_page.test.js"
                     "$<TARGET_FILE:dump_sign_in_page>")
    add_test(NAME token_service_js
             COMMAND "${am_node_path}" "${PROJECT_SOURCE_DIR}/tools/token_service/worker.test.mjs"
                     "$<TARGET_FILE:take_token>")
endif()

# The complete sign-in, with only Apple faked: the daemon, amctl and the window's
# link against a headless Chromium that sign_in_browser.js drives. Without Node
# or Chromium the tests print AM_TEST_SKIPPED.
if(LINUX AND AM_WITH_QTWEBENGINE)
    set(am_sign_in_node "")
    if(am_node_version VERSION_GREATER_EQUAL 18)
        set(am_sign_in_node "${am_node_path}")
    endif()
    find_program(AM_CHROMIUM_EXECUTABLE NAMES chromium chromium-browser)
    set(am_sign_in_chromium "")
    if(AM_CHROMIUM_EXECUTABLE)
        set(am_sign_in_chromium "${AM_CHROMIUM_EXECUTABLE}")
    endif()
    add_executable(test_sign_in_journeys test_sign_in_journeys.cpp)
    target_link_libraries(test_sign_in_journeys PRIVATE am_client_core Catch2::Catch2WithMain
                                                        PkgConfig::LIBSYSTEMD)
    target_compile_definitions(test_sign_in_journeys PRIVATE
        AM_DAEMON_PATH="$<TARGET_FILE:${AM_DAEMON_TARGET}>"
        AM_AMCTL_PATH="$<TARGET_FILE:amctl>"
        AM_NODE_PATH="${am_sign_in_node}"
        AM_CHROMIUM_PATH="${am_sign_in_chromium}"
        AM_SIGN_IN_BROWSER="${CMAKE_CURRENT_SOURCE_DIR}/sign_in_browser.js")
    add_dependencies(test_sign_in_journeys ${AM_DAEMON_TARGET} amctl)
    am_enable_warnings(test_sign_in_journeys)
    catch_discover_tests(test_sign_in_journeys DISCOVERY_MODE PRE_TEST
                         PROPERTIES SKIP_REGULAR_EXPRESSION "AM_TEST_SKIPPED")
endif()

# On Windows a debug build's failed REQUIRE (Catch2 runs without exceptions, so
# it calls abort()) or STL assert opens a dialog and waits for a click, so the
# test hangs instead of failing (#267). Every program built here links
# src/pal/win32/quiet_crashes.cpp, which sends those to stderr before main().
# Deferred to the end of this file, so it reaches a program added anywhere in
# it.
if(WIN32)
    function(am_link_quiet_crashes)
        get_property(test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
        foreach(target ${test_targets})
            get_target_property(target_type ${target} TYPE)
            if(target_type STREQUAL "EXECUTABLE")
                target_link_libraries(${target} PRIVATE am_pal_quiet_crashes)
            endif()
        endforeach()
    endfunction()
    cmake_language(DEFER CALL am_link_quiet_crashes)
endif()
