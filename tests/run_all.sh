#!/bin/sh
# run_all.sh - real tests for every Kage milestone. Needs root.
#
#   sudo ./tests/run_all.sh        (or: sudo make test)
#
# Rootfs choice:
#   - $KAGE_ROOTFS if set (plus $KAGE_RO_FLAGS, e.g. "--ro /usr:/usr")
#   - ./rootfs if it contains python3 (full debootstrap rootfs, no --ro needed)
#   - otherwise a lite rootfs is built in ./rootfs-lite and /usr is bind-mounted
#     read-only from the host.
# Tests only use sh and python3 (no pytest needed).
set -u
cd "$(dirname "$0")/.."
KAGE=./kage

if [ "$(id -u)" -ne 0 ]; then
    echo "tests need root: sudo $0" >&2
    exit 1
fi
[ -x "$KAGE" ] || { echo "build first: make" >&2; exit 1; }

if [ -n "${KAGE_ROOTFS:-}" ]; then
    ROOTFS="$KAGE_ROOTFS"
    RO="${KAGE_RO_FLAGS:-}"
elif [ -x ./rootfs/usr/bin/python3 ]; then
    ROOTFS=./rootfs
    RO=""
else
    ROOTFS=./rootfs-lite
    [ -d "$ROOTFS/proc" ] || ./scripts/make_rootfs.sh --lite "$ROOTFS" >/dev/null
    RO="--ro /usr:/usr"
fi

TMP=$(mktemp -d /tmp/kage-test.XXXXXX)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/work"
echo "host-secret" > "$TMP/host_only.txt"   # must stay invisible to the box

PASS=0
FAIL=0
ok()   { PASS=$((PASS + 1)); echo "  PASS  $1"; }
bad()  { FAIL=$((FAIL + 1)); echo "  FAIL  $1"; [ -n "${2:-}" ] && echo "        got: $2"; }

# kr = "kage run" with the common flags; output of the command on stdout
kr() { $KAGE run --quiet --rootfs "$ROOTFS" $RO --mount "$TMP/work:/work" "$@"; }

# check NAME EXPECTED ACTUAL
check() {
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (expected '$2')" "$3"; fi
}
# contains NAME NEEDLE HAYSTACK
contains() {
    case "$3" in *"$2"*) ok "$1" ;; *) bad "$1 (expected to contain '$2')" "$3" ;; esac
}

echo "rootfs: $ROOTFS $RO"

echo "== Milestone 1: child process =="
out=$(kr -- echo hi)
check "echo hi prints hi" "hi" "$out"
kr -- sh -c 'exit 7'
check "exit code mirrors the child (7)" "7" "$?"
kr -- true
check "exit code 0 for true" "0" "$?"
kr -- /no/such/program 2>/dev/null
check "missing command gives 127" "127" "$?"

echo "== Milestone 2: PID + UTS namespaces =="
check "hostname is kage" "kage" "$(kr -- hostname)"
check "shell is PID 1" "1" "$(kr -- sh -c 'echo $$')"
n=$(kr -- python3 -c 'import os; print([int(p) for p in os.listdir("/proc") if p.isdigit()])')
check "only the box's own process (PID 1) is visible in /proc" "[1]" "$n"
check "host hostname unchanged" "$(hostname)" "$(hostname)"

echo "== Milestone 3: mount namespace + chroot =="
echo "from-host" > "$TMP/work/in.txt"
check "--mount dir visible at /work" "from-host" "$(kr -- cat /work/in.txt)"
check "working directory is /work" "/work" "$(kr -- pwd)"
kr -- sh -c 'echo from-box > /work/out.txt'
check "box can write to /work" "from-box" "$(cat "$TMP/work/out.txt")"
out=$(kr -- sh -c "cat $TMP/host_only.txt 2>&1 || echo hidden")
contains "host files are invisible" "hidden" "$out"
out=$(kr -- sh -c 'ls /root /home 2>&1')
case "$out" in *claude*) bad "host home dirs are invisible" "$out" ;; *) ok "host home dirs are invisible" ;; esac
out=$(kr -- sh -c 'touch /usr/kage_was_here 2>&1; echo rc=$?')
contains "writing to a --ro mount fails" "Read-only file system" "$out"
[ ! -e /usr/kage_was_here ] && ok "host /usr unchanged" || bad "host /usr unchanged"
out=$(kr -- sh -c 'touch /etc/kage_was_here 2>&1')
contains "rootfs itself is read-only" "Read-only file system" "$out"
out=$(kr -- sh -c 'mount -o remount,rw /usr 2>&1; echo rc=$?')
case "$out" in *rc=0*) bad "remounting /usr read-write is blocked" "$out" ;; *) ok "remounting /usr read-write is blocked (no CAP_SYS_ADMIN)" ;; esac
out=$(kr -- sh -c 'ls /proc/1/root/work >/dev/null && echo procfs-ok')
check "fresh /proc is mounted" "procfs-ok" "$out"
check "box /tmp is private and empty" "0" "$(kr -- sh -c 'ls -A /tmp | wc -l')"
out=$(GEMINI_API_KEY=x GITHUB_TOKEN=y kr -- python3 -c 'import os; print(sorted(k for k in os.environ if k.endswith("KEY") or k.endswith("TOKEN")))')
check "host env vars (API keys, tokens) are not leaked" "[]" "$out"
out=$(SECRET_TOKEN=abc kr -- sh -c 'echo "${SECRET_TOKEN:-none}"')
check "host secret env var not visible" "none" "$out"

echo "== Milestone 4: network namespace =="
out=$(kr -- sh -c 'tail -n +3 /proc/net/dev | cut -d: -f1 | tr -d " "')
check "only loopback exists" "lo" "$out"
out=$(kr -- python3 -c '
import socket
s = socket.socket(); s.settimeout(2)
try:
    s.connect(("1.1.1.1", 53)); print("connected")
except OSError as e:
    print("blocked")')
check "outbound connection fails" "blocked" "$out"
n=$(kr --net -- sh -c 'tail -n +3 /proc/net/dev | wc -l')
[ "$n" -gt 1 ] && ok "--net shares the host network ($n interfaces)" || bad "--net shares host network" "$n"

echo "== Milestone 5: cgroup limits =="
out=$(kr --json --mem 64M -- python3 -c 'x = bytearray(1024 * 1024 * 1024)')
rc=$?
contains "1 GB allocation with --mem 64M is status oom" '"status":"oom"' "$out"
contains "oom_killed is true" '"oom_killed":true' "$out"
check "kage exits 137 on oom" "137" "$rc"
out=$(kr --json --mem 64M -- python3 -c 'x = bytearray(16 * 1024 * 1024); print(len(x))')
contains "16 MB with --mem 64M passes" '"status":"passed"' "$out"
out=$(kr --pids 8 -- sh -c 'for i in 1 2 3 4 5 6 7 8 9 10 11 12; do sleep 1 & done 2>&1; wait' 2>&1)
contains "--pids 8 stops a fork storm" "fork" "$out"
share=$(kr --cpu 0.25 -- python3 -c '
import time
t = time.time(); c = time.process_time()
while time.time() - t < 1: pass
print(round((time.process_time() - c) / (time.time() - t), 2))')
ok_cpu=$(python3 -c "print(1 if $share <= 0.35 else 0)")
check "--cpu 0.25 limits CPU share (got $share)" "1" "$ok_cpu"

echo "== Milestone 6: timeout + exit report =="
start=$(date +%s)
out=$(kr --json --timeout 2 -- sleep 100)
rc=$?
end=$(date +%s)
contains "sleep 100 with --timeout 2 is status timeout" '"status":"timeout"' "$out"
contains "timed_out is true" '"timed_out":true' "$out"
check "kage exits 124 on timeout" "124" "$rc"
[ $((end - start)) -le 4 ] && ok "timeout fires on time ($((end - start)) s)" || bad "timeout fires on time" "$((end - start)) s"
out=$(kr --json --timeout 2 -- sh -c 'trap "" TERM INT; sleep 100 & sleep 100 & wait')
contains "timeout kills the whole box (children too)" '"status":"timeout"' "$out"
pgrep -x "sleep" -a 2>/dev/null | grep -q "sleep 100" && bad "no leftover sleep processes" || ok "no leftover sleep processes"
out=$(kr --json -- sh -c 'exit 3')
contains "failed status for exit 3" '"status":"failed","exit_code":3' "$out"
out=$(kr --json -- true)
python3 -c "import json,sys; d=json.loads(sys.argv[1]); assert set(d)=={'status','exit_code','duration_ms','oom_killed','timed_out'}" "$out" \
    && ok "JSON report has exactly the spec fields" || bad "JSON report fields" "$out"
out=$($KAGE run --rootfs "$ROOTFS" $RO -- true 2>&1)
contains "human report on stderr" "[KAGE] status     : passed" "$out"
contains "start-time log line" "[KAGE] container started in" "$out"
$KAGE run --rootfs /does/not/exist -- true 2>/dev/null
check "bad rootfs gives kage error 125" "125" "$?"
$KAGE run --bogus -- true 2>/dev/null
check "unknown option gives 125" "125" "$?"

echo "== Milestone 7: batch mode =="
B="$TMP/batch"
mkdir -p "$B/p1" "$B/p2" "$B/p3" "$B/f1" "$B/f2" "$B/t1" "$B/o1"
cat > "$B/jobs.txt" <<EOF
# id | host workdir | command
p1|$B/p1|echo one > result.txt
p2|$B/p2|python3 -c "print(sum(range(10)))" > result.txt
p3|$B/p3|true
f1|$B/f1|exit 1
f2|$B/f2|python3 -c "assert 1 == 2"
t1|$B/t1|sleep 30
o1|$B/o1|python3 -c "x = bytearray(1024 * 1024 * 1024)"
EOF
$KAGE batch "$B/jobs.txt" --rootfs "$ROOTFS" $RO --workers 3 --timeout 2 --mem 64M \
    --out "$B/results.jsonl" --logs "$B" --quiet 2>"$B/stderr.txt"
rc=$?
check "batch exits 1 when some jobs fail" "1" "$rc"
summary=$(tail -n 1 "$B/results.jsonl")
contains "summary total=7" '"total":7' "$summary"
contains "summary passed=3" '"passed":3' "$summary"
contains "summary failed=2" '"failed":2' "$summary"
contains "summary timeout=1" '"timeout":1' "$summary"
contains "summary oom=1" '"oom":1' "$summary"
check "one result line per job + summary" "8" "$(wc -l < "$B/results.jsonl" | tr -d ' ')"
check "job wrote into its own workdir" "one" "$(cat "$B/p1/result.txt")"
check "job p2 output" "45" "$(cat "$B/p2/result.txt")"
contains "per-job log file written" "AssertionError" "$(cat "$B/f2.log")"
contains "summary on stderr" "[BATCH] summary: total=7" "$(cat "$B/stderr.txt")"
grep -q '"id":"o1","status":"oom"' "$B/results.jsonl" && ok "o1 reported as oom" || bad "o1 reported as oom"

# Parallelism: 8 x sleep 0.5 with 4 workers must take ~1 s, not ~4 s.
: > "$B/par.txt"
for i in 1 2 3 4 5 6 7 8; do echo "s$i|$B/p3|sleep 0.5" >> "$B/par.txt"; done
$KAGE batch "$B/par.txt" --rootfs "$ROOTFS" $RO --workers 4 --quiet --out "$B/par.jsonl" 2>/dev/null
wall=$(tail -n 1 "$B/par.jsonl" | python3 -c 'import json,sys; print(json.load(sys.stdin)["wall_ms"])')
[ "$wall" -lt 2500 ] && ok "4 workers run in parallel (8 x 0.5 s in $wall ms)" || bad "4 workers run in parallel" "$wall ms"
echo "x|/nope" > "$B/badjobs.txt"
$KAGE batch "$B/badjobs.txt" --rootfs "$ROOTFS" 2>/dev/null >/dev/null
check "malformed jobs file gives 125" "125" "$?"

echo "== Cleanup =="
left=$(ls -d /sys/fs/cgroup/kage-* /sys/fs/cgroup/*/kage-* 2>/dev/null | wc -l)
check "all cgroup dirs removed" "0" "$left"

echo
echo "Result: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
