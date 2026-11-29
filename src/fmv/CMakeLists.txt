# Native playback of the game's Sofdec movies (docs/findings/010-fmv-native.md): the player's core (fmv_core.cmake,
# also built by the local test tool) and the wrappers of the SFD overlay's mwPly* entries, with the movies' sound on a
# raylib stream of its own.
include("${CMAKE_CURRENT_LIST_DIR}/fmv_core.cmake")

add_library(toa_fmv STATIC sofdec.cpp audio_out.cpp)
target_link_libraries(toa_fmv PUBLIC toa_fmv_core PRIVATE ps2_runtime)
if(MSVC)
    target_compile_options(toa_fmv PRIVATE /fp:precise /W3 /utf-8)
    target_compile_definitions(toa_fmv PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
