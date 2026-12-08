# toa_launcher for Linux (host.cpp): the same page (../ui, copied next to it as launcher-ui/) and commands as
# toa_launcher.exe and the macOS app, in a WebKitGTK view. Links the system's GTK 3 and webkit2gtk-4.1.
find_package(PkgConfig REQUIRED)
pkg_check_modules(TOA_WEBKITGTK REQUIRED IMPORTED_TARGET gtk+-3.0 webkit2gtk-4.1)

add_executable(toa_launcher
    host.cpp ../macos/util_posix.cpp ../config.cpp ../disc.cpp ../memcard.cpp ../saves.cpp ../texpack.cpp)
target_include_directories(toa_launcher PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${CMAKE_SOURCE_DIR}/src")
target_compile_options(toa_launcher PRIVATE -Wall -Wextra)
target_compile_definitions(toa_launcher PRIVATE "TOA_VERSION=\"${CMAKE_PROJECT_VERSION}\"")
target_link_libraries(toa_launcher PRIVATE PkgConfig::TOA_WEBKITGTK ${CMAKE_DL_LIBS})

set_property(TARGET toa_launcher APPEND PROPERTY LINK_DEPENDS ${TOA_LAUNCHER_UI_FILES})
add_custom_command(TARGET toa_launcher POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "$<TARGET_FILE_DIR:toa_launcher>/launcher-ui"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/../ui" "$<TARGET_FILE_DIR:toa_launcher>/launcher-ui"
    COMMENT "launcher-ui next to toa_launcher")
