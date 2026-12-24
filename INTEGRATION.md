# Using Kage from PatchPilot and BugForge

## Run one repo's tests in a box

On this build machine (lite rootfs, host `/usr` bind-mounted read-only;
we are already root, so no `sudo`):

```sh
/home/claude/kage/kage run --json --quiet \
    --rootfs /home/claude/kage/rootfs-lite --ro /usr:/usr \
    --mount <WORKSPACE_DIR>:/work -- python3 -m pytest -q
```

On WSL with a full debootstrap rootfs (`sudo ./scripts/make_rootfs.sh`), drop
the `--ro` flag and use `sudo`:

```sh
sudo $KAGE_BIN run --json --quiet --rootfs <repo>/kage/rootfs \
    --mount <WORKSPACE_DIR>:/work -- python3 -m pytest -q
```

Notes for the caller:

- `<WORKSPACE_DIR>` may be relative or absolute; Kage resolves it. It is the
  only writable host directory; the box starts in `/work`.
- `--rootfs` defaults to `./rootfs` **relative to the caller's current
  directory**, so always pass an absolute `--rootfs`.
- stdout = the test output, then the JSON report as the **last line**.
  stderr = the command's stderr (and `[KAGE]` lines if you drop `--quiet`).
  Parse the last non-empty stdout line with `json.loads`.
- JSON: `{"status":"passed|failed|timeout|oom|error","exit_code":N,"duration_ms":N,"oom_killed":bool,"timed_out":bool}`
  (+ `"error":"..."` when status is `error`).
- Kage's exit code: 0 passed, child's code when failed, 124 timeout,
  137 OOM, 125 Kage error, 126/127 command not runnable/found.
- Defaults: 256M memory, 0.5 CPU, 64 pids, 60 s timeout, no network.
  Add e.g. `--timeout 120` if a suite is slow.
- The box has no network and a clean environment (no API keys leak in).
- pytest writes `.pytest_cache/` and `__pycache__/` into the workspace (as
  root). Add `-p no:cacheprovider` to skip the cache dir if you want.
- Tested here: pytest 9.1.1 on host Python 3.13 (`/usr/local/bin/python3`).

## Many jobs at once

```sh
/home/claude/kage/kage batch jobs.txt --workers 4 \
    --rootfs /home/claude/kage/rootfs-lite --ro /usr:/usr \
    --out results.jsonl --logs logs/ --quiet
```

`jobs.txt`: one `JOB_ID|HOST_WORKDIR|python3 -m pytest -q` per line (job id
without `/`). `results.jsonl`: one `{"id":...,"status":...}` line per job in
finishing order, then a `{"summary":true,...}` line. Job output goes to
`logs/JOB_ID.log`.
