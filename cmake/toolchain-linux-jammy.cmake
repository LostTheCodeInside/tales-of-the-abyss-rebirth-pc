# The Linux release build: the LLVM of toolchain-linux-clang.cmake against an Ubuntu 22.04 sysroot (glibc 2.35;
# tools/linux_sysroot.sh makes it), libstdc++ and libgcc linked statically, so the binaries start on any x86-64 Linux
# with glibc 2.35 or newer. Tools the build runs on this machine (dxc) keep using the machine's own libraries.
include("${CMAKE_CURRENT_LIST_DIR}/toolchain-linux-clang.cmake")

# The environment's TOA_JAMMY_SYSROOT wins (CMake's own try_compile projects see it too), else build/sysroot-jammy.
if(DEFINED ENV{TOA_JAMMY_SYSROOT})
    set(TOA_JAMMY_SYSROOT "$ENV{TOA_JAMMY_SYSROOT}")
else()
    set(TOA_JAMMY_SYSROOT "${CMAKE_CURRENT_LIST_DIR}/../build/sysroot-jammy")
endif()
if(NOT EXISTS "${TOA_JAMMY_SYSROOT}/usr/include/x86_64-linux-gnu/sys/cdefs.h")
    message(FATAL_ERROR "No Ubuntu 22.04 sysroot at ${TOA_JAMMY_SYSROOT}: run tools/linux_sysroot.sh or set TOA_JAMMY_SYSROOT")
endif()
set(CMAKE_SYSROOT "${TOA_JAMMY_SYSROOT}")
set(CMAKE_C_FLAGS_INIT "--gcc-toolchain=${TOA_JAMMY_SYSROOT}/usr")
set(CMAKE_CXX_FLAGS_INIT "--gcc-toolchain=${TOA_JAMMY_SYSROOT}/usr")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static-libstdc++ -static-libgcc")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-static-libstdc++ -static-libgcc")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-static-libstdc++ -static-libgcc")
# The folder is the install: every binary finds its libraries beside it, no build path inside.
set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
set(CMAKE_INSTALL_RPATH "$ORIGIN")
set(ENV{PKG_CONFIG_SYSROOT_DIR} "${TOA_JAMMY_SYSROOT}")
set(ENV{PKG_CONFIG_LIBDIR} "${TOA_JAMMY_SYSROOT}/usr/lib/x86_64-linux-gnu/pkgconfig:${TOA_JAMMY_SYSROOT}/usr/share/pkgconfig")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
# A release: toa finds disc/ in its own folder only (no build machine path in the program).
set(TOA_EMBED_SOURCE_ROOT OFF CACHE BOOL "Let toa look for disc/ next to this source tree")
