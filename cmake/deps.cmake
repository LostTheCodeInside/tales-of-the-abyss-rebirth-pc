# Pinned sources of the libraries that runtime/ fetches at configure time. Declared before runtime/ is added, so
# these declarations win over the ones in runtime/*/CMakeLists.txt: release archives instead of git clones, each
# checked against its SHA-256. The archives are kept in .deps/ (outside the repository), so a fresh build folder
# does not download them again.
include(FetchContent)

set(TOA_DEPS_DIR "${CMAKE_SOURCE_DIR}/.deps" CACHE PATH "Download cache of the pinned dependency archives")

function(toa_dep name file url sha256)
    FetchContent_Declare(${name}
        URL "${url}"
        URL_HASH SHA256=${sha256}
        DOWNLOAD_DIR "${TOA_DEPS_DIR}"
        DOWNLOAD_NAME "${file}"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
endfunction()

# recompiler (runtime/ps2xRecomp)
toa_dep(elfio ELFIO-Release_3.12.tar.gz
    https://github.com/serge1/ELFIO/archive/refs/tags/Release_3.12.tar.gz
    e4ebc9ce3d6916461bc3e7765bb45e6210f0a9b93978bf91e59b05388c024489)
toa_dep(toml11 toml11-4.4.0.tar.gz
    https://github.com/ToruNiina/toml11/archive/refs/tags/v4.4.0.tar.gz
    815bfe6792aa11a13a133b86e7f0f45edc5d71eb78f5fb6686c49c7f792b9049)
toa_dep(fmt fmt-12.1.0.tar.gz
    https://github.com/fmtlib/fmt/archive/refs/tags/12.1.0.tar.gz
    ea7de4299689e12b6dddd392f9896f08fb0777ac7168897a244a6d6085043fea)
toa_dep(libdwarf libdwarf-2.2.0.tar.xz
    https://github.com/davea42/libdwarf-code/releases/download/v2.2.0/libdwarf-2.2.0.tar.xz
    54c0abbbeb4190bd1babb5d28574d2b20c2309343ec764cc7ca611e527ee4a42)
toa_dep(rabbitizer rabbitizer-1.14.3.tar.gz
    https://github.com/Decompollaborate/rabbitizer/archive/refs/tags/1.14.3.tar.gz
    cda4b90f68914e86f6d134c3edec944be09f8ba1327358fa217e99a0fb2e3e26)

# runtime (runtime/ps2xRuntime): window, controllers, debug UI
toa_dep(raylib raylib-5.5.tar.gz
    https://github.com/raysan5/raylib/archive/refs/tags/5.5.tar.gz
    aea98ecf5bc5c5e0b789a76de0083a21a70457050ea4cc2aec7566935f5e258e)
toa_dep(SDL3 SDL3-3.4.10.tar.gz
    https://github.com/libsdl-org/SDL/releases/download/release-3.4.10/SDL3-3.4.10.tar.gz
    12b34280415ec8418c864408b93d008a20a6530687ee613d60bfbd20411f2785)
toa_dep(imgui imgui-1.92.7-docking.tar.gz
    https://github.com/ocornut/imgui/archive/refs/tags/v1.92.7-docking.tar.gz
    2c58e28c957497eba0ed01c48a0bc5f118ec5f10a1c3721ba9436253a623bd72)
toa_dep(rlImGui rlImGui-Raylib_5_5.tar.gz
    https://github.com/raylib-extras/rlImGui/archive/refs/tags/Raylib_5_5.tar.gz
    bd17efbc416b9c21ade60c32a59bbcc692b953c94623d49ba0e98eb2a93a0ad7)

# launcher (launcher/): the WebView2 SDK, a NuGet package (a zip): WebView2.h and the static loader for x64
toa_dep(webview2 Microsoft.Web.WebView2-1.0.2849.39.zip
    https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.2849.39
    099ec21f62e0e29ef9d9a991d096421efb256bdfdb64984216395736043560fd)

# native renderer (src/render/, finding 011): the DirectX Shader Compiler, run at build time on a Linux host (HLSL to
# SPIR-V for Vulkan and to DXIL for DirectX 12; its lib/libdxil.so signs the DXIL)
toa_dep(dxc linux_dxc_2026_09_28.x86_x64.tar.gz
    https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2609/linux_dxc_2026_09_28.x86_x64.tar.gz
    96faadc7f5c282d2ffda49804beb4c3ee38127bc252b723234e3c5cdf7aa39a1)

# native movies (src/fmv/, finding 010): libmpeg2 0.5.1 (GPL-2.0-or-later), the MPEG-1/2 video decoder, built as a
# static library from its C sources (src/fmv/fmv_core.cmake). Debian's copy of the release archive: upstream's own
# download page is gone; the same SHA-256 is in Debian's mpeg2dec_0.5.1-11.dsc and the BLAKE2b in Arch's PKGBUILD.
toa_dep(libmpeg2 libmpeg2-0.5.1.tar.gz
    https://deb.debian.org/debian/pool/main/m/mpeg2dec/mpeg2dec_0.5.1.orig.tar.gz
    dee22e893cb5fc2b2b6ebd60b88478ab8556cb3b93f9a0d7ce8f3b61851871d4)
