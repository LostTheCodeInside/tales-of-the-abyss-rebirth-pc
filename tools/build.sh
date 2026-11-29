#!/bin/sh
# The standard build on the build host, under tools/locked.sh (one build at a time): generate.sh recompiles into
# generated/, then Ninja builds the targets in ~/toa/build-clang (clang-cl, the Windows exes) at low priority, or with
# --linux in ~/toa/build-linux-game (the Linux toa the test tools run headless, docs/findings/012-linux.md).
# Usage: sh tools/build.sh [--linux] [--no-generate] [target...]
#        (default targets: toa toa_launcher; with --linux: toa vu1_gpu_check, the checker the VU1 gates run, which
#        links the same generated VU1 code and native routines and would otherwise go stale)
# BUILD_DIR, TOOLS and JOBS override the build folder, ~/toa/build-linux/bin and 4; TOA_LOCK_LABEL names the holder
# in build/remote/lock/owner.
set -eu
cd "$(dirname "$0")/.."
if [ "${TOA_LOCK_HELD:-}" != 1 ]; then
    exec sh tools/locked.sh sh tools/build.sh "$@"
fi

generate=1
linux=0
while [ $# -gt 0 ]; do
    case "$1" in
        --no-generate) generate=0 ;;
        --linux) linux=1 ;;
        *) break ;;
    esac
    shift
done
if [ "$linux" = 1 ]; then
    build_dir=${BUILD_DIR:-$HOME/toa/build-linux-game}
    [ $# -eq 0 ] && set -- toa vu1_gpu_check
else
    build_dir=${BUILD_DIR:-$HOME/toa/build-clang}
    [ $# -eq 0 ] && set -- toa toa_launcher
fi

if [ "$generate" = 1 ]; then
    TOOLS=${TOOLS:-$HOME/toa/build-linux/bin} nice -n 10 sh tools/generate.sh
fi
nice -n 10 cmake --build "$build_dir" --target "$@" -j "${JOBS:-4}"
