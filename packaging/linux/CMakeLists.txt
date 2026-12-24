# The .desktop file is named after the app id am-ui sets, so desktops give its window the right
# icon.

include(GNUInstallDirs)

install(TARGETS ${AM_DAEMON_TARGET} am-ui RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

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
