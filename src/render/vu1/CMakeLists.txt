# VU1 programs as a compute shader (docs/findings/016-vu1-gpu.md): vu1_exec.hlsl, compiled at build time by DXC
# (cmake/deps.cmake) to SPIR-V and DXIL headers; toa_vu1_gpu (the image decoder, the shader's code built for the CPU,
# minimal Vulkan and Direct3D 12 compute back ends), the game's PS2X_VU1_GPU=verify (linked into toa) and, on request,
# the test tool vu1_gpu_check (VU1 runs recorded in the game through the shader against the compiled VU1 code) and
# vu1_softfloat_test. Added by src/CMakeLists.txt
# where toa_vu1 (the compiled VU1 programs) exists.
if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    message(STATUS "toa_vu1_gpu: shaders are compiled by DXC's Linux build only (cmake/deps.cmake); left out")
    return()
endif()
FetchContent_MakeAvailable(dxc) # the archive has no CMakeLists.txt: this only unpacks it
set(vu1_dxc "${dxc_SOURCE_DIR}/bin/dxc")

set(vu1_shader "${CMAKE_CURRENT_SOURCE_DIR}/vu1_exec.hlsl")
set(vu1_skin_shader "${CMAKE_CURRENT_SOURCE_DIR}/vu1_skin.hlsl")
set(vu1_shader_deps "${vu1_shader}" "${vu1_skin_shader}" "${CMAKE_CURRENT_SOURCE_DIR}/vu1_core.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/vu1_softfloat.hlsli" "${CMAKE_CURRENT_SOURCE_DIR}/vu1_fmac.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/vu1_skin.hlsli" "${CMAKE_CURRENT_SOURCE_DIR}/vu1_layout.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/vu1_common.hlsli" "${CMAKE_CURRENT_SOURCE_DIR}/vu1_exec_io.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/vu1_exec_main.hlsli")
set(vu1_shader_dir "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${vu1_shader_dir}")
add_custom_command(OUTPUT "${vu1_shader_dir}/vu1_exec_spirv.h"
    COMMAND "${vu1_dxc}" -nologo -T cs_6_0 -E main -spirv -fspv-target-env=vulkan1.1 -Fh "${vu1_shader_dir}/vu1_exec_spirv.h"
            -Vn kVu1ExecSpirv "${vu1_shader}"
    DEPENDS ${vu1_shader_deps} VERBATIM COMMENT "DXC vu1_exec (SPIR-V)")
add_custom_command(OUTPUT "${vu1_shader_dir}/vu1_exec_dxil.h"
    COMMAND "${vu1_dxc}" -nologo -T cs_6_0 -E main -Wno-ignored-attributes -Fh "${vu1_shader_dir}/vu1_exec_dxil.h"
            -Vn kVu1ExecDxil "${vu1_shader}"
    DEPENDS ${vu1_shader_deps} VERBATIM COMMENT "DXC vu1_exec (DXIL)")
add_custom_command(OUTPUT "${vu1_shader_dir}/vu1_skin_spirv.h"
    COMMAND "${vu1_dxc}" -nologo -T cs_6_0 -E main -spirv -fspv-target-env=vulkan1.1 -Fh "${vu1_shader_dir}/vu1_skin_spirv.h"
            -Vn kVu1SkinSpirv "${vu1_skin_shader}"
    DEPENDS ${vu1_shader_deps} VERBATIM COMMENT "DXC vu1_skin (SPIR-V)")
add_custom_command(OUTPUT "${vu1_shader_dir}/vu1_skin_dxil.h"
    COMMAND "${vu1_dxc}" -nologo -T cs_6_0 -E main -Wno-ignored-attributes -Fh "${vu1_shader_dir}/vu1_skin_dxil.h"
            -Vn kVu1SkinDxil "${vu1_skin_shader}"
    DEPENDS ${vu1_shader_deps} VERBATIM COMMENT "DXC vu1_skin (DXIL)")

add_library(toa_vu1_gpu STATIC EXCLUDE_FROM_ALL vu1_gpu.cpp vu1_vk.cpp "${vu1_shader_dir}/vu1_exec_spirv.h"
    "${vu1_shader_dir}/vu1_exec_dxil.h" "${vu1_shader_dir}/vu1_skin_spirv.h" "${vu1_shader_dir}/vu1_skin_dxil.h")
target_include_directories(toa_vu1_gpu PRIVATE "${vu1_shader_dir}" "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu"
    "${CMAKE_SOURCE_DIR}/thirdparty/pcsx2/3rdparty/vulkan/include")
target_link_libraries(toa_vu1_gpu PUBLIC ps2_runtime)
if(WIN32)
    target_sources(toa_vu1_gpu PRIVATE vu1_d3d12.cpp)
    target_link_libraries(toa_vu1_gpu PUBLIC d3d12 dxgi)
    target_compile_definitions(toa_vu1_gpu PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_compile_options(toa_vu1_gpu PRIVATE /bigobj /fp:precise /GS- /W3 /utf-8)
else()
    target_compile_options(toa_vu1_gpu PRIVATE -Wall -Wno-unused-function)
    target_link_libraries(toa_vu1_gpu PUBLIC ${CMAKE_DL_LIBS})
endif()

# The game's PS2X_VU1_GPU=verify (vu1_verify.cpp): an object library, as nothing in toa refers to it and a static
# library would leave it out.
add_library(toa_vu1_verify OBJECT vu1_verify.cpp)
target_include_directories(toa_vu1_verify PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu")
target_link_libraries(toa_vu1_verify PRIVATE toa_vu1_gpu)
if(WIN32)
    target_compile_definitions(toa_vu1_verify PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_compile_options(toa_vu1_verify PRIVATE /bigobj /fp:precise /GS- /W3 /utf-8)
else()
    target_compile_options(toa_vu1_verify PRIVATE -Wall -Wno-unused-function)
endif()
target_link_libraries(toa PRIVATE toa_vu1_verify toa_vu1_gpu)
# Level B's start (toa_lbgpu::start, in vu1_levelb.inc) is called by main() only where this object is linked.
target_compile_definitions(toa PRIVATE TOA_LEVELB=1)

add_executable(vu1_gpu_check EXCLUDE_FROM_ALL tools/vu1_gpu_check.cpp)
target_include_directories(vu1_gpu_check PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu")
target_link_libraries(vu1_gpu_check PRIVATE toa_vu1_gpu toa_vu1)
if(MSVC)
    target_compile_options(vu1_gpu_check PRIVATE /bigobj /fp:precise /GS- /W0)
    target_link_options(vu1_gpu_check PRIVATE /FORCE:MULTIPLE /STACK:16777216 /DEBUG /OPT:REF)
endif()

add_executable(vu1_softfloat_test EXCLUDE_FROM_ALL tools/softfloat_test.cpp)
