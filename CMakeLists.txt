cmake_minimum_required(VERSION 3.28)
# macOS: the oldest system every Mach-O we build starts on (toa, the launcher, SDL3 and the other fetched libraries
# take it from here). 14.4: the IOP wait path calls os_sync_wait_on_address_with_timeout and os_sync_wake_by_address_*
# (iop_subsystem.cpp). Also the app's LSMinimumSystemVersion. Set before project(), which reads it.
if(CMAKE_HOST_APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 14.4 CACHE STRING "Minimum macOS version")
endif()
# VERSION: the one version of the port (toa_launcher.exe's resources and manifest, the launcher pages, the macOS bundle).
project(TalesOfTheAbyssPC VERSION 0.7.0 LANGUAGES C CXX)
if(APPLE)
    enable_language(OBJC) # SDL3 Cocoa video (.m) calls enable_language(OBJC) in a function scope; must be global
    enable_language(OBJCXX) # the launcher's host (launcher/macos/host.mm)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# No C++ modules here. Scanning for them preprocesses every file again without the precompiled header, which
# about tripled the compile time of the 10k generated files.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# The game builds with MSVC or clang-cl (cmake/toolchain-clang-cl.cmake), or natively on Linux with
# -DTOA_TOOLS_ONLY=OFF (cmake/toolchain-linux-clang.cmake, docs/findings/012-linux.md). Otherwise, e.g. natively on
# Linux by default, only the offline tools build: ps2_recomp and vu1_recomp, which write generated/ (tools/generate.sh).
if(NOT MSVC)
    option(TOA_TOOLS_ONLY "Build only the offline tools (ps2_recomp, vu1_recomp), not the game" ON)
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        # macOS on Apple silicon: the runtime's SSE paths through sse2neon (thirdparty/sse2neon). x86shim/ stands in
        # for <xmmintrin.h>, <smmintrin.h> and friends, so the sources that include them compile unchanged. PRECISE_*:
        # the x86 results of min/max with NaN, of the divide and dot product (the emulated FPU and VU). No
        # SSE2NEON_PRECISE_SQRT: on AArch64 it swaps the exact vsqrtq_f32 (IEEE, honours the FPCR rounding mode like
        # sqrtss) for an rsqrte + Newton estimate that is 1-2 ULP off, which broke SQRT.S/RSQRT.S bit-exactness.
        set(TOA_APPLE_ARM64 ON)
        include_directories(BEFORE SYSTEM "${CMAKE_SOURCE_DIR}/thirdparty/sse2neon/x86shim")
        include_directories(SYSTEM "${CMAKE_SOURCE_DIR}/thirdparty/sse2neon")
        add_compile_definitions(USE_SSE2NEON SSE2NEON_PRECISE_MINMAX=1 SSE2NEON_PRECISE_DIV=1
            SSE2NEON_PRECISE_DP=1)
    else()
        add_compile_options(-msse4.1) # the runtime's SSE4.1 paths; MSVC compiles them without a switch
    endif()
    if(NOT TOA_TOOLS_ONLY)
        # As the Windows build (MSVC, clang-cl): no type-based alias analysis (the runtime and the recompiled code
        # read guest memory through casts), precise floating point without FMA contraction (the emulated FPU and VU
        # produce and test for NaN and infinity; finding 006), no stack protector (/GS-).
        add_compile_options(-fno-strict-aliasing -ffp-contract=off -fno-fast-math -fno-stack-protector)
    endif()
endif()

include(cmake/deps.cmake)

# runtime/: PS2Recomp's recompiler, runtime and IOP, kept in this repository with the Urban Reign port's changes
# (runtime/README.md); its build reads these switches.
set(URBAN_BUILD_RECOMP ON)
# The offline tools: vu1_recomp turns VU1 microprogram images into C++ (generated/vu1, docs/BUILDING.md).
set(URBAN_BUILD_TOOLS ON)
option(TOA_DEBUG_UI "Build the ImGui runtime debugger into toa.exe (F1)" ON)
option(TOA_FORCE_MULTIPLE "Allow the known raylib/WinAPI duplicate symbols on Windows" ON)
set(PS2X_ENABLE_DEBUG_UI ${TOA_DEBUG_UI} CACHE BOOL "" FORCE)
# FFmpeg serves only the libmpeg HLE; the movies go through the emulated IPU.
set(PS2X_ENABLE_FFMPEG OFF CACHE BOOL "" FORCE)
set(PS2X_ENABLE_AGRESSIVE_LOGS OFF CACHE BOOL "" FORCE)
set(PS2X_ENABLE_SCCACHE OFF CACHE BOOL "" FORCE)
# Which release the game is built for (src/region/region.h): USA (SLUS-21386: toa, generated/) or JP (SLPS-25586:
# toa_jp, generated-jp/, written by tools/generate.sh --region jp from disc-jp/). One build folder per release.
set(TOA_REGION "USA" CACHE STRING "Release the game is built for: USA (toa) or JP (toa_jp)")
set_property(CACHE TOA_REGION PROPERTY STRINGS USA JP)
if(TOA_REGION STREQUAL "JP")
    set(TOA_GENERATED_NAME generated-jp)
elseif(TOA_REGION STREQUAL "USA")
    set(TOA_GENERATED_NAME generated)
else()
    message(FATAL_ERROR "TOA_REGION must be USA or JP, not ${TOA_REGION}")
endif()
add_subdirectory(runtime EXCLUDE_FROM_ALL)
# The release's guest addresses and names (src/region/region.h, TOA_REGION), force-included into host code (never into
# generated/). The USA header gives every TOA_A / TOA_S its own argument, so toa is the same program as without it.
function(toa_force_region_header)
    set(header "${CMAKE_SOURCE_DIR}/src/region/region.h")
    foreach(region_target ${ARGN})
        if(TARGET ${region_target})
            if(MSVC)
                target_compile_options(${region_target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/FI${header}>")
            else()
                target_compile_options(${region_target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-include${header}>")
            endif()
            if(TOA_REGION STREQUAL "JP")
                target_compile_definitions(${region_target} PRIVATE TOA_REGION_JP=1)
            endif()
        endif()
    endforeach()
endfunction()
# Guest RAM fast path (recomp/*.toml ram_fast = "fast", ramfast-1211): that generated code needs PS2X_RAMFAST_FAST
# (else it does not compile). The define follows generated/ itself: crt0 (sub_00100008) registers its zero $gp / $sp
# windows only in that mode, so the toml setting stays the only switch.
set(TOA_CRT0_FILE "${CMAKE_SOURCE_DIR}/${TOA_GENERATED_NAME}/sub_00100008_0x100008.cpp")
if(EXISTS "${TOA_CRT0_FILE}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${TOA_CRT0_FILE}")
    file(STRINGS "${TOA_CRT0_FILE}" TOA_RAMFAST_LINE LIMIT_COUNT 1 REGEX "RAMFAST_ZERO_WINDOW")
    if(TOA_RAMFAST_LINE)
        target_compile_definitions(ps2_runtime PUBLIC PS2X_RAMFAST_FAST)
        message(STATUS "generated/ uses ram_fast = fast: PS2X_RAMFAST_FAST on")
    endif()
endif()
# In-between frames for PS2X_FRAME_RATE=120 on PCSX2's GS (docs/findings/021-high-fps.md): gif_interp.cpp, no
# dependencies; gs_pcsx2_backend.cpp feeds the GIF stream through it.
add_subdirectory(src/render/interp EXCLUDE_FROM_ALL)
target_link_libraries(ps2_runtime PRIVATE toa_interp)
# build.bat builds the recompilers on their own: they have to be in this directory's solution for --target to find
# them.
set_target_properties(ps2_recomp vu1_recomp PROPERTIES EXCLUDE_FROM_ALL OFF)
include(cmake/toa_icon.cmake)

# toa_launcher.exe: settings, controls and saves, and the Play button (launcher/). Needs none of the game's code.
# Windows (WebView2), macOS (WKWebView, Tales of the Abyss.app) and, with TOA_LINUX_LAUNCHER=ON, Linux (WebKitGTK:
# needs the GTK 3 and webkit2gtk-4.1 development files; off by default, so toa alone builds without them).
# Before the tools-only return: the launcher builds without the game (macOS: TOA_TOOLS_ONLY defaults to ON).
if(UNIX AND NOT APPLE)
    option(TOA_LINUX_LAUNCHER "Build toa_launcher for Linux (GTK 3 + webkit2gtk-4.1)" OFF)
endif()
if(WIN32 OR APPLE OR TOA_LINUX_LAUNCHER)
    add_subdirectory(launcher)
endif()

if(TOA_TOOLS_ONLY)
    # Of the GS library the runtime needs only its C interface header.
    add_library(pcsx2gs_api INTERFACE)
    target_include_directories(pcsx2gs_api INTERFACE "${CMAKE_SOURCE_DIR}/thirdparty/pcsx2-gs/include")
    target_link_libraries(ps2_runtime PRIVATE pcsx2gs_api)
    toa_force_region_header(ps2_runtime ps2_iop) # with the game: src/CMakeLists.txt
    return()
endif()

# PCSX2's GS as pcsx2gs.dll, loaded by the runtime at start-up (thirdparty/README.md).
if(TOA_APPLE_ARM64)
    # Not on macOS (gs_pcsx2_backend.cpp enables it on Windows and Linux only): the port's own GS
    # (PS2X_GS_RENDERER=nativo). The runtime still includes the C interface header.
    add_library(pcsx2gs_api INTERFACE)
    target_include_directories(pcsx2gs_api INTERFACE "${CMAKE_SOURCE_DIR}/thirdparty/pcsx2-gs/include")
else()
    add_subdirectory(thirdparty/pcsx2-gs EXCLUDE_FROM_ALL)
endif()
target_link_libraries(ps2_runtime PRIVATE pcsx2gs_api)

# The game needs the recompiled code; build.bat writes generated/ before it builds toa. A generated/ written by an older
# version lacks undub_talk_variant.inc (tools/gen_undub_talk.py, USA only). No error for that here: build.bat configures
# first to build the recompilers, which then write it.
if(EXISTS "${CMAKE_SOURCE_DIR}/${TOA_GENERATED_NAME}/register_functions.cpp" AND (TOA_REGION STREQUAL "JP" OR
   EXISTS "${CMAKE_SOURCE_DIR}/${TOA_GENERATED_NAME}/undub_talk_variant.inc"))
    add_subdirectory(src)
else()
    message(STATUS "${TOA_GENERATED_NAME}/ is empty or from an older version: only ps2_recomp can be built until "
                   "build.bat (or tools/generate.sh) has recompiled the game")
    toa_force_region_header(ps2_runtime ps2_iop) # with the game: src/CMakeLists.txt
endif()
