#!/bin/sh
# Runs one command while holding the build host's build lock, the folder build/remote/lock (its owner file names
# the holder). The host has 6 cores and about 10 GB free, so only one build (generate.sh, Ninja, a configure) runs
# at a time. A lock is taken over only when its holder has ended and nothing of its process group still runs (a
# killed shell can leave its Ninja running); build/remote/lock.flock only serializes that check. Nested calls
# (TOA_LOCK_HELD=1) run the command directly. Run long builds in the background rather than under a tool timeout.
# --run inside an outer --run (TOA_RUN_SLOTS=0) fails at once with exit 2 (it would wait for a slot that never exists).
# --run: run a game (or a tool that starts one) in one of TOA_RUN_SLOTS (2) game slots instead, the flock'ed files
# build/remote/run-slot-<n>.lock that the test tools take too (gamehost.py); holding it,
# it waits up to TOA_RUN_WAIT s (60 for the CPU, 300 for memory) until the CPU is TOA_RUN_MIN_IDLE % (30) idle over 2 s and TOA_RUN_MIN_MEM_MB
# (3072) MB are available, then starts anyway. The kernel frees a slot when the last process holding it ends.
# Both run the command through tools/heavy.sh, which caps the RAM of all builds and games together.
# TOA_GAME_CPUS=<count or list> (opt-in, --run): pin the command and its game to those CPUs, a PC-like core cap.
# Usage: sh tools/locked.sh [--run] [-l label] <command> [args...]
set -u
# No file larger than 8 GB (512-byte blocks in dash): one looping test wrote 70 GB of log and filled the disk (2026-12-25).
# TOA_MAX_FILE=<blocks> or "unlimited" for a job that needs more.
ulimit -f "${TOA_MAX_FILE:-16777216}" 2>/dev/null || :
cd "$(dirname "$0")/.."
ROOT=$(pwd)
LOCK="$ROOT/build/remote/lock"

run=0
if [ "${1:-}" = "--run" ]; then
    run=1
    shift
fi
label=${TOA_LOCK_LABEL:-$(whoami)}
if [ "${1:-}" = "-l" ]; then
    label=$2
    shift 2
fi
if [ $# -eq 0 ]; then
    echo "usage: sh tools/locked.sh [--run] [-l label] <command> [args...]" >&2
    exit 2
fi

if [ "$run" = 1 ]; then
    slots=${TOA_RUN_SLOTS:-2}
    # An outer --run already holds a slot and starts its command with TOA_RUN_SLOTS=0: a second --run inside would wait
    # for a slot that never exists. Fail at once instead (running the inner one directly would put two games in one slot).
    if [ "$slots" = 0 ]; then
        echo "locked.sh: nested --run inside --run: drop the outer --run or the inner one" >&2
        exit 2
    fi
    min_idle=${TOA_RUN_MIN_IDLE:-30}
    min_mem=${TOA_RUN_MIN_MEM_MB:-3072}
    wait_max=${TOA_RUN_WAIT:-${TOA_RUN_LOAD_WAIT:-300}}
    # A busy CPU alone holds a game back for 60 s at most (the slot would only stand empty); low memory for wait_max.
    cpu_wait=${TOA_RUN_WAIT:-${TOA_RUN_LOAD_WAIT:-60}}
    # Why a new game should wait, or nothing: CPU idle over 2 s of /proc/stat (the load average counts tasks waiting
    # on swap, no CPU measure on this host) and MemAvailable.
    host_busy() {
        a=$(head -1 /proc/stat)
        sleep 2
        b=$(head -1 /proc/stat)
        printf '%s\n%s\n' "$a" "$b" | awk -v mi="$min_idle" -v mm="$min_mem" '
            { t = 0; for (i = 2; i <= 9; i++) t += $i; idle[NR] = $5; tot[NR] = t }
            END {
                d = tot[2] - tot[1]; if (d <= 0) d = 1
                id = 100 * (idle[2] - idle[1]) / d
                mem = 0
                while ((getline l < "/proc/meminfo") > 0) if (l ~ /^MemAvailable:/) { split(l, f, " "); mem = int(f[2] / 1024) }
                r = ""
                if (id < mi) r = sprintf("CPU %.0f%% idle (needs %s%%)", id, mi)
                if (mem < mm) r = r (r == "" ? "" : ", ") sprintf("%d MB available (needs %s)", mem, mm)
                print r
            }'
    }
    mkdir -p "$ROOT/build/remote/waiting"
    # 12-19 FIFO: every waiter (this script and gamehost.py) leaves build/remote/waiting/<pid>; only the oldest live
    # waiter (file mtime, ns) may take a slot, so a chain that ends one job and starts the next at once no longer jumps
    # the queue. A waiter whose process is gone is removed by whoever sees it.
    waitf="$ROOT/build/remote/waiting/$$"
    printf '%s %s %s\n' "$$" "$(date '+%Y-%m-%d %H:%M:%S')" "$label" > "$waitf" 2>/dev/null || waitf=""
    trap '[ -n "$waitf" ] && rm -f "$waitf"' EXIT
    trap 'exit 130' INT TERM HUP
    my_turn() {
        [ -n "$waitf" ] || return 0
        for w in $(ls -1tr "$ROOT/build/remote/waiting" 2>/dev/null); do
            case "$w" in *[!0-9]*) continue ;; esac
            if [ "$w" = "$$" ]; then return 0; fi
            if kill -0 "$w" 2>/dev/null; then return 1; fi
            rm -f "$ROOT/build/remote/waiting/$w"
        done
        return 0
    }
    waited=0
    while :; do
        n=0
        if ! my_turn; then n=$slots; fi
        while [ "$n" -lt "$slots" ]; do
            slot="$ROOT/build/remote/run-slot-$n.lock"
            exec 8<>"$slot"
            if flock -n 8; then
                printf '%s %s %s\n' "$$" "$(date '+%Y-%m-%d %H:%M:%S')" "$label" > "$slot"
                [ -n "$waitf" ] && rm -f "$waitf"
                waitf=""
                trap - EXIT INT TERM HUP  # holding the slot: signals behave as before the FIFO
                waited=0
                while why=$(host_busy) && [ -n "$why" ]; do
                    case "$why" in *available*) limit=$wait_max ;; *) limit=$cpu_wait ;; esac
                    if [ "$waited" -ge "$limit" ]; then
                        echo "locked.sh: starting anyway after ${waited} s: $why" >&2
                        break
                    fi
                    if [ $((waited % 60)) -eq 0 ]; then
                        echo "locked.sh: waiting up to $((limit - waited)) s for the host: $why" >&2
                    fi
                    sleep 3
                    waited=$((waited + 5))
                done
                # The command and the game it starts keep descriptor 8, and with it the slot; a test tool inside
                # takes no second one.
                if [ -n "${TOA_GAME_CPUS:-}" ]; then
                    # Opt-in PC-like core cap (no clock cap): pin the command and the game to these CPUs. The same
                    # rule as the test tools (gamehost.parse_cpus): a count (the first N) or a list; empty = every CPU.
                    cpus=$(python3 -I -c 'import os, sys; sys.path.insert(0, sys.argv[1]); import gamehost as g
c = g.parse_cpus(sys.argv[2], os.sched_getaffinity(0)); print(g.cpu_list(c) if c else "")' \
                        "$ROOT/tools/local/boot-test" "$TOA_GAME_CPUS") || exit 2
                    if [ -n "$cpus" ]; then
                        echo "[cpu-cap] game on CPUs $cpus (TOA_GAME_CPUS=$TOA_GAME_CPUS)" >&2
                        TOA_RUN_SLOTS=0 taskset -c "$cpus" sh "$ROOT/tools/heavy.sh" "$@"
                        exit $?
                    fi
                fi
                TOA_RUN_SLOTS=0 sh "$ROOT/tools/heavy.sh" "$@"
                exit $?
            fi
            exec 8>&-
            n=$((n + 1))
        done
        if [ $((waited % 60)) -eq 0 ]; then
            echo "locked.sh: waiting for a game slot, held by: $(cat "$ROOT"/build/remote/run-slot-*.lock 2>/dev/null | tr '\n' ';')" >&2
        fi
        sleep 5
        waited=$((waited + 5))
    done
fi

if [ "${TOA_LOCK_HELD:-}" = 1 ]; then
    exec "$@"
fi

# Start time of a process (field 22 of /proc/<pid>/stat), so a reused pid is not taken for the holder.
start_of() {
    sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f20
}

mkdir -p "$ROOT/build/remote"
exec 9>"$ROOT/build/remote/lock.flock"
me_start=$(start_of $$)
me_pgid=$(ps -o pgid= -p $$ | tr -d ' ')
# 12-22 FIFO for builds too: a waiter leaves build/remote/build-waiting/<pid>, only the oldest live one (file mtime, ns) may
# take the lock; before, whoever looked first after a release got it. A waiter whose process is gone is removed.
bdir="$ROOT/build/remote/build-waiting"
bwait="$bdir/$$"
mkdir -p "$bdir"
printf '%s %s %s\n' "$$" "$(date '+%Y-%m-%d %H:%M:%S')" "$label" > "$bwait" 2>/dev/null || bwait=""
trap '[ -n "$bwait" ] && rm -f "$bwait"' EXIT
trap 'exit 130' INT TERM HUP
my_build_turn() {
    [ -n "$bwait" ] && [ -e "$bwait" ] || return 0
    for w in $(ls -1tr "$bdir" 2>/dev/null); do
        case "$w" in *[!0-9]*) continue ;; esac
        if [ "$w" = "$$" ]; then return 0; fi
        if kill -0 "$w" 2>/dev/null; then return 1; fi
        rm -f "$bdir/$w"
    done
    return 0
}
waited=0
while :; do
    if ! my_build_turn; then
        [ $((waited % 60)) -eq 0 ] && echo "locked.sh: waiting for the build lock, others are first: $(cat "$LOCK/owner" 2>/dev/null)" >&2
        sleep 5
        waited=$((waited + 5))
        continue
    fi
    flock 9
    if mkdir "$LOCK" 2>/dev/null; then
        printf '%s %s %s %s %s\n' "$$" "$me_start" "$me_pgid" "$(date '+%Y-%m-%d %H:%M:%S')" "$label" > "$LOCK/owner"
        flock -u 9
        break
    fi
    owner=$(cat "$LOCK/owner" 2>/dev/null || true)
    pid=$(echo "$owner" | cut -d' ' -f1)
    pstart=$(echo "$owner" | cut -d' ' -f2)
    pgid=$(echo "$owner" | cut -d' ' -f3)
    if [ -n "$pid" ] && [ "$(start_of "$pid")" != "$pstart" ] && ! pgrep -g "$pgid" >/dev/null 2>&1; then
        echo "locked.sh: holder $pid ($owner) has ended; taking the lock over" >&2
        rm -rf "$LOCK"
        flock -u 9
        continue
    fi
    flock -u 9
    if [ $((waited % 60)) -eq 0 ]; then
        echo "locked.sh: waiting for the build lock, held by: ${owner:-<no owner file; made by hand?>}" >&2
    fi
    sleep 1 # the first in line looks every second, the others every 5 s
    waited=$((waited + 1))
done
exec 9>&-
[ -n "$bwait" ] && rm -f "$bwait"

release() {
    if [ "$(cut -d' ' -f1 "$LOCK/owner" 2>/dev/null)" = "$$" ]; then
        rm -rf "$LOCK"
    fi
}
trap release EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

[ "$waited" -gt 0 ] && echo "locked.sh: lock taken after ${waited} s" >&2
TOA_LOCK_HELD=1 sh "$ROOT/tools/heavy.sh" "$@"
