#!/bin/sh
# Runs a heavy command (a build, a game, a test tool) in the user slice toa-heavy.slice, which caps the RAM of all
# heavy work on the build host together, so the kernel's OOM killer stops a build or a game there instead of a work
# session or the desktop (the OOM of 2026-11-02). The cap is TOA_HEAVY_MAX_MB (half of the RAM) with MemoryHigh at 90%
# of it and TOA_HEAVY_SWAP (2G) of swap; the limits are runtime only (systemctl --user set-property --runtime) and set
# again on every call. Before it starts, it waits up to TOA_HEAVY_WAIT s (600) while more than TOA_HEAVY_MAX_USED %
# (80) of the host's RAM is in use. tools/locked.sh (so tools/build.sh too) runs its command through this; nested
# calls (TOA_HEAVY_HELD=1) and hosts without a user systemd run the command directly.
# Usage: sh tools/heavy.sh <command> [args...]
set -u
if [ $# -eq 0 ]; then
    echo "usage: sh tools/heavy.sh <command> [args...]" >&2
    exit 2
fi
if [ "${TOA_HEAVY_HELD:-}" = 1 ]; then
    exec "$@"
fi

used_pct() {
    awk '/^MemTotal:/ { t = $2 } /^MemAvailable:/ { a = $2 } END { print int(100 * (t - a) / t) }' /proc/meminfo
}
max_used=${TOA_HEAVY_MAX_USED:-80}
wait_max=${TOA_HEAVY_WAIT:-600}
waited=0
while [ "$(used_pct)" -gt "$max_used" ]; do
    if [ "$waited" -ge "$wait_max" ]; then
        echo "heavy.sh: starting anyway after ${waited} s with $(used_pct)% of RAM in use" >&2
        break
    fi
    if [ $((waited % 60)) -eq 0 ]; then
        echo "heavy.sh: $(used_pct)% of RAM in use (limit ${max_used}%), waiting up to $((wait_max - waited)) s" >&2
    fi
    sleep 5
    waited=$((waited + 5))
done

total_mb=$(awk '/^MemTotal:/ { print int($2 / 1024) }' /proc/meminfo)
max_mb=${TOA_HEAVY_MAX_MB:-$((total_mb / 2))}
high_mb=$((max_mb * 9 / 10))
if command -v systemd-run >/dev/null 2>&1 &&
    systemctl --user set-property --runtime toa-heavy.slice \
        MemoryHigh="${high_mb}M" MemoryMax="${max_mb}M" MemorySwapMax="${TOA_HEAVY_SWAP:-2G}" >/dev/null 2>&1; then
    TOA_HEAVY_HELD=1 exec systemd-run --user --scope -q --collect --slice=toa-heavy.slice -- "$@"
fi
echo "heavy.sh: no user systemd here; running without the RAM cap" >&2
exec "$@"
