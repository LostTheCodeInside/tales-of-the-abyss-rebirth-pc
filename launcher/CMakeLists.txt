# toa_launcher.exe: the game's settings, controls and saves in a window (WebView2), and the button that starts toa.exe
# (launcher.cpp). The page is ui/, copied next to the program as launcher-ui/.
# On macOS the same page and commands are Tales of the Abyss.app (macos/), on Linux toa_launcher (linux/).

# The page's files: each launcher target links again when one of them changes, is added or is removed (the list file
# is rewritten only when the list changes), so its POST_BUILD copies launcher-ui/ again and a build never leaves an
# old page next to the program.
file(GLOB_RECURSE TOA_LAUNCHER_UI_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ui/*")
string(REPLACE ";" "\n" toa_launcher_ui_list "${TOA_LAUNCHER_UI_FILES}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/launcher-ui-files.txt" CONTENT "${toa_launcher_ui_list}\n")
list(APPEND TOA_LAUNCHER_UI_FILES "${CMAKE_CURRENT_BINARY_DIR}/launcher-ui-files.txt")
if(APPLE)
    add_subdirectory(macos)
    return()
endif()
if(UNIX)
    add_subdirectory(linux)
    return()
endif()
FetchContent_MakeAvailable(webview2) # the SDK has no CMakeLists.txt: this only unpacks it (cmake/deps.cmake)

# The version resource and the manifest take the port's version (project() in the top CMakeLists.txt).
configure_file(toa_launcher.rc.in "${CMAKE_CURRENT_BINARY_DIR}/toa_launcher.rc" @ONLY)
configure_file(toa_launcher.manifest.in "${CMAKE_CURRENT_BINARY_DIR}/toa_launcher.manifest" @ONLY)
add_executable(toa_launcher WIN32
    launcher.cpp config.cpp disc.cpp memcard.cpp saves.cpp texpack.cpp update_common.cpp update_win.cpp util.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/toa_launcher.rc"
    # the CVM lookup of the window icon (src/game_icon.h)
    "${CMAKE_SOURCE_DIR}/src/fmv/disc.cpp")
toa_add_icon(toa_launcher 1)
target_include_directories(toa_launcher PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/src" "${webview2_SOURCE_DIR}/build/native/include")
target_compile_definitions(toa_launcher PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
    "TOA_VERSION=\"${CMAKE_PROJECT_VERSION}\"")
target_compile_options(toa_launcher PRIVATE /W4 /utf-8 /EHsc)
# Test mode of the updater (a local test server, a test key, fault hooks): never on in a release build.
option(TOA_UPDATE_TESTING "launcher updater test mode (never for releases)" OFF)
if(TOA_UPDATE_TESTING)
    target_compile_definitions(toa_launcher PRIVATE TOA_UPDATE_TESTING)
endif()
# The static CRT: the launcher starts without the Visual C++ Redistributable, so it can tell when toa.exe does not.
set_target_properties(toa_launcher PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreaded)
# The manifest comes from toa_launcher.rc.in (Per-Monitor V2 DPI, long paths, common controls 6). /DEBUG writes
# toa_launcher.pdb with the function names, for crash stacks; /OPT:REF keeps the release default /DEBUG turns off.
target_link_options(toa_launcher PRIVATE /MANIFEST:NO /DEBUG /OPT:REF)
target_link_libraries(toa_launcher PRIVATE
    "${webview2_SOURCE_DIR}/build/native/x64/WebView2LoaderStatic.lib"
    advapi32 bcrypt crypt32 dwmapi ole32 oleaut32 shell32 shlwapi user32 gdi32 uuid version winhttp)

set_property(TARGET toa_launcher APPEND PROPERTY LINK_DEPENDS ${TOA_LAUNCHER_UI_FILES} "${CMAKE_SOURCE_DIR}/CHANGELOG.md")
add_custom_command(TARGET toa_launcher POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "$<TARGET_FILE_DIR:toa_launcher>/launcher-ui"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/ui" "$<TARGET_FILE_DIR:toa_launcher>/launcher-ui"
    # The page's "What's new" reads CHANGELOG.md from its own folder (ui/js/notes.js).
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_SOURCE_DIR}/CHANGELOG.md" "$<TARGET_FILE_DIR:toa_launcher>/launcher-ui/CHANGELOG.md"
    COMMENT "launcher-ui next to toa_launcher.exe")
