include(CheckIPOSupported)

check_ipo_supported(RESULT IPO_SUPPORTED OUTPUT IPO_ERROR)

function(EnableFastReleaseMode TargetName)
    message("> Enabling optimization for: ${TargetName}")
    if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        # clang-cl (a cross build, e.g. cmake/toolchain-clang-cl.cmake of a game port): /Qspectre- is MSVC's own, and
        # clang's /fp:fast also assumes there is no NaN or infinity, which emulated FPUs produce and test for; precise
        # floating point without FMA contraction (/arch:AVX2 makes FMA available), as MSVC's /fp:precise.
        target_compile_options(${TargetName} PRIVATE
            $<$<CONFIG:Release>:/O2 /Ob2 /Oi /Gy /Gw /DNDEBUG /arch:AVX2 /GS- /fp:precise /clang:-ffp-contract=off>)
    elseif(MSVC)
        target_compile_options(${TargetName} PRIVATE
            $<$<CONFIG:Release>:
                /O2 # speed
                /Ob2 # inline aggressively
                /Oi # intrinsics
                /GL # whole program opt
                /Gy # function-level linking
                /Gw # global data in COMDAT
                /GF # string pooling
                /Zc:inline # remove unreferenced inline
                /fp:fast # fast math (graphics friendly)
                /DNDEBUG
                /arch:AVX2 # Advanced Vector Extensions 2
                /GS- # Disable Buffer Security Check (faster)
                /Qspectre- # Disable Spectre mitigations (faster)
            >
            $<$<CONFIG:RelWithDebInfo>:
                /Ob2
                /Oi
                /GL
                /Gy
                /Gw
            >
        )

        if(TARGET ${TargetName})
            target_link_options(${TargetName} PRIVATE
                $<$<CONFIG:Release>:
                    /LTCG # link-time code generation
                    /OPT:REF # remove unreferenced
                    /OPT:ICF # fold identical COMDATs
                >
            )
        endif()
    endif()

    if(IPO_SUPPORTED)
        set_property(TARGET ${TargetName} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    else()
        message(WARNING "Interprocedural optimization not supported: ${ipo_error}")
    endif()
endfunction()