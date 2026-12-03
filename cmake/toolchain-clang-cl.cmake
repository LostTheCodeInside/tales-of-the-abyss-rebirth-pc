# Cross-compiles toa.exe for Windows x64 on Linux with LLVM's clang-cl and lld-link, against the MSVC CRT and the
# Windows SDK as xwin lays them out (`xwin --accept-license splat --output <dir>`). Used by tools/remote_build.py:
#
#   cmake -S . -B build-clang -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-clang-cl.cmake
#         [-DTOA_LLVM_ROOT=<llvm>] [-DTOA_XWIN_ROOT=<xwin>]
#
# The defaults are an official LLVM release unpacked in ~/toolchains and xwin's output in ~/toolchains/xwin.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_VERSION 10.0)
set(CMAKE_SYSTEM_PROCESSOR AMD64)

set(TOA_LLVM_ROOT "$ENV{HOME}/toolchains/LLVM-23.1.3-Linux-X64" CACHE PATH "LLVM release with clang-cl and lld-link")
set(TOA_XWIN_ROOT "$ENV{HOME}/toolchains/xwin" CACHE PATH "xwin splat output: the MSVC CRT and the Windows SDK")
# try_compile projects only see variables passed on; they build Release, as xwin leaves out the debug CRT.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES TOA_LLVM_ROOT TOA_XWIN_ROOT)
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)

set(CMAKE_C_COMPILER "${TOA_LLVM_ROOT}/bin/clang-cl")
set(CMAKE_CXX_COMPILER "${TOA_LLVM_ROOT}/bin/clang-cl")
set(CMAKE_LINKER "${TOA_LLVM_ROOT}/bin/lld-link")
set(CMAKE_AR "${TOA_LLVM_ROOT}/bin/llvm-lib")
set(CMAKE_RC_COMPILER "${TOA_LLVM_ROOT}/bin/llvm-rc")
set(CMAKE_MT "${TOA_LLVM_ROOT}/bin/llvm-mt")
set(CMAKE_C_COMPILER_TARGET x86_64-pc-windows-msvc)
set(CMAKE_CXX_COMPILER_TARGET x86_64-pc-windows-msvc)

# MSVC accepts SSE4.1 intrinsics without an /arch switch; clang needs the target feature (the runtime and PCSX2's GS
# use SSE4.1, which the GS requires of the CPU anyway). No FMA contraction, as with MSVC's /fp:precise on x64.
set(_toa_compile_flags
    -msse4.1
    /clang:-ffp-contract=off
    "/imsvc${TOA_XWIN_ROOT}/crt/include"
    "/imsvc${TOA_XWIN_ROOT}/sdk/include/ucrt"
    "/imsvc${TOA_XWIN_ROOT}/sdk/include/um"
    "/imsvc${TOA_XWIN_ROOT}/sdk/include/shared"
    "/imsvc${TOA_XWIN_ROOT}/sdk/include/winrt")
# /pdbaltpath: the program names its .pdb by file name only, not by the build machine's folder.
set(_toa_link_flags
    /manifest:no
    "/pdbaltpath:%_PDB%"
    "/libpath:${TOA_XWIN_ROOT}/crt/lib/x86_64"
    "/libpath:${TOA_XWIN_ROOT}/sdk/lib/um/x86_64"
    "/libpath:${TOA_XWIN_ROOT}/sdk/lib/ucrt/x86_64")
string(REPLACE ";" " " _toa_compile_flags "${_toa_compile_flags}")
string(REPLACE ";" " " _toa_link_flags "${_toa_link_flags}")
set(CMAKE_C_FLAGS_INIT "${_toa_compile_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_toa_compile_flags}")
set(CMAKE_RC_FLAGS_INIT "/I ${TOA_XWIN_ROOT}/sdk/include/um /I ${TOA_XWIN_ROOT}/sdk/include/shared")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_toa_link_flags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_toa_link_flags}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_toa_link_flags}")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
