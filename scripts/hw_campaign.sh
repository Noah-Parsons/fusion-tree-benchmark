#!/usr/bin/env bash
# hw_campaign.sh — the cross-hardware replication campaign (Information Systems
# revision, comment 1: "ARM, AMD, and different Intel chips").
#
# Runs a reduced, fixed version of the paper's timing campaigns on one Linux
# machine and writes everything to results/hw/<label>/. Nothing here is tuned
# per machine: the structures, seeds, key shapes and repetitions are the same
# everywhere, so the checksums must also be the same everywhere (the summary
# script checks this).
#
#   Group AF  fusion trees against the reference B-tree
#             sorted_array, btree8_bl_a64, fusion8, fusion8_bf, fusion8_c, fusion16_w
#   Group AB  the B-tree variants against the same reference
#             sorted_array, btree8_bl_a64, btree8, btree8_bl, btree8_a64, btree16_bl_a64
#   Group B   ClusterJump against its rivals (the structure set of results/nested)
#             sorted_array, btree8_bl, splus8, splus16, clusterjump, rs18_e16, pgm16, spline32
#             on uniform, clustered and nested keys
#
# Every group is run in throughput and latency mode, in 3 sessions with
# different seeds, 15 repetitions, shuffled order, pinned to one core. Group A
# was one run of ten structures in the paper's campaign; it is split in two
# here only so that it fits in 8 GB, and both halves contain the reference
# btree8_bl_a64 and sorted_array, so every ratio is still taken within one run.
#
# The largest size (2^MAXLOG keys) is chosen per group from the machine's free
# memory, from peaks measured with this harness; override with MAXLOG=.
#
# Usage (from the repository root):
#   scripts/hw_campaign.sh <label>              full campaign
#   QUICK=1 scripts/hw_campaign.sh <label>      a few-minute smoke run (not for the paper)
#
# Settings (environment variables): CPU (core to pin; default 1), REPS (15),
# SESSIONS (3), MAXLOG (auto), HW_GROUPS ("AF AB B"), STATIC (1).
set -euo pipefail

LABEL="${1:-}"
if [[ -z "$LABEL" ]]; then
    echo "usage: scripts/hw_campaign.sh <label>   e.g. pi5, pi4, haswell, tigerlake, gha-x64" >&2
    exit 2
fi
cd "$(dirname "$0")/.."

QUICK="${QUICK:-0}"
CPU="${CPU:-1}"
REPS="${REPS:-15}"
SESSIONS="${SESSIONS:-3}"
RUN_GROUPS="${HW_GROUPS:-AF AB B}"
STATIC="${STATIC:-1}"
if [[ "$QUICK" == "1" ]]; then REPS=3; SESSIONS=1; MAXLOG="${MAXLOG:-20}"; LABEL="${LABEL}-quick"; fi
NCPU=$(nproc)
if (( CPU >= NCPU )); then CPU=$((NCPU - 1)); fi

OUT="results/hw/$LABEL"
mkdir -p "$OUT"
LOG="$OUT/campaign.log"
log() { echo "$(date -Iseconds)  $*" | tee -a "$LOG"; }

thermal() {   # Raspberry Pi only: temperature and the throttling flags
    if command -v vcgencmd >/dev/null 2>&1; then
        echo "$(vcgencmd measure_temp 2>/dev/null) $(vcgencmd get_throttled 2>/dev/null)"
    fi
}

# ---- 1. record the machine --------------------------------------------------
{
    echo "label: $LABEL"
    echo "date: $(date -Iseconds)"
    echo "git commit: $(git rev-parse HEAD 2>/dev/null || echo unknown) $(git diff --quiet 2>/dev/null || echo '(uncommitted changes)')"
    echo "uname: $(uname -a)"
    echo "compiler: $(${CXX:-g++} --version | head -1)"
    echo "nproc: $NCPU   pinned cpu: $CPU"
    echo "settings: reps=$REPS sessions=$SESSIONS groups='$RUN_GROUPS' quick=$QUICK"
    echo; echo "--- lscpu"; lscpu 2>/dev/null || true
    echo; echo "--- memory"; free -m 2>/dev/null || true
    echo; echo "--- cpufreq governor"; cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null | sort | uniq -c || echo "not exposed"
    echo; echo "--- thermal (Pi)"; thermal
    if [[ -r /sys/firmware/devicetree/base/model ]]; then echo; echo "--- board"; tr -d '\0' < /sys/firmware/devicetree/base/model; echo; fi
    echo; echo "--- virtualisation"; (systemd-detect-virt 2>/dev/null || echo unknown)
} > "$OUT/machine.txt"
log "machine recorded in $OUT/machine.txt"
grep -m1 "Model name" "$OUT/machine.txt" | tee -a "$LOG" || true

# ---- 2. build and test: no timing on a build that fails its tests -----------
log "build and test"
make clean >/dev/null
make test STATIC="$STATIC" >>"$LOG" 2>&1 || { log "TESTS FAILED — see $LOG; stopping"; exit 1; }
make build/bench_pred STATIC="$STATIC" >>"$LOG" 2>&1
grep -E "failures=" "$LOG" | tail -6 | tee -a "$OUT/tests.txt" >/dev/null
log "tests passed"

# ---- 3. choose the largest size per group from free memory ------------------
# Peak resident memory measured with this harness (g++ 13, x86-64): AF 3.4 GB
# and AB 2.7 GB at 2^23, B 2.9 GB at 2^25; each extra doubling of n roughly
# doubles it. A 25% margin is left for the system.
avail_mb=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
budget_mb=$(( avail_mb * 3 / 4 ))
pick_maxlog() {   # $1 = MB needed at 2^$2
    local need=$1 lg=$2
    while (( need > budget_mb && lg > 16 )); do need=$(( need / 2 )); lg=$(( lg - 1 )); done
    while (( need * 2 <= budget_mb && lg < 25 )); do need=$(( need * 2 )); lg=$(( lg + 1 )); done
    echo "$lg"
}
declare -A MAX
MAX[AF]=${MAXLOG:-$(pick_maxlog 3500 23)}
MAX[AB]=${MAXLOG:-$(pick_maxlog 2800 23)}
MAX[B]=${MAXLOG:-$(pick_maxlog 3000 25)}
log "MemAvailable=${avail_mb} MB, budget=${budget_mb} MB; max sizes: AF 2^${MAX[AF]}, AB 2^${MAX[AB]}, B 2^${MAX[B]}"

declare -A SET
SET[AF]=sorted_array,btree8_bl_a64,fusion8,fusion8_bf,fusion8_c,fusion16_w
SET[AB]=sorted_array,btree8_bl_a64,btree8,btree8_bl,btree8_a64,btree16_bl_a64
SET[B]=sorted_array,btree8_bl,splus8,splus16,clusterjump,rs18_e16,pgm16,spline32

# Seeds: A as in results/final_v3 (20260909 + session - 1); B nested as in
# results/nested (20260910 + session - 1); B uniform and clustered as A.
seed_for() {   # $1 group, $2 keys, $3 session
    if [[ "$1" == "B" && "$2" == "nested" ]]; then echo $(( 20260910 + $3 - 1 )); else echo $(( 20260909 + $3 - 1 )); fi
}

# ---- 4. the runs ------------------------------------------------------------
configs=()
for g in $RUN_GROUPS; do
    if [[ "$g" == "B" ]]; then keyset="uniform clustered nested"; else keyset="uniform"; fi
    for k in $keyset; do for m in tput lat; do configs+=("$g:$k:$m"); done; done
done
n=${#configs[@]}
log "${n} configurations x ${SESSIONS} sessions"

for (( s = 1; s <= SESSIONS; s++ )); do
    log "session $s start  $(thermal)"
    for (( i = 0; i < n; i++ )); do
        c="${configs[$(( (i + s - 1) % n ))]}"   # rotate the order between sessions
        IFS=: read -r g k m <<< "$c"
        seed=$(seed_for "$g" "$k" "$s")
        out="$OUT/${g}_${k}_${m}_s${s}.csv"
        log "  run $out  (2^${MAX[$g]}, seed $seed)"
        ./build/bench_pred "$REPS" "${MAX[$g]}" "$CPU" "$m" shuffled "${SET[$g]}" "$seed" "$k" > "$out" 2>> "$LOG"
    done
    log "session $s done  $(thermal)"
    if (( s < SESSIONS )); then sleep 60; fi
done
log "campaign done: results in $OUT"
echo
echo "Done. Copy the folder $OUT off this machine (or commit it), then run:"
echo "    python3 analysis/hw_summary.py"
