@echo off
rem Builds Tales of the Abyss from your disc image: extracts the program, recompiles it and builds toa.exe.
rem   build.bat                     uses "..\Tales of the Abyss (USA).iso"
rem   build.bat generate            stops once generated\ is up to date (tools\remote_build.py compiles elsewhere)
rem   set DISC=path\to\image.iso    to use another location
setlocal
cd /d "%~dp0"
if not defined DISC set "DISC=..\Tales of the Abyss (USA).iso"
set "CMAKE=cmake"
where cmake >nul 2>nul || set "CMAKE=%ProgramFiles%\CMake\bin\cmake.exe"

if not exist "%DISC%" (
    echo Disc image not found: "%DISC%"
    echo Put your Tales of the Abyss ^(USA, SLUS-21386^) image there, or set DISC=path\to\image.iso first.
    goto :fail
)
rem extract refuses any other disc: SYSTEM.CNF must boot SLUS_213.86 and every file must match the retail disc.
python tools\disc.py extract "%DISC%" disc || goto :fail
"%CMAKE%" -S . -B build -G "Visual Studio 17 2022" -A x64 || goto :fail
"%CMAKE%" --build build --config Release --target ps2_recomp vu1_recomp --parallel || goto :fail
python tools\prep_elf.py disc\SLUS_213.86 build\SLUS_213.86.elf || goto :fail
for %%o in (BTL SKIT FIELD SFD) do (
    python tools\ovl2elf.py disc\OV_PDVD_%%o_US.OVL build\OV_PDVD_%%o_US.elf || goto :fail
)

rem Function maps: the functions only reached through pointers (each module also searches the others' data).
set "OVLS=build\OV_PDVD_BTL_US.elf build\OV_PDVD_SKIT_US.elf build\OV_PDVD_FIELD_US.elf build\OV_PDVD_SFD_US.elf"
python tools\funcmap.py build\SLUS_213.86.elf build\toa_functions.csv %OVLS% || goto :fail
for %%o in (btl skit field sfd) do (
    python tools\funcmap.py build\OV_PDVD_%%o_US.elf build\ovl_%%o_functions.csv build\SLUS_213.86.elf || goto :fail
)

rem The recompiler writes into build\recomp-out\; only the files that changed reach generated\, so the next build
rem compiles only those.
if exist build\recomp-out rd /s /q build\recomp-out
if exist build\recomp-out (echo build\recomp-out is in use and cannot be replaced. & goto :fail)
echo Recompiling (logs: build\recomp*.log)...
build\bin\Release\ps2_recomp.exe recomp\toa.toml > build\recomp.log 2>&1 || goto :fail
for %%o in (btl skit field sfd) do (
    build\bin\Release\ps2_recomp.exe recomp\ovl_%%o.toml > build\recomp_%%o.log 2>&1 || goto :fail
)
rem ee_native.cpp's routines made from recompiled functions (generated\ee_native).
rem They are made from the exact form of their functions (ram_fast = "off"), also when recomp\toa.toml has "fast":
rem tools\recomp_variant.py writes that toml copy, recompiled into build\recomp-exact only for this.
python tools\recomp_variant.py recomp\toa.toml build\toa_exact.toml build/recomp-exact || goto :fail
if exist build\recomp-exact rd /s /q build\recomp-exact
build\bin\Release\ps2_recomp.exe build\toa_exact.toml > build\recomp_exact.log 2>&1 || goto :fail
python tools\gen_local.py build\recomp-exact build\recomp-out\ee_native\ee_native_gen.inc > build\gen_local.log || goto :fail
rd /s /q build\recomp-exact
rem The VU1 microprograms as C++: every program the executables upload (tools\vu1_scan.py), with the images recorded
rem with PS2X_VU1_CAPTURE=build\vu1-capture (docs\BUILDING.md) when that folder exists.
python -I tools\vu1_scan.py disc build\vu1-images build\vu1-capture > build\vu1_scan.log || goto :fail
build\bin\Release\vu1_recomp.exe build\vu1-images build\recomp-out\vu1 > build\vu1_recomp.log 2>&1 || goto :fail
python tools\sync_tree.py build\recomp-out generated || goto :fail
if /i "%~1"=="generate" (echo Done: generated\ & exit /b 0)

rem Configure again: the game's targets exist once generated\ is filled.
"%CMAKE%" -S . -B build || goto :fail
rem One project at a time (-m:1): each game library already compiles on every core (/MP); projects in parallel on
rem top of that ran ~40 compilers on 8 cores and slowed everything down.
"%CMAKE%" --build build --config Release --target toa toa_launcher -- -m:1 || goto :fail
echo Done: build\bin\Release\toa.exe and toa_launcher.exe
exit /b 0

:fail
echo Build failed.
exit /b 1
