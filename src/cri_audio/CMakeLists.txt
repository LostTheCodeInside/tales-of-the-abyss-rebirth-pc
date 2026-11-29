# CRI's audio output without the emulated IOP driver (docs/findings/013-sound-adx.md): wrappers of the EE's RNA layer,
# selected by TOA_CRI_AUDIO.
add_library(toa_cri_audio STATIC cri_audio.cpp rna_native.cpp)
target_include_directories(toa_cri_audio PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..") # #include "cri_audio/cri_audio.h"
target_link_libraries(toa_cri_audio PRIVATE ps2_runtime)
target_compile_features(toa_cri_audio PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(toa_cri_audio PRIVATE /W3 /utf-8)
else()
    target_compile_options(toa_cri_audio PRIVATE -Wall -Wextra)
endif()
target_link_libraries(toa PRIVATE toa_cri_audio)
