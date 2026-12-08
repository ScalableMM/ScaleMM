#!/usr/bin/env bash
#
# Reserve skewed per-core memory with skew_mem.py, then run stress
# while the reservation is held, then release it.
#
# Usage:
#   sudo ./run_skewed_stress.sh RATIO [stress args...]
#
#   sudo ./run_skewed_stress.sh 50
#   sudo ./run_skewed_stress.sh 75 --vm 128 --vm-workingset 40G --vm-total-bytes 500G
#
# Env overrides:
#   HEADROOM_MIB  MiB left free in each "full" core's share   (default 8)
#   RESERVE       path to skew_mem.py                    (default ./skew_mem.py)
#   STRESS        path to stress binary                        (default ./src/stress)
#   LOGDIR        log directory                                (default ./logs)
#   TUNE_SYSCTL   1 = disable compaction of mlocked pages and NUMA balancing
#                 during the run, restore afterwards           (default 1)

set -euo pipefail

RATIO=${1:?usage: $0 RATIO [stress args...]}
shift
STRESS_ARGS=("$@")
if [ ${#STRESS_ARGS[@]} -eq 0 ]; then
    #STRESS_ARGS=(--vm 256 --vm-workingset 60G --vm-total-bytes 500G --latency)
    #STRESS_ARGS=(--vm 256 --vm-workingset 50G --vm-total-bytes 500G --latency)
    #STRESS_ARGS=(--vm 256 --vm-workingset 40G --vm-total-bytes 500G --latency)
    #STRESS_ARGS=(--vm 256 --vm-workingset 30G --vm-total-bytes 500G --latency)
    STRESS_ARGS=(--vm 256 --vm-workingset 20G --vm-total-bytes 500G --latency)
fi

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
HEADROOM_MIB=${HEADROOM_MIB:-8}
RESERVE=${RESERVE:-$SCRIPT_DIR/skew_mem.py}
# STRESS=${STRESS:-$SCRIPT_DIR/src/stress}
STRESS=${STRESS:-$(command -v stress || true)}
LOGDIR=${LOGDIR:-$SCRIPT_DIR/logs}
TUNE_SYSCTL=${TUNE_SYSCTL:-1}
READY_TIMEOUT=${READY_TIMEOUT:-900}

TS=$(date +%Y%m%d-%H%M%S)
mkdir -p "$LOGDIR"
RES_LOG=$LOGDIR/reserve-r${RATIO}-$TS.log
STRESS_LOG=$LOGDIR/stress-r${RATIO}-$TS.log
MEM_LOG=$LOGDIR/meminfo-r${RATIO}-$TS.log
READY=$(mktemp -u /tmp/skewed_ready.XXXXXX)

[ "$(id -u)" -eq 0 ] || { echo "Run as root." >&2; exit 1; }
[ -f "$RESERVE" ] || { echo "Not found: $RESERVE" >&2; exit 1; }
# [ -x "$STRESS" ]  || { echo "Not executable: $STRESS" >&2; exit 1; }
[ -n "$STRESS" ] && [ -x "$STRESS" ] || { echo "stress not found (set STRESS=/path/to/stress)" >&2; exit 1; }

# Root normally has CAP_IPC_LOCK, so a failure here is only a warning.
ulimit -l unlimited 2>/dev/null || echo "[!] Could not raise memlock limit; continuing" >&2

# ---- sysctl tuning (restored on exit) -------------------------------------
SYSCTLS=(/proc/sys/vm/compact_unevictable_allowed /proc/sys/kernel/numa_balancing)
declare -A OLD_SYSCTL=()

if [ "$TUNE_SYSCTL" = 1 ]; then
    for f in "${SYSCTLS[@]}"; do
        if [ -w "$f" ]; then
            OLD_SYSCTL[$f]=$(cat "$f")
            echo 0 > "$f"
        fi
    done
fi

# ---- cleanup ---------------------------------------------------------------
RES_PID=""

cleanup() {
    set +e
    if [ -n "$RES_PID" ] && kill -0 "$RES_PID" 2>/dev/null; then
        echo "[*] Releasing reserved memory..."
        kill -TERM "$RES_PID"
        wait "$RES_PID"
    fi
    rm -f "$READY"
    for f in "${!OLD_SYSCTL[@]}"; do
        echo "${OLD_SYSCTL[$f]}" > "$f"
    done
}
trap cleanup EXIT
trap 'exit 130' INT TERM

snapshot() {
    {
        echo "==== $1 ($(date +%T)) ===="
        grep -H "MemFree" /sys/devices/system/node/node*/meminfo
        cat /proc/buddyinfo
        echo
    } >> "$MEM_LOG"
}

# ---- 1. reserve ------------------------------------------------------------
echo "[*] Ratio ${RATIO}%: starting reservation (log: $RES_LOG)"
snapshot "before reserve"

python3 -u "$RESERVE" \
    --ratio "$RATIO" \
    --headroom-mib "$HEADROOM_MIB" \
    --ready-file "$READY" \
    > "$RES_LOG" 2>&1 &
RES_PID=$!

SECONDS=0
while [ ! -e "$READY" ]; do
    if ! kill -0 "$RES_PID" 2>/dev/null; then
        wait "$RES_PID" || true
        RES_PID=""
        echo "[!] skew_mem.py exited before the reservation completed:" >&2
        tail -n 20 "$RES_LOG" >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$READY_TIMEOUT" ]; then
        echo "[!] Reservation not ready after ${READY_TIMEOUT}s" >&2
        exit 1
    fi
    sleep 1
done

echo "[*] Reservation ready after ${SECONDS}s"
# grep -E "^NUMA|Full|Empty [0-9]|Node total|Total reservation" "$RES_LOG" || true
grep -E "^NUMA|^  Full|^  Empty [0-9]|Node total|Total reservation" "$RES_LOG" || true
snapshot "after reserve"

# ---- 2. stress -------------------------------------------------------------
echo "[*] Running: $STRESS ${STRESS_ARGS[*]} (log: $STRESS_LOG)"

set +e
"$STRESS" "${STRESS_ARGS[@]}" 2>&1 | tee "$STRESS_LOG"
RC=${PIPESTATUS[0]}
set -e

snapshot "after stress"

# The reservation must survive the whole run, otherwise the skew was lost
# partway (e.g. OOM killer took a reserve worker).
if ! kill -0 "$RES_PID" 2>/dev/null; then
    RES_PID=""
    echo "[!] Reservation died during stress -- results are NOT valid." >&2
    tail -n 20 "$RES_LOG" >&2
    exit 1
fi

echo "[*] stress exit code: $RC"
exit "$RC"

