# Builds toa natively for Linux x86-64 with the LLVM release that also cross-compiles the Windows exes
# (cmake/toolchain-clang-cl.cmake), against the system's libstdc++, X11 and Vulkan loader (docs/findings/012-linux.md):
#
#   cmake -S . -B ~/toa/build-linux-game -G Ninja -DCMAKE_BUILD_TYPE=Release -DTOA_TOOLS_ONLY=OFF
#         -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-linux-clang.cmake [-DTOA_LLVM_ROOT=<llvm>]
set(TOA_LLVM_ROOT "$ENV{HOME}/toolchains/LLVM-23.1.3-Linux-X64" CACHE PATH "LLVM release with clang and lld")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES TOA_LLVM_ROOT)

set(CMAKE_C_COMPILER "${TOA_LLVM_ROOT}/bin/clang")
set(CMAKE_CXX_COMPILER "${TOA_LLVM_ROOT}/bin/clang++")
# llvm-ar/llvm-ranlib: static libraries of LTO objects (the runtime's release mode turns on IPO).
set(CMAKE_AR "${TOA_LLVM_ROOT}/bin/llvm-ar")
set(CMAKE_RANLIB "${TOA_LLVM_ROOT}/bin/llvm-ranlib")
set(CMAKE_LINKER_TYPE LLD)

# -O2, as clang-cl's /O2 Release, so both builds optimise alike (CMake's default is -O3).
set(CMAKE_C_FLAGS_RELEASE_INIT "-O2 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE_INIT "-O2 -DNDEBUG")
