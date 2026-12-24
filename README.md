# Kage — a container runtime in C

> `kage run` traps untrusted code in a safe box.
> `kage batch` runs many boxes at once.

<!-- Demo GIF goes here: docs/kage-demo.gif -->

Kage (影, "shadow") is a small container runtime written from scratch in plain C
(~1,500 lines, no libraries). It is the sandbox of a four-project AI bug-fixing
pipeline ([Kage](https://github.com/Harishanandan07/kage),
[PatchPilot](https://github.com/Harishanandan07/patchpilot),
[BugForge](https://github.com/Harishanandan07/bugforge),
[Mission Control](https://github.com/Harishanandan07/mission-control)) and runs
all of its untrusted code: repository tests, mutated code from BugForge and
AI-written patches from PatchPilot. None of that code runs outside Kage.

It uses the same Linux kernel features as Docker: **namespaces** (what a
process can *see*), **chroot + mounts** (which files it can reach) and
**cgroups** (how much it can *use*).

## Real numbers

Measured with `sudo ./bench.sh` on an Ubuntu 24.04 VM (2 CPUs, kernel 6.18,
cgroup v1, lite rootfs):

| What | Result |
|---|---|
| Average container start (clone → exec), 100 runs of `true` | **2.4 ms** |
| Average full `kage run -- true` (incl. cgroup create + delete) | **13.9 ms** |
| `kage batch`, 50 × `sleep 0.2`, `--workers 1` | 10,943 ms |
| `kage batch`, 50 × `sleep 0.2`, `--workers 4` | 2,849 ms → **3.84× speed-up** |

Why more workers is not always faster (16 CPU-bound Python jobs, `--cpu 1`,
2-CPU machine):

| workers | 1 | 2 | 4 | 16 |
|---|---|---|---|---|
| wall time | 2709 ms | 1383 ms | 1293 ms | 1273 ms |

Sleeping jobs scale almost perfectly because they wait, not compute. CPU-bound
jobs stop getting faster once every CPU is busy (here: 2). After that, extra
workers only add memory use, context switches and cgroup setup cost.

## How it works

```
  sudo kage run --mem 256M --timeout 60 --mount ./repo:/work -- python3 -m pytest
        |
        v
  +---------------- kage (parent, on the host) -----------------+
  | 1. mkdir /sys/fs/cgroup/.../kage-<pid>, write limits         |
  | 2. clone(CLONE_NEWPID|NEWUTS|NEWNS|NEWNET)  ---------+       |
  | 3. write child pid into cgroup.procs, say "go"       |       |
  | 4. poll waitpid(WNOHANG) every 10 ms                 |       |
  |    timeout? -> SIGKILL PID 1 (kills the whole box)   |       |
  | 5. read OOM counter, rmdir cgroup, print report      |       |
  +------------------------------------------------------|-------+
                                                         v
  +---------------- the box (child, new namespaces) -------------+
  | hostname "kage"         (UTS namespace)                      |
  | I am PID 1              (PID namespace)                      |
  | only a down "lo"        (network namespace)                  |
  | mounts private -> bind /work (rw), --ro dirs (ro),           |
  |   tmpfs /tmp and /dev, rootfs read-only   (mount namespace)  |
  | chroot(rootfs), chdir /work, mount fresh /proc               |
  | drop dangerous capabilities, clean environment               |
  | execvp("python3", ...)                                       |
  +--------------------------------------------------------------+

  kage batch jobs.txt --workers 4
     parent ── fork ──> worker 1 ──> kage_run(job 1)  ─┐
            ── fork ──> worker 2 ──> kage_run(job 2)   │ result struct
            ── fork ──> worker 3 ──> kage_run(job 3)   │ back through
            ── fork ──> worker 4 ──> kage_run(job 4)  ─┘ a pipe
     waitpid(-1) -> one finished -> write JSON line -> fork next job
```

Source files:

| File | Job |
|---|---|
| `src/main.c` | command-line parsing, `--help` |
| `src/run.c` / `run.h` | one box: clone, namespaces, mounts, chroot, timeout, exit status |
| `src/cgroup.c` / `cgroup.h` | cgroup v2 (and v1 fallback): limits, OOM detection, cleanup |
| `src/batch.c` / `batch.h` | worker pool for `kage batch` |
| `src/report.c` / `report.h` | human and JSON exit reports |
| `scripts/make_rootfs.sh` | builds the root filesystem |
| `tests/run_all.sh` | 57 real tests across all 7 milestones |
| `bench.sh` | the numbers above |

## Build and run (WSL2 Ubuntu)

```sh
sudo apt install build-essential debootstrap
cd ~/kage                   # keep the repo in the Linux home, never under /mnt/c
make                        # gcc -Wall -Wextra -O2, no warnings
```

### cgroup v2 on WSL

Kage prefers cgroup v2. Check with `mount | grep cgroup2`. If
`/sys/fs/cgroup` is not `cgroup2`, add this to `C:\Users\<you>\.wslconfig`
and run `wsl --shutdown` in PowerShell:

```
[wsl2]
kernelCommandLine = cgroup_no_v1=all
```

Kage picks the version automatically: v2 if `/sys/fs/cgroup/cgroup.controllers`
exists and lists `memory`, otherwise v1. Force one with `KAGE_CGROUP=v1` or
`KAGE_CGROUP=v2`.

### Root filesystem

Full mode (recommended on WSL, needs internet once, a few minutes):

```sh
sudo ./scripts/make_rootfs.sh            # debootstrap jammy + python3 + pytest into ./rootfs
sudo ./kage run -- python3 -m pytest --version
```

Lite mode (no debootstrap, no internet): an empty skeleton; the host's `/usr`
is bind-mounted **read-only** at run time:

```sh
sudo ./scripts/make_rootfs.sh --lite     # -> ./rootfs-lite
sudo ./kage run --rootfs ./rootfs-lite --ro /usr:/usr -- python3 -V
```

### Try it

```sh
sudo ./kage run -- echo hi                         # milestone 1
sudo ./kage run -- hostname                        # kage
sudo ./kage run -- sh -c 'echo $$'                 # 1
sudo ./kage run --mount ./myrepo:/work --json -- python3 -m pytest -q
sudo ./kage run --mem 64M -- python3 -c "x = bytearray(10**9)"   # status oom
sudo ./kage run --timeout 2 -- sleep 100                         # status timeout
sudo make test                                     # all tests
sudo ./bench.sh                                    # benchmark
```

## CLI reference

```
kage run   [--mem 256M] [--cpu 0.5] [--pids 64] [--timeout 60]
           [--rootfs ./rootfs] [--mount HOST_DIR:/work] [--ro HOST:PATH]...
           [--net] [--json] [--quiet] -- COMMAND [ARGS...]

kage batch JOBS_FILE [--workers 4] [--out results.jsonl] [--logs DIR]
           [same limits as run: --mem --cpu --pids --timeout --rootfs --ro --net --quiet]
```

| Option | Default | Meaning |
|---|---|---|
| `--mem SIZE` | `256M` | memory limit (`K`, `M`, `G`); going over it = OOM kill |
| `--cpu N` | `0.5` | CPU cores (`cpu.max = N*100000 100000`) |
| `--pids N` | `64` | max processes (stops fork bombs) |
| `--timeout SEC` | `60` | wall-clock limit, `0` = none |
| `--rootfs DIR` | `./rootfs` | becomes `/` inside, mounted read-only |
| `--mount HOST:/work` | none | the only writable host dir; the box starts in `/work` |
| `--ro HOST:PATH` | none | read-only bind mount, repeatable (max 16) |
| `--net` | off | share the host network instead of an empty one |
| `--json` | off | exit report as one JSON line on stdout (last line) |
| `--quiet` | off | no `[KAGE]` / `[BATCH]` log lines |
| `--workers N` | `4` | batch: max boxes at once |
| `--out FILE` | stdout | batch: one JSON line per job, then a summary line |
| `--logs DIR` | discard | batch: each job's stdout+stderr in `DIR/JOB_ID.log` |

Jobs file, one job per line (`#` comments and blank lines are ignored):

```
JOB_ID|HOST_WORKDIR|COMMAND
mathkit-007|/home/me/bugs/mathkit-007/repo|python3 -m pytest -q
```

`COMMAND` runs with `/bin/sh -c`, `HOST_WORKDIR` is mounted at `/work`.

### Exit report

```json
{"status":"passed","exit_code":0,"duration_ms":812,"oom_killed":false,"timed_out":false}
```

`status` is `passed` (exit 0), `failed` (non-zero exit), `timeout`, `oom` or
`error`. `exit_code` is the child's real code (`128+N` if a signal killed it,
so a timeout or OOM shows `137`). With `status: error` an `"error"` field
explains what went wrong. Batch lines start with `"id"`; the final batch line
is `{"summary":true,"total":..,"passed":..,"failed":..,"timeout":..,"oom":..,"error":..,"workers":..,"wall_ms":..}`.

### Exit codes of `kage` itself

| Code | Meaning |
|---|---|
| `0` | command passed |
| `N` | command failed with exit code N (mirrored) |
| `124` | timeout (same as coreutils `timeout`) |
| `137` | OOM-killed (128 + SIGKILL) |
| `125` | Kage error (bad option, missing rootfs, cgroup/mount failure, Ctrl-C) |
| `126` / `127` | command could not be executed / not found |
| batch: `0` / `1` | all jobs passed / at least one did not (`125` for a bad jobs file) |

## Security notes and limitations

Kage is a learning project, **not** a security boundary you should trust with
hostile code on a machine you care about. What it does:

- New PID, UTS, mount and network namespaces; private mount propagation.
- Rootfs and every `--ro` dir mounted read-only; only `/work` and an in-memory
  `/tmp` are writable. `/dev` has only `null`, `zero`, `random`, `urandom`.
- Drops dangerous capabilities from the bounding set (`CAP_SYS_ADMIN`,
  `CAP_SYS_CHROOT`, `CAP_SYS_MODULE`, `CAP_SYS_PTRACE`, `CAP_DAC_READ_SEARCH`,
  `CAP_MKNOD`, `CAP_NET_ADMIN`, ...) and sets `no_new_privs`. So the box cannot
  remount `/usr` read-write or do the classic double-chroot escape.
- Clean environment: host variables such as API keys never enter the box.
- `PR_SET_PDEATHSIG`: if Kage dies, the box dies too.

What it does **not** do (Docker does):

- **Runs as real root.** No user namespace, so uid 0 inside = uid 0 outside.
- **No seccomp filter.** Every system call is allowed.
- **chroot, not pivot_root.** The host mount tree still exists in the box's
  mount namespace (unreachable without `CAP_SYS_CHROOT`, but pivot_root would
  remove it entirely).
- No cgroup namespace or IPC namespace; the box can see the cgroup paths.
- Loopback inside the network namespace stays down (tests that open a
  localhost server will fail; `--net` shares the host network instead).
- If Kage is killed with `kill -9`, the box dies but its (empty) cgroup
  directory `kage-<pid>` is left behind; remove it with `rmdir`.
- The cgroup **v2 path is written from the kernel docs but was not tested on
  the build machine** (it only had v1). It is the default on WSL with
  `cgroup_no_v1=all`; please run `sudo make test` there.

## Concepts to explain in an interview

1. **clone() vs fork()** — both create a process; `clone()` takes flags such as
   `CLONE_NEWPID` to start the child in new namespaces, and needs its own stack.
2. **Namespaces** — PID (own process numbers, it is PID 1), UTS (own hostname),
   mount (own mount table), network (own interfaces: only a down loopback).
3. **chroot + bind mounts** — the box's `/` is the rootfs; host dirs appear only
   if we bind-mount them, read-only unless it is `/work`.
4. **cgroups** — `memory.max`, `cpu.max`, `pids.max`; the kernel OOM-kills on
   overflow and counts it in `memory.events` (`oom_kill`).
5. **Parent-enforced timeout** — the child is untrusted, so the parent polls
   `waitpid(WNOHANG)` with `CLOCK_MONOTONIC` and SIGKILLs PID 1, which takes
   the whole PID namespace down.
6. **Worker pools** — fork N workers, `waitpid(-1)` for whichever finishes
   first, start the next; more workers than CPUs does not help CPU-bound jobs.
