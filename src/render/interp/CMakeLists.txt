# In-between frames for high frame rates on the PCSX2 GS path (docs/findings/021-high-fps.md, approach A):
# toa_interp (gif_interp.cpp, no dependencies) and, on Linux, gif_interp_replay (a PS2X_GIF_DUMP file through
# libpcsx2gs.so, plainly or through the module; M1's two-pass test).
#
# Standalone (Linux build host):
#   sh tools/locked.sh -l interp cmake -S src/render/interp -B ~/toa/build-interp -G Ninja -DCMAKE_BUILD_TYPE=Release
#   sh tools/locked.sh -l interp cmake --build ~/toa/build-interp -j 2
cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(toa_interp CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()
get_filename_component(TOA_INTERP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)

add_library(toa_interp STATIC gif_interp.cpp)
target_include_directories(toa_interp PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(toa_interp PRIVATE /W4 /utf-8)
else()
    target_compile_options(toa_interp PRIVATE -Wall -Wextra)
endif()

add_executable(gs_state_regs tools/gs_state_regs.cpp)
target_include_directories(gs_state_regs PRIVATE "${TOA_INTERP_ROOT}/runtime/ps2xRuntime/include")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(X11 QUIET)
    if(X11_FOUND)
        add_executable(gif_interp_replay tools/gif_interp_replay.cpp)
        target_include_directories(gif_interp_replay PRIVATE "${TOA_INTERP_ROOT}/thirdparty/pcsx2-gs/include" ${X11_INCLUDE_DIR})
        target_link_libraries(gif_interp_replay PRIVATE toa_interp ${X11_LIBRARIES} ${CMAKE_DL_LIBS})
        target_compile_options(gif_interp_replay PRIVATE -Wall)
    endif()
endif()
