# 012: toa on Linux (headless on the build host)

## Status

2026-11-02 16:10 (`linux-port`, Task 7: Linux port and test tools for all sessions): **toa runs headless on the
build host; the test tools work there.**

- Build: `~/toa/build-linux-game/bin/toa`; after source changes `TOA_LOCK_LABEL=<name> sh tools/build.sh --linux
  [--no-generate]` (the only way to build: one build at a time under the build lock).
- Game slots: at most two games run at once on the host (`build/remote/run-slot-<n>.lock`); holding its slot, a new
  one first waits up to 5 min until the CPU is 30% idle (2 s of `/proc/stat`) and 3 GB are available (`MemAvailable`),
  then starts anyway. The load average is no gate: on this host it counts tasks waiting on swap (load 6 at 80% idle).
  The test tools take a slot by itself (`boot-test/gamehost.py`); anything else that starts toa:
  `sh tools/locked.sh --run -l <name> <command>`.
- RAM cap (after the OOM of 2026-11-02 killed work sessions; the user's limit: 90% of the RAM): builds,
  `--run` games and every game the test tools start run in the user slice `toa-heavy.slice` (`tools/heavy.sh`: half the
  RAM, MemoryHigh at 90% of that, 2 GB swap; it first waits while more than 80% of the RAM is in use), so the OOM
  killer stops work there instead of a session. `gamehost.start` runs the game as `sh tools/heavy.sh <exe>`, an exec
  chain (sh, `systemd-run --scope`, toa): the pid, process group, nice level, death signal and `PR_SET_PTRACER` stay.
  Its slot gate waits for the 80% too (heavy.sh's wait inside the game's start ate a boot.py run's 60 s).
  `tools/build.sh` defaults to 4 jobs.
- Build memory (`host-profile/build_mem.py`): the six largest compiles together 2.2 GB, the link 1.7 GB, two games
  0.4 GB each. dxc on `src/render/vu1/shaders` took 11 GB once (2026-11-02, held at the slice's MemoryHigh).
- `gs_replay` (GS recording replay, `runtime/ps2xTest`) builds on Linux and Windows again (`--sample` is Windows-only).
- boot-test: `python3 tools/local/boot-test/boot.py 120 PS2X_STATE_LOAD_AT=30:build/states/luke-room-walk.state TOA_STATUS=10`
  loads the state and renders through PCSX2's GS on Vulkan (Mesa lavapipe, Xvfb); Luke's room at full EE speed
  (295 M cycles/s). Checked states: luke-room-walk, garden-bridge, manor-garden, mansion-hall, battle-2,
  resume-2033. `shot.py`, `key.py` (F5 quick save) and the pad FIFO (`!poke` too) work.
- warp-test: `python3 tools/local/warp-test/warp.py --maps 60,73` (2 of 2 ok); `trace.py` works.
- guest-watch: `peek.py` (from any shell) and `watch.py <address>` (write watch through gdb) work.
- host-profile: `profile.py` samples through ptrace.
- regression-test: works; `--env NAME=VALUE` and `--baseline-dir NAME` added. Linux baseline `state/baseline-linux/`
  recorded again 14:33-14:41 on a quiet host (`record_baseline.sh`: build lock and both game slots held, other CPU
  14-22%) from a saved baseline build (Linux build 14:19, sha256 `40ccfeaf2072...`;
  default path: native FMV, pad HLE on, CRI-exact ADX; IOP AOT, native sound engine and native-vk off): 12 of 12
  cases, speeds 97.6-100.9%, menu-system lock and cursor ok; problem lines only in resume-1747 (7),
  resume-1830-unlocked and resume-2033 (1 each). Swapped in at 14:42:02 (`mv --exchange`); the first baseline (00:26
  build, recorded under 57-78% load, speeds 44-87%) is `state/baseline-linux-20261102/`.
- Windows build: `tools/build.sh` passes with these changes (00:10 full, 00:58 `--no-generate`: up to date).
- No sound device (the test tools hide the host's sound server; the emulated SPU2 runs on emulated time, its output is
  dropped). On lavapipe the test tools set `PS2X_PCSX2_BLENDING=0` (see "lavapipe").

## Build

The game builds natively with the LLVM release that also cross-compiles the Windows exes (clang 23, lld, the
system's libstdc++), through the top CMakeLists' `TOA_TOOLS_ONLY=OFF` (non-MSVC builds default to the offline tools
only, as `~/toa/build-linux` keeps doing):

```sh
sh tools/locked.sh -l <name> cmake -S . -B ~/toa/build-linux-game -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DTOA_TOOLS_ONLY=OFF -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-linux-clang.cmake    # once
TOA_LOCK_LABEL=<name> sh tools/build.sh --linux [--no-generate] [target...]          # default target: toa
```

`generated/` comes from `tools/generate.sh` as for the Windows build (`tools/build.sh` runs it); the Linux build only
compiles it. Output in `~/toa/build-linux-game/bin/`: `toa`, `libpcsx2gs.so` (PCSX2's GS, Vulkan into an X11 child
window of the game window), `libSDL3.so` (controllers), `resources/` (GS shaders).

Compile switches (top `CMakeLists.txt`, `src/CMakeLists.txt`): as the Windows build, `-fno-strict-aliasing`
(clang-cl and MSVC do no type-based alias analysis; the runtime and the recompiled code read guest memory through
casts), `-ffp-contract=off -fno-fast-math` (`/fp:precise`), `-fno-stack-protector` (`/GS-`), `-O2`
(`cmake/toolchain-linux-clang.cmake`; `register_functions.cpp` at `-O0`). PCSX2's GS keeps its own
`-ffp-contract=fast`. No debug UI on Linux.

Host packages: X11, Xrandr/Xinerama/Xcursor/Xi headers, GL headers, Vulkan loader, `libshaderc-dev` (the GS compiles
its GLSL shaders through libshaderc at run time, `dlopen("libshaderc.so.1")`). `libpng-dev` is not installed (it
would downgrade the host's newer libpng16 from a PPA): without its headers the GS leaves out PNG texture replacements
and dumps (`PCSX2GS_NO_PNG`, `thirdparty/pcsx2-gs/compat/PngLoader.inl`); DDS replacements still load.

Host code: `src/main.cpp` sets environment variables with `setenv` and gives new threads a 16 MB stack
(`pthread_setattr_default_np`; toa.exe's `/STACK` does that on Windows, glibc's default is 8 MB): the game thread is
a `std::thread` and deep guest call chains run on it. The build folder is outside the repository, so besides the
folders above the exe toa also looks in the source tree it was configured from (`TOA_SOURCE_ROOT`) for `disc/`, and
takes the disc image next to it (`Tales of the Abyss (USA).iso`); `--disc`/`--iso`, `TOA_DISC`/`TOA_ISO`
override both. The runtime already had POSIX paths for the rest (raylib/GLFW
window and keyboard, miniaudio sound, X11 child window for the GS, POSIX threads and files); without a vblank source
on Linux `host_vsync.cpp` reports none and the frame pacing uses its timer.

## Running headless

```sh
python3 tools/local/boot-test/boot.py 120 PS2X_STATE_LOAD_AT=30:build/states/luke-room-walk.state TOA_STATUS=10
```

The test tools start `toa` through `gamehost.py`, which on Linux:

- starts a private `Xvfb -displayfd` (1280x1024x24) on the first game start of a tool process and stops it when the
  tool ends; `TOA_TEST_DISPLAY=:N` uses a running X server instead;
- gives the game Mesa's lavapipe (`VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json`) when the host has no GPU
  render node, and `TOA_DISC=<repo>/disc`, `TOA_ISO=<repo>/../Tales of the Abyss (USA).iso` (the exe is outside the
  repository, so it cannot find them from its own folder as toa.exe does);
- starts it in its own process group (`kill_tree` ends the group), at `nice 10` for "below normal", with
  `PR_SET_PDEATHSIG` (no game outlives the tool) and `PR_SET_PTRACER_ANY` (any process of the user may read its
  memory: Yama's `ptrace_scope` is 1 on the host, which otherwise allows only the parent);
- hides the host's sound server from the game (`PULSE_SERVER`, `PIPEWIRE_REMOTE` lead nowhere): the build host's
  PipeWire belongs to the user's desktop session, so miniaudio plays to its null device (`TOA_TEST_AUDIO=1` keeps it);
- takes screenshots with `xwd -id` of the game's X window (found by `_NET_WM_PID`, which GLFW sets) and converts them
  to PNG itself; presses keys with `xdotool keydown/keyup`; reads CPU times from `/proc`.

EE RAM: `guest-watch/watch.py` finds the 32 MB writable mapping whose bytes at 0x100100 match the executable in
`/proc/<pid>/maps` and reads it with `pread` on `/proc/<pid>/mem`. Writes go through the pad FIFO's `!poke` (on the
EE thread), as on Windows.

`guest-watch/watch.py <address>` (who writes an address) attaches gdb with a hardware watchpoint
(`guest-watch/gdbwatch.py`) instead of the Win32 debugger.

`host-profile/profile.py` samples the threads through ptrace (`profile_linux.py`; `perf` is closed to users on this
host: `kernel.perf_event_paranoid` is 4). Not ported: `launcher-shots` (the launcher is Windows-only).

## lavapipe

With PCSX2's default blending accuracy ("basic", level 1: some blending done in the fragment shader with the frame
buffer as input) the manor garden (`garden-bridge`, `manor-garden`) comes out completely black on lavapipe, in the
GS's own snapshot too (`PS2X_PCSX2_SNAPSHOT_DIR`), while Luke's room, the hall, a battle and the world map draw. The
EE and VU1 side is right: the built-in GS (`PS2X_GS_RENDERER=nativo`) draws the garden, and so does PCSX2's GS with
`PS2X_PCSX2_BLENDING=0` (minimum), which the test tools therefore set on hosts without a GPU (`gamehost.game_env`,
`setdefault`: an explicit value wins). Likely lavapipe and PCSX2's shader blending (`VK_EXT_rasterization_order_
attachment_access` / `VK_EXT_attachment_feedback_loop_layout`, `GSDeviceVK.cpp`); the PC (Direct3D) is not affected.
Not investigated further.

