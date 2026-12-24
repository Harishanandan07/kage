
## PatchPilot

**What is tool calling? How does the agent decide what to read?**
We send the model a list of tools (name, description, JSON schema of the arguments). Instead of plain text it can
answer with a structured call like `read_file(path="mathkit/stats.py", start_line=1, end_line=40)`. Our code runs it
and sends back the result, and the model continues. It decides what to read from the issue text (function names,
failing test names, error messages), then `list_files` and `search_code` narrow it to the right file.

**Why exact-match `edit_file` instead of letting the LLM rewrite whole files?**
Rewriting a whole file costs many tokens and the model can silently drop or change unrelated lines. An exact
snippet replacement is small, reviewable, and safe: if `old_text` is not found or matches twice we refuse and
tell the model, instead of guessing which place it meant.

**Why must tests run inside a sandbox?**
The tests import code the AI just edited, and the repo itself might be untrusted. Running it directly could delete
files, read secrets or use the network. Kage runs it with no network, memory/CPU/pids limits, a timeout, and only
the workspace mounted at `/work`.

**How did you measure success, and why does it fail on the bugs it misses?**
A bug counts as fixed only if the full test suite passes inside Kage after the agent finishes — we run the tests
ourselves, we don't trust the model's word. The benchmark reports fixed/total, plus results by mutation operator and
by seed library, average tries and tool calls. Misses usually come from the model editing the wrong place (the issue
text points to a symptom, not the line), from edits that make one test pass but break another, or from hitting the
3-try / 25-call budget.

**How do you keep cost and rate limits under control?**
Max 3 tries per bug and 25 tool calls per try; file reads are capped at 200 lines and every tool result at 8000
characters; test output is cut to the last 60 lines. Results are cached per (model, bug) so a benchmark never pays
twice. HTTP 429 and 5xx responses are retried with exponential backoff (2, 4, 8, 16, 32 s), and `--workers` limits
how many agents call the API at once.

**How do you stop the model from seeing secrets or files outside the repo?**
Every path goes through `safe_path`: absolute paths and `..` are rejected, symlinks are resolved and the result must
still be inside the workspace, and `.env` / `.git` are hidden from listing, reading and search. The answer key in
`bug.json` (file, line, operator) is never put in the prompt — a unit test checks that.

**Why is `llm.py` behind one `chat()` function?**
So the model is swappable: Gemini, any OpenAI-compatible API, or a scripted fake model for tests. The agent code does
not change; only the translation of messages and tool calls differs per provider.

## Kage

**What is a container? How is it different from a virtual machine?**
A container is just a normal Linux process that the kernel shows a restricted view of the
system (namespaces) and limits in resources (cgroups). It shares the host kernel. A VM runs
its own kernel on emulated hardware through a hypervisor. So containers start in
milliseconds (Kage: ~2.4 ms to exec) and use little memory, but isolation is weaker: one
kernel bug can affect every container.

**What does each namespace isolate? Why does PID 1 inside the box matter?**
PID: process numbers (the box sees only its own processes). UTS: hostname. Mount: the
mount table, so our bind mounts and chroot don't affect the host. Network: interfaces,
routes, ports (a new one has only a down loopback, so no network). PID 1 matters because
when PID 1 of a namespace dies, the kernel kills every other process in it — so killing
one PID cleans up the whole box, including background children. PID 1 also ignores
signals it has no handler for, and reaps orphans.

**How do cgroups enforce memory and CPU limits? How do you detect an OOM kill?**
A cgroup is a directory; writing `memory.max` sets a hard limit — when the group goes
over and the kernel can't reclaim memory, the OOM killer kills a process in that group.
`cpu.max = "50000 100000"` lets the group run 50 ms per 100 ms period (half a core); the
scheduler throttles it after that. `pids.max` makes fork() fail. To detect OOM, read
`memory.events` and check the `oom_kill` counter (v1: `memory.oom_control`). The exit
signal alone (SIGKILL) isn't enough, because a timeout also uses SIGKILL.

**Why must the parent enforce the timeout?**
The code inside is untrusted. If the child set its own alarm it could ignore or block the
signal, fork, or loop forever. The parent is outside the box, so it polls
`waitpid(WNOHANG)` with a monotonic clock and SIGKILLs PID 1, which can't be caught.

**In batch mode, why can 40 workers be slower than 4?**
CPU-bound jobs can only use as many CPUs as exist; extra workers just wait in the run
queue while adding context switches, cache misses, memory pressure and setup cost (cgroup,
namespaces, mounts per box). On my 2-CPU VM, 16 Python jobs took 1383 ms with 2 workers
and 1273 ms with 16 — almost no gain. Sleep/IO-bound jobs do scale (3.84× with 4 workers).
With memory limits, 40 × 256 MB could also exceed RAM and cause swapping or OOM.

**What are the security limits of Kage compared to Docker?**
Kage runs as real root (no user namespace), has no seccomp syscall filter, uses chroot
instead of pivot_root, and has no cgroup/IPC namespaces or AppArmor/SELinux profile. It
does drop dangerous capabilities (CAP_SYS_ADMIN, CAP_SYS_CHROOT, ...), sets no_new_privs,
mounts everything read-only except `/work` and `/tmp`, and clears the environment. Good
enough for my own tests and AI patches, not for hostile code.

**clone() vs fork()?**
Both create a new process. `fork()` copies the parent and continues at the same point.
`clone()` lets you choose what to share or make new with flags (`CLONE_NEWPID`, etc.),
and you give it a function and a stack to run on. Namespaces need `clone()` (or
`unshare()`).

**Why can't the box see your files?**
New mount namespace + chroot: the box's `/` is the rootfs directory. Host directories
exist inside only if Kage bind-mounts them: `/work` read-write, `--ro` dirs read-only. The
mounts are private, so nothing propagates back to the host.
