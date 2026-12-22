@echo off
setlocal DisableDelayedExpansion
rem Session-only preset for the US native port. A source checkout can also
rem point to an existing installation with TOA_GAME_DIR.
set "game=%TOA_GAME_DIR%"
if not defined game set "game=%~dp0"
if not defined TOA_GAME_DIR if not exist "%game%toa.exe" set "game=%~dp0build\bin\Release"
if not exist "%game%\toa.exe" (
    echo Place Play-Abyss.cmd beside toa.exe or set TOA_GAME_DIR to its folder.
    pause
    exit /b 1
)
pushd "%game%" || exit /b 1
set "PS2X_ASPECT="
set "PS2X_WIDESCREEN=21:9"
if /i "%~1"=="3440x1440" set "PS2X_WIDESCREEN=43:18"
set "TOA_FMV=native"
set "TOA_MOVIE_VIEW=1"
set "stamp=%RANDOM%-%RANDOM%"
for /f %%T in ('powershell.exe -NoProfile -Command "Get-Date -Format yyyyMMdd-HHmmss-fff"') do set "stamp=%%T"
if not exist "logs\" mkdir "logs"
set "log=logs\%stamp%-abyss.log"
if exist "logs\" (
    echo Game log is in "%CD%\%log%"
    ".\toa.exe" >"%log%" 2>&1
) else (
    echo Cannot create logs folder. Running without a log.
    ".\toa.exe"
)
set "result=%errorlevel%"
if not "%result%"=="0" (
    echo Tales of the Abyss exited with code %result%.
    pause
)
popd
exit /b %result%
