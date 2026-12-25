# What `cmake --install` puts in place on Windows so Scratter starts like a
# normal app (issue #97; Linux's version is packaging/linux, from #41):
#
#   <prefix>\scratterd.exe, <prefix>\am-ui.exe    the two programs, side by side
#   <Start Menu>\Programs\Scratter.lnk            the shortcut, with am-ui.exe's icon
#
# The programs share one folder because the daemon starts the window from next
# to itself (AM_UI_NAME, launch_ui()). SDL3 is linked in statically, and so is
# the C++ runtime in a release build (cmake/MsvcRuntime.cmake), so they need
# nothing but Windows. A debug build needs Visual Studio's debug runtime.
#
# The default prefix is %LOCALAPPDATA%\Programs\Scratter, the per-user programs
# folder Windows itself suggests (FOLDERID_UserProgramFiles), so installing
# needs no admin rights. `cmake --install <build> --prefix <folder>` puts it
# anywhere else.
#
# The shortcut carries an AppUserModelID, and both programs set the same one on
# themselves (src/pal/win32/app_user_model_id.hpp). That is how Windows finds the
# name and icon for the media flyout ("Scratter", not "Unknown app") and keeps
# the window grouped with the shortcut on the taskbar. Run `cmake --install`
# again to rewrite a shortcut made before this.
#
# Nothing here uninstalls. Delete the folder and the shortcut by hand, or use the
# installer (the end of this file), which does.

# "scratter" -> "Scratter", the name people see in the Start Menu (the same as
# packaging/linux).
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
    # This code runs at install time. ${...} is filled in now, \${...} at
    # install time, so the shortcut points wherever --prefix put am-ui.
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

# THIRD_PARTY_NOTICES.txt: the license of everything built into the two
# programs, for the installer to ship next to them. It's put together from the
# sources being built, so it can't fall behind a version bump. A new library
# needs a line here; a license file that moved stops the configure.
include(FetchContent)
set(notices "${AM_DISPLAY_NAME} is built with the software and fonts below.\n")
function(am_add_notice name file)
    if(NOT EXISTS "${file}")
        message(FATAL_ERROR "No license for ${name} at ${file}")
    endif()
    file(READ "${file}" text)
    string(REPEAT "=" 78 rule)
    set(notices "${notices}\n${rule}\n${name}\n${rule}\n\n${text}\n" PARENT_SCOPE)
endfunction()

foreach(library SDL3 SDL3_image imgui freetype nghttp2 curl simdjson webview2_sdk)
    FetchContent_GetProperties(${library} SOURCE_DIR ${library}_dir)
endforeach()
set(fonts "${PROJECT_SOURCE_DIR}/src/client/fonts")
am_add_notice("SDL" "${SDL3_dir}/LICENSE.txt")
am_add_notice("HIDAPI (part of SDL)" "${SDL3_dir}/src/hidapi/LICENSE-orig.txt")
am_add_notice("yuv2rgb (part of SDL)" "${SDL3_dir}/src/video/yuv2rgb/LICENSE")
am_add_notice("SDL_image" "${SDL3_image_dir}/LICENSE.txt")
am_add_notice("Dear ImGui" "${imgui_dir}/LICENSE.txt")
am_add_notice("ProggyClean and ProggyForever (part of Dear ImGui)"
    "${PROJECT_SOURCE_DIR}/packaging/linux/licenses/Proggy-fonts.txt")
am_add_notice("FreeType, under the FreeType License" "${freetype_dir}/docs/FTL.TXT")
am_add_notice("nghttp2" "${nghttp2_dir}/COPYING")
am_add_notice("curl" "${curl_dir}/COPYING")
am_add_notice("simdjson, under the MIT License" "${simdjson_dir}/LICENSE-MIT")
am_add_notice("Microsoft WebView2 SDK" "${webview2_sdk_dir}/LICENSE.txt")
am_add_notice("Microsoft WebView2 SDK, third-party notices" "${webview2_sdk_dir}/NOTICE.txt")
am_add_notice("Atkinson Hyperlegible" "${fonts}/AtkinsonHyperlegible-OFL.txt")
am_add_notice("Instrument Serif" "${fonts}/InstrumentSerif-OFL.txt")
am_add_notice("Noto Sans and Noto Serif" "${fonts}/Noto-OFL.txt")
am_add_notice("Twemoji" "${fonts}/Twemoji-LICENSE.txt")
set(notices_file "${CMAKE_CURRENT_BINARY_DIR}/THIRD_PARTY_NOTICES.txt")
file(WRITE "${notices_file}" "${notices}")

# `cmake --build <build> --target installer` makes
# <build>\ScratterSetup.exe (installer.iss) with Inno Setup 6, which
# is only a build tool: `winget install JRSoftware.InnoSetup`. Release only,
# since a debug build needs Visual Studio's debug runtime, and not with CEF,
# whose files the installer doesn't carry.
if(CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT AM_WITH_CEF)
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
