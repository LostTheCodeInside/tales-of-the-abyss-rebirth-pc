# The native movie player's core (docs/findings/010-fmv-native.md), shared by toa (src/fmv/CMakeLists.txt) and the
# local test tool (fmv-native/tool): libmpeg2 0.5.1 (pinned in cmake/deps.cmake), built from its
# portable C sources with the config.h next to this file, and the player, which needs nothing of the runtime.
include(FetchContent)
FetchContent_MakeAvailable(libmpeg2) # no CMakeLists.txt in the archive: only unpacked
set(toa_fmv_dir "${CMAKE_CURRENT_LIST_DIR}")

add_library(toa_libmpeg2 STATIC
    "${libmpeg2_SOURCE_DIR}/libmpeg2/alloc.c"
    "${libmpeg2_SOURCE_DIR}/libmpeg2/cpu_accel.c"
    "${libmpeg2_SOURCE_DIR}/libmpeg2/cpu_state.c"
    "${libmpeg2_SOURCE_DIR}/libmpeg2/decode.c"
    "${libmpeg2_SOURCE_DIR}/libmpeg2/header.c"
    "${libmpeg2_SOURCE_DIR}/libmpeg2/idct.c"
    "${libmpeg2_SOURCE_DIR}/libmpeg2/motion_comp.c"
    "${libmpeg2_SOURCE_DIR}/libmpeg2/slice.c")
target_include_directories(toa_libmpeg2
    PRIVATE "${toa_fmv_dir}/libmpeg2"
    PUBLIC "${libmpeg2_SOURCE_DIR}/include")
set_target_properties(toa_libmpeg2 PROPERTIES UNITY_BUILD OFF)
if(MSVC)
    target_compile_options(toa_libmpeg2 PRIVATE /W0)
else()
    target_compile_options(toa_libmpeg2 PRIVATE -w)
endif()

find_package(Threads REQUIRED)
add_library(toa_fmv_core STATIC
    "${toa_fmv_dir}/adx.cpp"
    "${toa_fmv_dir}/bars.cpp"
    "${toa_fmv_dir}/disc.cpp"
    "${toa_fmv_dir}/player.cpp"
    "${toa_fmv_dir}/sfd.cpp"
    "${toa_fmv_dir}/video.cpp")
target_include_directories(toa_fmv_core PUBLIC "${toa_fmv_dir}/..") # #include "fmv/player.h"
target_link_libraries(toa_fmv_core PRIVATE toa_libmpeg2 PUBLIC Threads::Threads)
target_compile_features(toa_fmv_core PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(toa_fmv_core PRIVATE /W3 /utf-8)
else()
    target_compile_options(toa_fmv_core PRIVATE -Wall -Wextra)
endif()
