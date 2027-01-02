# The .desktop file is named after the app id am-ui sets, so desktops give its window the right
# icon.

include(GNUInstallDirs)

install(TARGETS ${AM_DAEMON_TARGET} am-ui amctl RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

string(SUBSTRING "${AM_APP_NAME}" 0 1 first)
string(SUBSTRING "${AM_APP_NAME}" 1 -1 rest)
string(TOUPPER "${first}" first)
set(AM_DISPLAY_NAME "${first}${rest}")

foreach(size 16 22 24 32 48 64 128 256)
    install(FILES icons/${size}.png
            DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${size}x${size}/apps
            RENAME ${AM_APP_NAME}.png)
endforeach()

set(desktop_out "${CMAKE_CURRENT_BINARY_DIR}/${AM_APP_NAME}.desktop")
# ${...} is filled in now, \${...} at install time.
install(CODE "
    set(bin \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\")
    set(AM_APP_NAME \"${AM_APP_NAME}\")
    set(AM_DISPLAY_NAME \"${AM_DISPLAY_NAME}\")
    set(AM_UI_PATH \"\${bin}/$<TARGET_FILE_NAME:am-ui>\")
    configure_file(\"${CMAKE_CURRENT_SOURCE_DIR}/app.desktop.in\" \"${desktop_out}\" @ONLY)
    file(INSTALL \"${desktop_out}\"
         DESTINATION \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/applications\")
")

# THIRD_PARTY_NOTICES.txt: the license of everything built into the programs,
# for a package to ship (PKGBUILD). A new library needs a line here; a license
# that moved stops the configure. licenses/ has the texts the sources only name.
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

# For a license that is only a comment in a source file: from `begin` up to `end`.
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

foreach(library SDL3 SDL3_image imgui simdjson)
    FetchContent_GetProperties(${library} SOURCE_DIR ${library}_dir)
endforeach()
set(fonts "${PROJECT_SOURCE_DIR}/src/client/fonts")
set(licenses "${CMAKE_CURRENT_SOURCE_DIR}/licenses")
am_add_notice("SDL" "${SDL3_dir}/LICENSE.txt")
am_add_notice("HIDAPI (part of SDL)" "${SDL3_dir}/src/hidapi/LICENSE-orig.txt")
am_add_notice("yuv2rgb (part of SDL)" "${SDL3_dir}/src/video/yuv2rgb/LICENSE")
am_add_notice_from_comment("X11 key names (part of SDL)"
    "${SDL3_dir}/src/events/imKStoUCS.c" "Copyright" "*/")
am_add_notice_from_comment("X11 monitor names (part of SDL)"
    "${SDL3_dir}/src/video/x11/edid-parse.c" "Copyright" "*/")
am_add_notice_from_comment("X11 desktop settings (part of SDL)"
    "${SDL3_dir}/src/video/x11/xsettings-client.c" "Copyright" "*/")
am_add_notice_from_comment("xdg-user-dirs (part of SDL)"
    "${SDL3_dir}/src/filesystem/unix/SDL_sysfilesystem.c" "Copyright (c) 2007 Red Hat" "*/")
file(GLOB protocols "${SDL3_dir}/wayland-protocols/*.xml")
foreach(protocol ${protocols})
    file(READ "${protocol}" text)
    if(text MATCHES "<copyright>") # pointer-gestures has none.
        get_filename_component(name "${protocol}" NAME_WE)
        am_add_notice_from_comment("Wayland protocol ${name} (part of SDL)"
            "${protocol}" "Copyright" "</copyright>")
    endif()
endforeach()
am_add_notice("SDL_image" "${SDL3_image_dir}/LICENSE.txt")
am_add_notice("Dear ImGui" "${imgui_dir}/LICENSE.txt")
am_add_notice("ProggyClean (part of Dear ImGui)
Copyright (c) 2004, 2005 Tristan Grimmer" "${licenses}/MIT.txt")
am_add_notice("ProggyForever (part of Dear ImGui)
Copyright (c) 2026 Disco Hello, Copyright (c) 2019, 2023 Tristan Grimmer" "${licenses}/MIT.txt")
am_add_notice("simdjson, under the MIT License" "${simdjson_dir}/LICENSE-MIT")
am_add_notice_from_comment("CPU detection from PyTorch (part of simdjson)"
    "${simdjson_dir}/src/internal/isadetection.h" "Copyright" "*/")
am_add_notice("Grisu2 number printing (part of simdjson)
Copyright (c) 2009 Florian Loitsch" "${licenses}/MIT.txt")
# The library is the system's, but code in its headers is built into the daemon.
am_add_notice("PipeWire (code from its headers)
Copyright (c) 2018 Wim Taymans" "${licenses}/MIT.txt")
FetchContent_GetProperties(freetype SOURCE_DIR freetype_dir)
if(freetype_dir) # Only when the system has none (src/client/CMakeLists.txt).
    am_add_notice("FreeType, under the FreeType License" "${freetype_dir}/docs/FTL.TXT")
endif()
am_add_notice("Atkinson Hyperlegible" "${fonts}/AtkinsonHyperlegible-OFL.txt")
am_add_notice("Instrument Serif" "${fonts}/InstrumentSerif-OFL.txt")
am_add_notice("Noto Sans and Noto Serif" "${fonts}/Noto-OFL.txt")
am_add_notice("Twemoji" "${fonts}/Twemoji-LICENSE.txt")
am_add_notice("Apache License 2.0, for Twemoji's font" "${licenses}/Apache-2.0.txt")
if(AM_WITH_QTWEBENGINE)
    file(APPEND "${notices_file}" "
${AM_DISPLAY_NAME} uses Qt, including Qt WebEngine, under the GNU Lesser General Public
License, version 3. Qt is Copyright (C) The Qt Company Ltd. and other contributors. It isn't
part of ${AM_DISPLAY_NAME}: it's a shared library from your system, and you can replace it with
your own build. The LGPL 3 and the GPL 3, which it builds on, follow.
")
    am_add_notice("GNU Lesser General Public License, version 3" "${licenses}/LGPL-3.0.txt")
    am_add_notice("GNU General Public License, version 3" "${licenses}/GPL-3.0.txt")
endif()

if(AM_WITH_NATIVE_PLAYER)
    # The header is built into the daemon. Its repository has no license file: it names Chromium's.
    am_add_notice("Widevine CDM interface headers, from Chromium, under the BSD 3-Clause License"
        "${licenses}/Chromium-BSD-3-Clause.txt")
    file(APPEND "${notices_file}" "
${AM_DISPLAY_NAME} uses FFmpeg's libraries libavformat, libavcodec, libavutil and
libswresample. They aren't part of ${AM_DISPLAY_NAME}: they're shared libraries from your
system, and you can replace them with your own build. FFmpeg is under the GNU Lesser General
Public License, version 2.1 or later, or the GNU General Public License where your system's
build includes GPL parts. The LGPL 3 and the GPL 3 follow.
")
    am_add_notice("GNU Lesser General Public License, version 3" "${licenses}/LGPL-3.0.txt")
    am_add_notice("GNU General Public License, version 3" "${licenses}/GPL-3.0.txt")
endif()

# The PKGBUILD's version is the project's, or a beta of it (0.1.0beta1).
file(STRINGS PKGBUILD pkgver REGEX "^pkgver=")
string(REGEX REPLACE "beta[0-9]+$" "" release "${pkgver}")
if(NOT release STREQUAL "pkgver=${PROJECT_VERSION}")
    message(FATAL_ERROR "packaging/linux/PKGBUILD has ${pkgver}, but the version is ${PROJECT_VERSION}")
endif()
