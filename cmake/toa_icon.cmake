# The executables' own icon: resources/toa.ico, drawn by tools/make_toa_ico.py (a fonstone in a ring of the seven
# fonons; an original mark, no game art). While the game runs, the window and taskbar show a picture read from the
# player's own disc instead (src/game_icon.h); this icon is what the files show and what stays when there is no disc.
#
#   toa_add_icon(<target> <resource name>)   adds "<name> ICON <file>" as an extra .rc of the target (Windows only)
#
# toa_launcher uses id 1 (launcher.cpp loads it for the window and the taskbar); toa uses GLFW_ICON, the name GLFW
# looks up for the game window class (raylib's window).
option(TOA_ICON "Embed resources/toa.ico in toa.exe and toa_launcher.exe" ON)
set(TOA_ICON_FILE "${CMAKE_SOURCE_DIR}/resources/toa.ico" CACHE FILEPATH "Icon file (.ico) for toa.exe and toa_launcher.exe")

function(toa_add_icon target resource)
    if(NOT WIN32 OR NOT TOA_ICON)
        return()
    endif()
    if(NOT EXISTS "${TOA_ICON_FILE}")
        message(STATUS "${target}: no icon (${TOA_ICON_FILE} does not exist)")
        return()
    endif()
    set(rc "${CMAKE_CURRENT_BINARY_DIR}/${target}_icon.rc")
    file(CONFIGURE OUTPUT "${rc}" CONTENT "${resource} ICON \"${TOA_ICON_FILE}\"\n" @ONLY NEWLINE_STYLE UNIX)
    set_source_files_properties("${rc}" PROPERTIES OBJECT_DEPENDS "${TOA_ICON_FILE}")
    target_sources(${target} PRIVATE "${rc}")
    message(STATUS "${target}: icon ${TOA_ICON_FILE}")
endfunction()
