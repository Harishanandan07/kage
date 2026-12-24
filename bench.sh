#!/bin/sh
# bench.sh - the two numbers for the README / resume.
#   1. Average container start time over 100 runs of `true`.
#   2. Batch speed-up: 50 jobs of `sleep 0.2` with --workers 1 vs --workers 4.
# Usage: sudo ./bench.sh            (same rootfs choice as tests/run_all.sh)
set -eu
cd "$(dirname "$0")"
KAGE=./kage
[ "$(id -u)" -eq 0 ] || { echo "run as root: sudo $0" >&2; exit 1; }
[ -x "$KAGE" ] || make >/dev/null

if [ -n "${KAGE_ROOTFS:-}" ]; then
    ROOTFS="$KAGE_ROOTFS"; RO="${KAGE_RO_FLAGS:-}"
elif [ -x ./rootfs/usr/bin/python3 ]; then
    ROOTFS=./rootfs; RO=""
else
    ROOTFS=./rootfs-lite; RO="--ro /usr:/usr"
    [ -d "$ROOTFS/proc" ] || ./scripts/make_rootfs.sh --lite "$ROOTFS" >/dev/null
fi
TMP=$(mktemp -d /tmp/kage-bench.XXXXXX)
trap 'rm -rf "$TMP"' EXIT

N=100
echo "[KAGE] starting $N containers running 'true'..."
# "container started in X ms" = clone() until exec of the command.
# Total = whole `kage run` process (parse args, cgroup create, namespaces,
# mounts, run, wait, cgroup delete) measured from outside.
t0=$(date +%s%N)
i=0
while [ $i -lt $N ]; do
    $KAGE run --rootfs "$ROOTFS" $RO -- true 2>> "$TMP/start.log"
    i=$((i + 1))
done
t1=$(date +%s%N)
start_avg=$(grep -o 'started in [0-9]*' "$TMP/start.log" | awk '{s += $3} END {printf "%.1f", s / NR}')
total_avg=$(awk -v a="$t0" -v b="$t1" -v n="$N" 'BEGIN {printf "%.1f", (b - a) / 1e6 / n}')
echo "  average start (clone -> exec) : $start_avg ms"
echo "  average full 'kage run true'  : $total_avg ms"

echo "[BATCH] 50 jobs of 'sleep 0.2', workers 1 vs 4..."
mkdir -p "$TMP/w"
: > "$TMP/jobs.txt"
i=1
while [ $i -le 50 ]; do
    echo "job$i|$TMP/w|sleep 0.2" >> "$TMP/jobs.txt"
    i=$((i + 1))
done
wall() { tail -n 1 "$1" | sed 's/.*"wall_ms":\([0-9]*\).*/\1/'; }
$KAGE batch "$TMP/jobs.txt" --rootfs "$ROOTFS" $RO --workers 1 --quiet --out "$TMP/w1.jsonl" 2>/dev/null
$KAGE batch "$TMP/jobs.txt" --rootfs "$ROOTFS" $RO --workers 4 --quiet --out "$TMP/w4.jsonl" 2>/dev/null
w1=$(wall "$TMP/w1.jsonl")
w4=$(wall "$TMP/w4.jsonl")
echo "  workers 1 : $w1 ms"
echo "  workers 4 : $w4 ms"
awk -v a="$w1" -v b="$w4" 'BEGIN {printf "  speed-up  : %.2fx\n", a / b}'
echo "  ($(nproc) CPUs on this machine)"
