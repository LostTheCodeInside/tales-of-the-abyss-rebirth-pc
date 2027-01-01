# The game: the recompiled code in generated/ (never committed; build.bat writes it) and the host, toa.exe.
set(TOA_GENERATED_DIR "${CMAKE_SOURCE_DIR}/${TOA_GENERATED_NAME}")
set(TOA_RUNTIME_INCLUDE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/include")
set(TOA_OVERLAYS btl skit field sfd)

# At /O2 MSVC's compile time grows much faster than a function's size: a 300 KB function takes minutes, at /Od about
# a second (compile-timing). Generated functions above this size are compiled with /Od, which cuts a
# full build on a 4-core laptop from about 2 h to about 45 min; 0 optimises all of them (for releases). The split is
# made when CMake configures, which build.bat does after every recompile. clang-cl (cmake/toolchain-clang-cl.cmake)
# compiles even a 534 KB function at /O2 in about 5 s, so there everything is optimised: the game's largest functions,
# hot in close-up scenes, ran several times slower at /Od.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(toa_optimize_default 0)
else()
    set(toa_optimize_default 64)
endif()
set(TOA_OPTIMIZE_MAX_KB ${toa_optimize_default} CACHE STRING "Generated functions above this many KB of C++ are compiled with /Od (0: none)")

# Compile switches of the generated code: MSVC/clang-cl, or clang/gcc on Linux (TOA_TOOLS_ONLY=OFF; the top
# CMakeLists gives every target there the precise floating point and aliasing switches /fp:precise implies).
if(MSVC)
    set(TOA_GAME_FLAGS /bigobj /fp:precise /GS- /W0 /MP)
    set(TOA_NO_OPTIMIZE /Od)
else()
    set(TOA_GAME_FLAGS -w)
    set(TOA_NO_OPTIMIZE -O0)
endif()

# The runtime headers are precompiled: without that every file spends ~13 s on them.
function(toa_game_library target dir)
    add_library(${target} STATIC ${ARGN})
    target_include_directories(${target} PRIVATE "${dir}")
    target_link_libraries(${target} PUBLIC ps2_runtime)
    set_target_properties(${target} PROPERTIES UNITY_BUILD OFF)
    target_precompile_headers(${target} PRIVATE
        "${TOA_RUNTIME_INCLUDE}/ps2_runtime_macros.h"
        "${TOA_RUNTIME_INCLUDE}/ps2_runtime.h"
        "${dir}/ps2_recompiled_stubs.h"
        "${TOA_RUNTIME_INCLUDE}/ps2_syscalls.h"
        "${TOA_RUNTIME_INCLUDE}/ps2_stubs.h")
    target_compile_options(${target} PRIVATE ${TOA_GAME_FLAGS})
endfunction()

# The libraries of a recompiled module (the main executable or an overlay), appended to TOA_GAME_MODULES. Each
# module has its own ps2_recompiled_functions.h; only register_functions.cpp includes it, so a new function does not
# rebuild the others.
function(toa_game_module target dir)
    if(NOT EXISTS "${dir}/register_functions.cpp")
        message(FATAL_ERROR "No recompiled code in ${dir}: run build.bat")
    endif()
    file(GLOB sources CONFIGURE_DEPENDS "${dir}/*.cpp")
    math(EXPR limit "${TOA_OPTIMIZE_MAX_KB} * 1024")
    set(optimized)
    set(unoptimized)
    foreach(source IN LISTS sources)
        file(SIZE "${source}" size)
        if(limit GREATER 0 AND size GREATER limit AND NOT source MATCHES "/register_functions\\.cpp$")
            list(APPEND unoptimized "${source}")
        else()
            list(APPEND optimized "${source}")
        endif()
    endforeach()
    toa_game_library(${target} "${dir}" ${optimized})
    # The table initializer: one function of up to a million lines that runs once at start-up.
    set(register_options ${TOA_NO_OPTIMIZE})
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        # arm64 -O0 selects with GlobalISel, whose Localizer is quadratic in one huge basic block (hours on this
        # file); SelectionDAG/FastISel builds it as x86 does. Only a table of function pointers, no float code.
        list(APPEND register_options -mllvm -global-isel=0) # source COMPILE_OPTIONS take no SHELL:
    endif()
    set_source_files_properties("${dir}/register_functions.cpp" PROPERTIES
        COMPILE_OPTIONS "${register_options}" SKIP_PRECOMPILE_HEADERS ON)
    set(libraries ${TOA_GAME_MODULES} ${target})
    if(unoptimized)
        # A precompiled header keeps the optimisation level it was built with, so the /Od files get their own.
        toa_game_library(${target}_od "${dir}" ${unoptimized})
        if(MSVC)
            target_compile_options(${target}_od PRIVATE /Od /Ob0)
        else()
            target_compile_options(${target}_od PRIVATE -O0)
        endif()
        list(APPEND libraries ${target}_od)
    endif()
    list(LENGTH unoptimized count)
    message(STATUS "${target}: ${count} functions above ${TOA_OPTIMIZE_MAX_KB} KB compiled with /Od")
    set(TOA_GAME_MODULES ${libraries} PARENT_SCOPE)
endfunction()

set(TOA_GAME_MODULES)
toa_game_module(toa_game_main "${TOA_GENERATED_DIR}")
foreach(overlay IN LISTS TOA_OVERLAYS)
    toa_game_module(toa_game_${overlay} "${TOA_GENERATED_DIR}/ovl_${overlay}")
endforeach()

# ee_native.cpp includes generated/ee_native/*.inc, which tools/gen_local.py writes right after the recompiler.
if(NOT EXISTS "${TOA_GENERATED_DIR}/ee_native/ee_native_gen.inc")
    message(FATAL_ERROR "generated/ee_native/ee_native_gen.inc is missing: run build.bat (or tools/generate.sh) "
                        "again; it writes generated/ from your disc")
endif()
add_executable(toa main.cpp elf_digest.cpp overlays.cpp hle.cpp status.cpp ee_native.cpp se_bank_guard.cpp save_thumb.cpp se_bank_ready.cpp wm_music.cpp cutscene_skip.cpp fast_load.cpp save_commit.cpp autosave.cpp autosave_card.cpp title_labels.cpp ng_plus.cpp title_menu.cpp undub_talk.cpp state_image.cpp skip_intro.cpp field60.cpp cheats.cpp mult_cheats.cpp cpu_check.cpp
    overlay/port_overlay.cpp overlay/panel_raster.cpp)
# The in-game settings panel (overlay-1212) writes toa.ini with the launcher's allowlist: the same source in both.
target_sources(toa PRIVATE "${CMAKE_SOURCE_DIR}/launcher/config.cpp")
target_sources(toa PRIVATE extra_artes.cpp) # second page of artes (issue 12), off by default
target_sources(toa PRIVATE l2_switch.cpp) # L2 + D-pad character switch in battle, off by default
target_sources(toa PRIVATE mystic_place.cpp) # Innocent Shine / Mystic Cage after a Mystic Arte extension (issue 11)
target_sources(toa PRIVATE battle_end.cpp) # a battle that ends while an enemy lets a spell go
target_sources(toa PRIVATE battle_retry.cpp) # a lost battle: Retry, Load Game, Title Screen
target_sources(toa PRIVATE battle_shake.cpp) # the camera shake in battle at half height, on by default
target_sources(toa PRIVATE battle_subs.cpp victory_faces.cpp) # subtitles for battle voices, on by default; without generated/battle_subs_text.inc nothing is bound
target_sources(toa PRIVATE npc_unstick.cpp) # GitHub #23: a held scene's NPC stuck short of its walk target
set_source_files_properties(recomp_launcher.cpp TARGET_DIRECTORY toa PROPERTIES COMPILE_DEFINITIONS "TOA_VERSION=\"${CMAKE_PROJECT_VERSION}\"")
target_sources(toa PRIVATE direct_log.cpp)
target_sources(toa PRIVATE achievements.cpp recomp_launcher.cpp) # achievements, read from the game's own records (achievements.json)
target_sources(toa PRIVATE side_quests.cpp) # side-quest markers (toasts, area notes, the panel's Side quests tab)
target_sources(toa PRIVATE sq_map_marks.cpp) # their marks on the 2D world map
target_sources(toa PRIVATE goal_tag.cpp) # and where the story goes on, by name in the camp menu
target_sources(toa PRIVATE wm_tiles.cpp) # the world map drops ground tiles without waiting
target_sources(toa PRIVATE skit_player.cpp extras_label.cpp extras_menu.cpp heard_tracks.cpp bgm_player.cpp) # camp menu: Library > Extras (skits to replay, music)
target_sources(toa PRIVATE text_log.cpp log_page.cpp ach_page.cpp) # the message windows' last lines (backlog)
target_sources(toa PRIVATE load_tips.cpp) # a tip card while a save loads
target_sources(toa PRIVATE area_map.cpp area_plan.cpp overlay/area_ring.cpp) # the small map of towns and dungeons
target_sources(toa PRIVATE skit_fix.cpp) # the skit "Poor Thing" (issue 34)
target_sources(toa PRIVATE endroll_text.cpp) # a staff roll text without a last line end (issue 49)
target_sources(toa PRIVATE sound_menu.cpp) # Config > Sound: the Movies row (issue 11)
target_sources(toa PRIVATE battle_difficulty.cpp) # Config > Battle Difficulty: Chaos
target_sources(toa PRIVATE option_rows.cpp auto_text.cpp encounters.cpp) # Config: Text Auto-Advance and Encounters
target_sources(toa PRIVATE world_camera.cpp) # the mouse turns the world map's camera
target_sources(toa PRIVATE party_ai.cpp) # the allies the computer plays, on Unknown and Chaos
# imstb_truetype.h for the panel raster only: the rest of toa (host_ui.cpp, the debug panel) uses the runtime's imgui.h.
set_source_files_properties(overlay/panel_raster.cpp PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/thirdparty/pcsx2/3rdparty/imgui/include")
if(APPLE)
    target_sources(toa PRIVATE "${CMAKE_SOURCE_DIR}/launcher/macos/util_posix.cpp") # config.cpp's file helpers
endif()
# cpu_check.cpp runs before the rest of the program and must not itself need what it checks: plain x86-64 (no SSE3 and up).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    set_source_files_properties(cpu_check.cpp PROPERTIES COMPILE_OPTIONS "-mno-sse3")
endif()
# First start without the launcher (handheld-setup-1209): the launcher's disc check + extraction, built into the game.
# Not on macOS (the Mac app's launcher always runs; the game folder is outside the app bundle).
if(NOT APPLE)
    target_sources(toa PRIVATE first_setup.cpp "${CMAKE_SOURCE_DIR}/launcher/disc.cpp")
    if(WIN32)
        target_sources(toa PRIVATE "${CMAKE_SOURCE_DIR}/launcher/util.cpp")
        target_link_libraries(toa PRIVATE bcrypt comdlg32 ole32 shell32)
        # As the launcher builds them (no min/max macros from windows.h).
        set_source_files_properties(first_setup.cpp "${CMAKE_SOURCE_DIR}/launcher/disc.cpp" "${CMAKE_SOURCE_DIR}/launcher/util.cpp" "${CMAKE_SOURCE_DIR}/launcher/config.cpp"
            TARGET_DIRECTORY toa PROPERTIES COMPILE_DEFINITIONS "UNICODE;_UNICODE;WIN32_LEAN_AND_MEAN;NOMINMAX")
    else()
        target_sources(toa PRIVATE "${CMAKE_SOURCE_DIR}/launcher/macos/util_posix.cpp")
        # The setup's message box on Linux, whatever TOA_DEBUG_UI is (the runtime links SDL3 anyway).
        if(TARGET SDL3::SDL3-shared)
            target_link_libraries(toa PRIVATE SDL3::SDL3-shared)
            set_source_files_properties(first_setup.cpp TARGET_DIRECTORY toa PROPERTIES COMPILE_DEFINITIONS "TOA_SETUP_SDL_BOX=1")
        endif()
    endif()
endif()
toa_add_icon(toa GLFW_ICON)
target_include_directories(toa PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(toa PRIVATE ${TOA_GAME_MODULES} ps2_runtime)
# IOP modules compiled ahead of time (generated/iop, written by tools/iop_recomp.py: docs/findings/014): an object
# library, so the registration's static initializer is always linked. PS2X_IOP_AOT=1 binds them at run time.
if(EXISTS "${TOA_GENERATED_DIR}/iop/iop_modules.cpp")
    file(GLOB iop_aot_sources CONFIGURE_DEPENDS "${TOA_GENERATED_DIR}/iop/*.cpp")
    add_library(toa_iop_aot OBJECT ${iop_aot_sources})
    target_include_directories(toa_iop_aot PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xIOP/src")
    target_link_libraries(toa_iop_aot PRIVATE ps2_iop)
    target_compile_options(toa_iop_aot PRIVATE ${TOA_GAME_FLAGS})
    target_link_libraries(toa PRIVATE toa_iop_aot)
endif()

# The VU1 microprograms compiled ahead of time (generated/vu1, written by vu1_recomp from the images tools/vu1_scan.py
# finds in the disc files, plus any PS2X_VU1_CAPTURE images: docs/BUILDING.md). Other images run as the closest
# compiled one, with the code that differs in the interpreter.
if(EXISTS "${TOA_GENERATED_DIR}/vu1/vu1_programs.cpp")
    file(GLOB vu1_sources CONFIGURE_DEPENDS "${TOA_GENERATED_DIR}/vu1/*.cpp")
    # vu1_native.cpp: hand-written versions of hot routines, which the generated block tables enter (finding 006).
    add_library(toa_vu1 STATIC ${vu1_sources} vu1_native.cpp)
    target_include_directories(toa_vu1 PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu")
    target_link_libraries(toa_vu1 PUBLIC ps2_runtime)
    target_compile_options(toa_vu1 PRIVATE ${TOA_GAME_FLAGS})
    target_link_libraries(toa PRIVATE toa_vu1)
    target_compile_definitions(toa PRIVATE TOA_VU1_PROGRAMS=1)
    # Local test tools, when present (tools/local/vu1-native-test, outside the repository): the native routines
    # against the compiled code. Built only on request: cmake --build build --config Release --target vu1_native_test
    # (random input) or vu1_replay (runs recorded in the game).
    foreach(tool IN ITEMS vu1_native_test:light_fuzz vu1_replay:vu1_replay)
        string(REPLACE ":" ";" tool "${tool}")
        list(GET tool 0 tool_target)
        list(GET tool 1 tool_source)
        set(tool_source "${CMAKE_SOURCE_DIR}/tools/local/vu1-native-test/${tool_source}.cpp")
        if(MSVC AND EXISTS "${tool_source}") # Windows only (QueryThreadCycleTime)
            add_executable(${tool_target} EXCLUDE_FROM_ALL "${tool_source}")
            target_include_directories(${tool_target} PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu")
            target_link_libraries(${tool_target} PRIVATE toa_vu1)
            target_compile_options(${tool_target} PRIVATE /bigobj /fp:precise /GS- /W0)
            target_link_options(${tool_target} PRIVATE /FORCE:MULTIPLE /STACK:16777216 /DEBUG /OPT:REF)
        endif()
    endforeach()
endif()
# Local test tool, when present (tools/local/ee-native, outside the repository): ee_native.cpp's routines
# against the recompiled functions they replace, on random input. Built only on request (target ee_native_fuzz).
set(toa_ee_native_fuzz_source "${CMAKE_SOURCE_DIR}/tools/local/ee-native/ee_native_fuzz.cpp")
if(EXISTS "${toa_ee_native_fuzz_source}" AND TOA_REGION STREQUAL "USA") # its function list is the USA one
    add_executable(ee_native_fuzz EXCLUDE_FROM_ALL "${toa_ee_native_fuzz_source}"
        "${TOA_GENERATED_DIR}/sub_00335560_0x335560.cpp" "${TOA_GENERATED_DIR}/sub_00281D28_0x281d28.cpp"
        "${TOA_GENERATED_DIR}/sub_00281EE0_0x281ee0.cpp" "${TOA_GENERATED_DIR}/sub_0032AFE0_0x32afe0.cpp"
        "${TOA_GENERATED_DIR}/sub_00291F80_0x291f80.cpp" "${TOA_GENERATED_DIR}/sub_00292150_0x292150.cpp"
        "${TOA_GENERATED_DIR}/sub_0011FE80_0x11fe80.cpp" "${TOA_GENERATED_DIR}/sub_00233048_0x233048.cpp"
        "${TOA_GENERATED_DIR}/sub_001961B0_0x1961b0.cpp" "${TOA_GENERATED_DIR}/sub_0018B440_0x18b440.cpp"
        "${TOA_GENERATED_DIR}/sub_0018A918_0x18a918.cpp" "${TOA_GENERATED_DIR}/sub_0018BAF0_0x18baf0.cpp"
        "${TOA_GENERATED_DIR}/sub_0019A8A8_0x19a8a8.cpp" "${TOA_GENERATED_DIR}/sub_0019AAC0_0x19aac0.cpp"
        "${TOA_GENERATED_DIR}/sub_0022D2E0_0x22d2e0.cpp" "${TOA_GENERATED_DIR}/sub_002929C0_0x2929c0.cpp"
        "${TOA_GENERATED_DIR}/sub_00291F10_0x291f10.cpp" "${TOA_GENERATED_DIR}/sub_0018F830_0x18f830.cpp"
        "${TOA_GENERATED_DIR}/sub_002930C0_0x2930c0.cpp" "${TOA_GENERATED_DIR}/sub_0018F768_0x18f768.cpp"
        "${TOA_GENERATED_DIR}/sub_00189B78_0x189b78.cpp" "${TOA_GENERATED_DIR}/sub_00189C40_0x189c40.cpp"
        "${TOA_GENERATED_DIR}/sub_001DACD0_0x1dacd0.cpp")
    target_include_directories(ee_native_fuzz PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${TOA_GENERATED_DIR}")
    target_link_libraries(ee_native_fuzz PRIVATE ps2_runtime)
    target_compile_options(ee_native_fuzz PRIVATE ${TOA_GAME_FLAGS})
endif()
if(MSVC)
    target_compile_options(toa PRIVATE /fp:precise /W3 /utf-8)
    target_compile_definitions(toa PRIVATE _CRT_SECURE_NO_WARNINGS)
    # /FORCE:MULTIPLE: raylib's CloseWindow against the Windows API's. Large stack: deep guest call chains run on the
    # host stack. /DEBUG writes toa.pdb with the function names (the objects carry no other debug information), for
    # profiling (host-profile) and crash stacks; /OPT:REF keeps the release default /DEBUG turns off.
    target_link_options(toa PRIVATE /FORCE:MULTIPLE /STACK:16777216 /DEBUG /OPT:REF)
    target_link_libraries(toa PRIVATE dbghelp winmm)
else()
    # Linux: the 16 MB stack of the guest's threads is set in main.cpp (pthread_setattr_default_np); the symbol table
    # stays in the executable for perf and gdb. $ORIGIN: libSDL3.so next to toa (libpcsx2gs.so is opened by path).
    if(APPLE)
        set_target_properties(toa PROPERTIES BUILD_RPATH "@executable_path")
    else()
        set_target_properties(toa PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()
    # The build folder is outside the repository: toa looks for disc/ and the disc image next to this source tree too.
    # Off for a release build (the player's folder only; no build machine path in the program).
    option(TOA_EMBED_SOURCE_ROOT "Let toa look for disc/ next to this source tree" ON)
    if(TOA_EMBED_SOURCE_ROOT)
        target_compile_definitions(toa PRIVATE TOA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
    endif()
endif()
if(PS2X_ENABLE_DEBUG_UI AND TARGET rlImGui)
    target_sources(toa PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/ps2_debug_panel.cpp")
    target_include_directories(toa PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib")
    target_link_libraries(toa PRIVATE rlImGui imgui pcsx2gs_api)
    target_compile_definitions(toa PRIVATE PS2X_ENABLE_DEBUG_UI=1)
endif()
if(TARGET pcsx2gs)
    add_dependencies(toa pcsx2gs)
endif()

# The native renderer (src/render/, finding 011): toa_render and its headless prototype render_proto, built on request
# (cmake --build <dir> --target render_proto). toa gets its GS back end (toa_render_backend, experimental:
# PS2X_GS_RENDERER=native-vk) where the renderer is configured (shaders need DXC's Linux build: a Linux build host).
add_subdirectory(render)
if(TARGET toa_render_backend)
    target_link_libraries(toa PRIVATE toa_render_backend)
    target_compile_definitions(toa PRIVATE TOA_NATIVE_RENDERER=1)
endif()
# The SDL3 host window's ImGui layer (host_ui.cpp, n3 S5b): while the native renderer presents on that window, the
# debug panel (F1) and the on-screen text are ImGui's, drawn by the renderer's own overlay pass.
if(PS2X_ENABLE_DEBUG_UI AND TARGET rlImGui AND TARGET toa_render_backend AND TARGET SDL3::SDL3-shared)
    target_sources(toa PRIVATE host_ui.cpp)
    target_link_libraries(toa PRIVATE SDL3::SDL3-shared)
    target_compile_definitions(toa PRIVATE TOA_HOST_UI=1)
endif()

# vu1_dump (render-native, local): replays a PS2X_VU1_TRACE recording in the VU1 interpreter and writes
# every run's GIF packets (finding 011). Built on request: cmake --build <dir> --target vu1_dump.
set(toa_vu1_dump_source "${CMAKE_SOURCE_DIR}/tools/local/render-native/vu1_dump.cpp")
if(TARGET toa_vu1 AND EXISTS "${toa_vu1_dump_source}")
    add_executable(vu1_dump EXCLUDE_FROM_ALL "${toa_vu1_dump_source}")
    target_include_directories(vu1_dump PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu")
    target_link_libraries(vu1_dump PRIVATE toa_vu1)
    if(MSVC)
        target_compile_options(vu1_dump PRIVATE /bigobj /fp:precise /GS- /W0)
        target_link_options(vu1_dump PRIVATE /FORCE:MULTIPLE /STACK:16777216 /DEBUG /OPT:REF)
    endif()
endif()

# native_replay (render-native, local): a PS2X_GS_RECORD recording through the native GS back end
# (PS2X_GS_RENDERER=native-vk), each field presented by it and by the CPU GS (finding 011). Built on request:
# cmake --build <dir> --target native_replay.
set(toa_native_replay_source "${CMAKE_SOURCE_DIR}/tools/local/render-native/native_replay.cpp")
if(TARGET toa_render_backend AND EXISTS "${toa_native_replay_source}")
    add_executable(native_replay EXCLUDE_FROM_ALL "${toa_native_replay_source}")
    target_include_directories(native_replay PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(native_replay PRIVATE toa_render_backend ps2_runtime)
endif()

# VU1 programs as a compute shader (src/render/vu1/, finding 016): toa_vu1_gpu, the game's PS2X_VU1_GPU=verify (linked
# into toa) and, on request, its test tool vu1_gpu_check (PS2X_VU1_TRACE runs through the shader against the compiled VU1
# code).
if(TARGET toa_vu1)
    add_subdirectory(render/vu1)
endif()

# Native movies (src/fmv/, finding 010): TOA_FMV=native plays them without CRI's decoder and the emulated IPU.
add_subdirectory(fmv)
target_link_libraries(toa PRIVATE toa_fmv)
add_subdirectory(cri_audio) # CRI's music and voices without the IOP driver (TOA_CRI_AUDIO, finding 013); links into toa

# TOA_PDB_LINE_TABLES (Windows, clang-cl): line tables for the host code, so toa.pdb names every function, those in
# anonymous namespaces and static ones too (with public symbols only, a profile gives a hot spot the name of the
# nearest exported function before it). The generated game code needs none: its sub_* functions are public. Codegen is
# unchanged (checked: toa.exe's .text identical with and without).
option(TOA_PDB_LINE_TABLES "Windows: line tables for the runtime and the game's host code in toa.pdb" ON)
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND TOA_PDB_LINE_TABLES)
    foreach(target IN ITEMS toa ps2_runtime ps2_iop toa_fmv toa_cri_audio toa_render_backend toa_vu1_gpu
                            toa_vu1_verify)
        if(TARGET ${target})
            target_compile_options(${target} PRIVATE /Z7 /clang:-gline-tables-only)
        endif()
    endforeach()
    if(TARGET toa_vu1)
        set_source_files_properties(vu1_native.cpp TARGET_DIRECTORY toa_vu1 PROPERTIES COMPILE_OPTIONS "/Z7;/clang:-gline-tables-only")
    endif()
endif()

# The release's guest addresses (toa_force_region_header, ../CMakeLists.txt): the host code of the game and the runtime.
toa_force_region_header(toa toa_cri_audio toa_fmv toa_render toa_render_backend ps2_runtime ps2_iop)
if(TOA_REGION STREQUAL "JP")
    if(TOA_APPLE_ARM64 AND NOT TARGET toa_render_backend)
        message(FATAL_ERROR "toa_jp needs the native renderer on macOS. Set TOA_RENDER_PREBUILT_SHADERS to the Linux build's src/render/shaders directory.")
    endif()
    set_target_properties(toa PROPERTIES OUTPUT_NAME toa_jp)
    # The undub talk copy is USA code (SLUS_213.86 word, USA function): the JP disc is already Japanese voices. Kept in
    # the source list (USA link order unchanged), not compiled; undub_talk_jp.cpp gives the no-op install().
    set_source_files_properties(undub_talk.cpp PROPERTIES HEADER_FILE_ONLY ON)
    target_sources(toa PRIVATE undub_talk_jp.cpp)
    # cheats-jp: the CRC guard of the player's .pnach files (a USA file never runs on the Japanese disc).
    target_sources(toa PRIVATE cheats_crc_jp.cpp)
    # Every guest address of the host code has a JP value or a reviewed reason (tools/region_lint.py): none may quietly
    # stay USA.
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    execute_process(COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/region_lint.py" --root "${CMAKE_SOURCE_DIR}"
                    RESULT_VARIABLE toa_region_lint OUTPUT_VARIABLE toa_region_lint_out ERROR_VARIABLE toa_region_lint_out)
    if(NOT toa_region_lint EQUAL 0)
        message(FATAL_ERROR "tools/region_lint.py: USA guest addresses without a JP value:\n${toa_region_lint_out}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tools/region_lint_allow.txt"
                 "${CMAKE_SOURCE_DIR}/tools/region_shifts.txt" "${CMAKE_SOURCE_DIR}/src/region/region_jp.h")
endif()
