# Not ctest tests: the numbers depend on the machine. CI checks them with
# tools/perf/check_budgets.py.

add_executable(ipc_ping_pong ipc_ping_pong.cpp)
target_link_libraries(ipc_ping_pong PRIVATE am_pal am_common)
am_enable_warnings(ipc_ping_pong)

add_executable(audio_render audio_render.cpp)
target_link_libraries(audio_render PRIVATE am_common)
am_enable_warnings(audio_render)

add_executable(spectrum_fft spectrum_fft.cpp)
target_link_libraries(spectrum_fft PRIVATE am_common)
am_enable_warnings(spectrum_fft)

# Replaces global operator new, which sanitizers replace too, so it's left out of those builds.
if(NOT (AM_ENABLE_ASAN OR AM_ENABLE_TSAN))
    add_executable(catalog_parse catalog_parse.cpp)
    target_link_libraries(catalog_parse PRIVATE am_net)
    target_include_directories(catalog_parse PRIVATE "${PROJECT_SOURCE_DIR}/tests")
    target_compile_definitions(catalog_parse PRIVATE
        AM_CATALOG_SAMPLES="${PROJECT_SOURCE_DIR}/tests/data/catalog")
    am_enable_warnings(catalog_parse)
endif()
