
## PatchPilot — 2026-12-22

**What we built.** All 7 PatchPilot milestones in one go: issue loading (GitHub + local `bug.json`), the six tools with
path safety, the LLM loop, tests through Kage via `sandbox.py` with retries, branch/commit/push/PR, `fix-local` +
`bench` with caching and a process pool, and JSONL events for Mission Control. 59 unit tests.

**Why this approach.**
- *Standard library only.* `urllib` instead of `requests` / the Gemini SDK, and a 20-line `.env` loader instead of
  python-dotenv. Zero installs, and every HTTP request is visible in our own code.
- *Provider interface.* `chat(messages, tools)` with a neutral message format; Gemini, OpenAI-compatible and a scripted
  fake model plug in behind it. The scripted model made it possible to test the whole loop (and Kage) without any API key.
- *Exact-match `edit_file`.* Refuses edits whose `old_text` matches 0 or 2+ times, and tells the model why.
- *Verify ourselves.* The model saying "done" means nothing; only a passing test run inside Kage counts.
- *Fresh conversation per attempt*, with the failed test output pasted in. Edits are kept.
- *Cache file per (model, bug)* in `results/cache/<model>/<bug>.json`, written as soon as a bug finishes, so an
  interrupted benchmark never redoes paid work. API/setup errors are not cached.
- *Token via `GIT_ASKPASS`* so it never appears in URLs, `ps` output or `.git/config`.

**Problems we hit.**
- Gemini rejects an OBJECT schema with empty `properties`, so `run_tests` (no arguments) is declared without `parameters`.
- Gemini 2.5 returns `thoughtSignature` on function-call parts; we keep the model's raw parts and send them back unchanged.
- Gemini wants all function results for one turn in a single `user` content with several `functionResponse` parts;
  the converter groups consecutive tool messages.
- When tests passed mid-loop, the model never got to call `finish`, so the PR had no summary. Fixed with one extra
  cheap turn asking for a summary.
- pytest tried to collect the deliberately buggy example repos; `pytest.ini` limits it to `tests/`.
- Live Gemini and live GitHub could not be reached from the build machine: both are unit-tested against recorded
  sample payloads / a mocked HTTP opener, and must be tried for real on WSL.

**Integration with Kage.** Developed with `PP_SANDBOX=none` first, then switched to real Kage once it was done.
`sandbox.py` passes `--json --quiet`, an absolute `--rootfs` (Kage's default is relative to the current folder),
and `--ro /usr:/usr` automatically when only the lite rootfs exists. Result: `bench examples/bugs --workers 2` with
the scripted provider fixed 3 of 4 (75%), 8 caged test runs averaging 52 ms; inside the box hostname is `kage`,
PID is 1, `/home` does not exist. Second run: 4 cached, 0 re-run. 61 tests pass (2 use real Kage).

## Kage — 2026-12-22

Built all 7 milestones in one go on an Ubuntu 24.04 VM (root, kernel 6.18, 2 CPUs,
hybrid cgroups: v1 controllers + an empty cgroup2). Plain C, gcc `-Wall -Wextra -O2`,
zero warnings, no libraries. `sudo make test`: **57/57 passed**.

**Per milestone — what and why**
1. *Child process.* `clone()` with a 1 MB malloc'd stack (pass the top: stacks grow
   down) + `waitpid()`. clone instead of fork because only clone takes namespace flags.
2. *PID + UTS.* `CLONE_NEWPID | CLONE_NEWUTS`, `sethostname("kage")`. Test: `echo $$` is 1
   and `/proc` lists only PID 1.
3. *Mount ns + chroot.* `MS_REC|MS_PRIVATE` on `/` first (systemd makes `/` shared, so
   mounts would leak back to the host). Rootfs is bind-mounted onto itself and remounted
   read-only; `/work` is the only writable host dir; fresh `/proc`; tmpfs `/tmp`; tiny tmpfs
   `/dev` with null/zero/random/urandom bind-mounted. chroot (not pivot_root) because it is
   one call and easy to explain; the classic double-chroot escape is blocked by dropping
   `CAP_SYS_CHROOT`.
4. *Network.* `CLONE_NEWNET` unless `--net`. Inside, `/proc/net/dev` shows only `lo` and
   `connect()` fails with "Network is unreachable".
5. *cgroups.* v2 primary (`memory.max`, `memory.swap.max=0`, `cpu.max`, `pids.max`,
   `cgroup.procs`, `memory.events oom_kill`, `cgroup.kill`), v1 fallback
   (`memory.limit_in_bytes` + `memsw`, `cpu.cfs_quota_us/period_us`, `pids.max`,
   `memory.oom_control oom_kill`, else `memory.failcnt`). Auto-detect, override with
   `KAGE_CGROUP`. The child waits on a sync pipe until the parent has put it in the cgroup,
   so limits apply before the untrusted command starts.
6. *Timeout + report.* Parent polls `waitpid(WNOHANG)` every 10 ms with `CLOCK_MONOTONIC`,
   SIGKILLs PID 1 on timeout (kernel then kills the whole PID namespace). A close-on-exec
   error pipe tells the parent whether exec worked (EOF) or setup failed (message) — that
   is also how start time is measured. JSON on stdout with `--json`, human report on stderr.
7. *Batch.* fork one worker per job, at most N alive, `waitpid(-1)` picks whoever finishes
   first; each worker sends its `kage_result` struct back through a pipe (< PIPE_BUF, so
   atomic). JSONL per job + summary line + `[BATCH] summary` on stderr.

**Extras (cheap, but big safety wins):** capability bounding-set drop (`CAP_SYS_ADMIN`
etc.) + `no_new_privs`; clean environment so API keys never enter a box;
`PR_SET_PDEATHSIG` in the box and in batch workers; SIGINT/SIGTERM kill the box and clean
the cgroup; `--ro HOST:PATH` read-only bind mounts.

**Numbers** (`sudo ./bench.sh`): start (clone→exec) **2.4 ms** avg over 100 runs, full
`kage run true` 13.9 ms; batch 50 × `sleep 0.2`: 10,943 ms with 1 worker vs 2,849 ms with
4 → **3.84×**. CPU-bound jobs stop scaling at 2 workers (= CPUs).

**Problems hit**
- No `debootstrap` and no reliable network in the build VM → `make_rootfs.sh --lite`: an
  empty skeleton (`bin -> usr/bin` symlinks, minimal `/etc` incl. `ld.so.cache`) plus
  `--ro /usr:/usr` at run time. Host Python lives in `/usr/local`, so `/usr` covers it.
  Full debootstrap mode is the default for WSL (needs `--components=main,universe`
  because `python3-pytest` is in universe).
- Without dropping `CAP_SYS_ADMIN`, root in the box could simply run
  `mount -o remount,rw /usr` and modify the host. Now there is a test for that.
- Forcing `KAGE_CGROUP=v2` here first created *regular files* in `/sys/fs/cgroup`
  (it is a tmpfs on this hybrid system) because `fopen("w")` creates files. Fixed: cgroup
  files are opened without `O_CREAT`, and v2 requires `cgroup.controllers` to exist.
- `rmdir` of a cgroup fails with EBUSY while dying processes are still inside → retry for
  up to 2 s, SIGKILLing anything listed in `cgroup.procs`.
- A first test counted `/proc` entries with `ls | grep` — that pipeline itself is 3
  processes. Switched to a single python3 process.
- **Not tested:** the cgroup v2 path (the VM's cgroup2 has no controllers; v1 path is
  tested for real). Written from the kernel's cgroup-v2 docs; run `sudo make test` on WSL
  with `cgroup_no_v1=all` to confirm. If `kage` is `kill -9`ed, its empty cgroup dir stays.
