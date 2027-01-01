# The programs share a folder because the daemon starts am-ui from next to itself. Installs per
# user, without admin rights.

string(SUBSTRING "${AM_APP_NAME}" 0 1 first)
string(SUBSTRING "${AM_APP_NAME}" 1 -1 rest)
string(TOUPPER "${first}" first)
set(AM_DISPLAY_NAME "${first}${rest}")
# The same as app_user_model_id.hpp's kAppUserModelId.
set(AM_APP_USER_MODEL_ID "${AM_APP_NAME}.app")

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT AND DEFINED ENV{LOCALAPPDATA})
    file(TO_CMAKE_PATH "$ENV{LOCALAPPDATA}/Programs/${AM_DISPLAY_NAME}" default_prefix)
    set(CMAKE_INSTALL_PREFIX "${default_prefix}" CACHE PATH "Where cmake --install puts Scratter"
        FORCE)
endif()

if(DEFINED ENV{APPDATA})
    file(TO_CMAKE_PATH "$ENV{APPDATA}/Microsoft/Windows/Start Menu/Programs" default_start_menu)
else()
    set(default_start_menu "")
endif()
set(AM_START_MENU_DIR "${default_start_menu}" CACHE PATH
    "Folder cmake --install puts the Scratter shortcut in; empty for no shortcut")

install(TARGETS ${AM_DAEMON_TARGET} am-ui RUNTIME DESTINATION .)

if(AM_START_MENU_DIR)
    # ${...} is filled in now, \${...} at install time.
    install(CODE "
        file(TO_NATIVE_PATH \"\${CMAKE_INSTALL_PREFIX}/$<TARGET_FILE_NAME:am-ui>\" target)
        file(TO_NATIVE_PATH \"${AM_START_MENU_DIR}/${AM_DISPLAY_NAME}.lnk\" shortcut)
        message(STATUS \"Shortcut: \${shortcut}\")
        execute_process(
            COMMAND powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass
                    -File \"${CMAKE_CURRENT_SOURCE_DIR}/make-shortcut.ps1\"
                    -Shortcut \"\${shortcut}\" -Target \"\${target}\"
                    -Description \"${AM_DISPLAY_NAME}, an Apple Music player\"
                    -AppUserModelId \"${AM_APP_USER_MODEL_ID}\"
            RESULT_VARIABLE failed)
        if(failed)
            message(FATAL_ERROR \"Couldn't create the Start Menu shortcut \${shortcut}\")
        endif()
    ")
endif()

# A new library needs a line here. ../linux/licenses/ has the texts the sources only name.
include(FetchContent)
set(notices_file "${CMAKE_CURRENT_BINARY_DIR}/THIRD_PARTY_NOTICES.txt")
file(WRITE "${notices_file}" "${AM_DISPLAY_NAME} is built with the software and fonts below.\n")

function(am_add_notice_text name text)
    string(REPEAT "=" 78 rule)
    file(APPEND "${notices_file}" "\n${rule}\n${name}\n${rule}\n\n${text}\n")
endfunction()

function(am_add_notice name file)
    if(NOT EXISTS "${file}")
        message(FATAL_ERROR "No license for ${name} at ${file}")
    endif()
    file(READ "${file}" text)
    am_add_notice_text("${name}" "${text}")
endfunction()

# For a license that is only part of a file: from `begin` up to `end`.
function(am_add_notice_from_comment name file begin end)
    file(READ "${file}" text)
    string(FIND "${text}" "${begin}" start)
    if(start EQUAL -1)
        message(FATAL_ERROR "No license for ${name} in ${file}")
    endif()
    string(SUBSTRING "${text}" ${start} -1 text)
    string(FIND "${text}" "${end}" length)
    string(SUBSTRING "${text}" 0 ${length} text)
    am_add_notice_text("${name}" "${text}")
endfunction()

foreach(library SDL3 SDL3_image imgui freetype nghttp2 zlib curl simdjson webview2_sdk)
    FetchContent_GetProperties(${library} SOURCE_DIR ${library}_dir)
endforeach()
set(fonts "${PROJECT_SOURCE_DIR}/src/client/fonts")
set(licenses "${PROJECT_SOURCE_DIR}/packaging/linux/licenses")
am_add_notice("SDL" "${SDL3_dir}/LICENSE.txt")
am_add_notice("HIDAPI (part of SDL)" "${SDL3_dir}/src/hidapi/LICENSE-orig.txt")
am_add_notice("yuv2rgb (part of SDL)" "${SDL3_dir}/src/video/yuv2rgb/LICENSE")
am_add_notice("SDL_image" "${SDL3_image_dir}/LICENSE.txt")
am_add_notice("Dear ImGui" "${imgui_dir}/LICENSE.txt")
am_add_notice("ProggyClean and ProggyForever (part of Dear ImGui)"
    "${licenses}/Proggy-fonts.txt")
am_add_notice("FreeType, under the FreeType License" "${freetype_dir}/docs/FTL.TXT")
# Its BDF and PCF drivers have their own licenses (FreeType's LICENSE.TXT).
am_add_notice_from_comment("BDF driver (part of FreeType)"
    "${freetype_dir}/src/bdf/README" "Copyright" "Credits")
am_add_notice_from_comment("PCF driver (part of FreeType)"
    "${freetype_dir}/src/pcf/README" "Copyright" "Credits")
am_add_notice_from_comment("PCF bit and byte order functions (part of FreeType)"
    "${freetype_dir}/src/pcf/pcfutil.c" "Copyright" "*/")
am_add_notice_from_comment("Hash functions from the BDF driver (part of FreeType)"
    "${freetype_dir}/src/base/fthash.c" "Copyright" "*/")
am_add_notice("nghttp2" "${nghttp2_dir}/COPYING")
am_add_notice("zlib" "${zlib_dir}/LICENSE")
am_add_notice("curl" "${curl_dir}/COPYING")
am_add_notice("simdjson, under the MIT License" "${simdjson_dir}/LICENSE-MIT")
am_add_notice_from_comment("CPU detection from PyTorch (part of simdjson)"
    "${simdjson_dir}/src/internal/isadetection.h" "Copyright" "*/")
am_add_notice("Grisu2 number printing (part of simdjson)
Copyright (c) 2009 Florian Loitsch" "${licenses}/MIT.txt")
am_add_notice("Microsoft WebView2 SDK" "${webview2_sdk_dir}/LICENSE.txt")
am_add_notice("Microsoft WebView2 SDK, third-party notices" "${webview2_sdk_dir}/NOTICE.txt")
am_add_notice("Atkinson Hyperlegible" "${fonts}/AtkinsonHyperlegible-OFL.txt")
am_add_notice("Instrument Serif" "${fonts}/InstrumentSerif-OFL.txt")
am_add_notice("Noto Sans and Noto Serif" "${fonts}/Noto-OFL.txt")
am_add_notice("Twemoji" "${fonts}/Twemoji-LICENSE.txt")
am_add_notice("Apache License 2.0, for Twemoji's font" "${licenses}/Apache-2.0.txt")

# Release only, since debug needs Visual Studio's runtime.
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    find_program(AM_ISCC ISCC
        PATHS "$ENV{LOCALAPPDATA}/Programs/Inno Setup 6" "$ENV{ProgramFiles\(x86\)}/Inno Setup 6"
        DOC "Inno Setup's compiler, for the installer target")
    if(AM_ISCC)
        add_custom_target(installer
            COMMAND "${AM_ISCC}" /Qp
                    "/DAppName=${AM_DISPLAY_NAME}"
                    "/DAppVersion=${PROJECT_VERSION}"
                    "/DAppUserModelId=${AM_APP_USER_MODEL_ID}"
                    "/DDataName=${AM_APP_NAME}"
                    "/DDaemonName=$<TARGET_FILE_NAME:${AM_DAEMON_TARGET}>"
                    "/DDaemonFile=$<SHELL_PATH:$<TARGET_FILE:${AM_DAEMON_TARGET}>>"
                    "/DUiName=$<TARGET_FILE_NAME:am-ui>"
                    "/DUiFile=$<SHELL_PATH:$<TARGET_FILE:am-ui>>"
                    "/DIconFile=$<SHELL_PATH:${CMAKE_CURRENT_SOURCE_DIR}/scratter.ico>"
                    "/DSourceDir=$<SHELL_PATH:${PROJECT_SOURCE_DIR}>"
                    "/DNoticesFile=$<SHELL_PATH:${notices_file}>"
                    "/DOutputDir=$<SHELL_PATH:${PROJECT_BINARY_DIR}>"
                    "$<SHELL_PATH:${CMAKE_CURRENT_SOURCE_DIR}/installer.iss>"
            DEPENDS ${AM_DAEMON_TARGET} am-ui installer.iss
            VERBATIM
            USES_TERMINAL)
    else()
        message(STATUS "No Inno Setup 6, so no installer target")
    endif()
endif()
