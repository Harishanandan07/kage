/*
 * run.c - start one command inside a box and watch it.
 *
 * The parent (kage) and the child (the box's PID 1) cooperate like this:
 *
 *   parent                                  child (new namespaces)
 *   ------                                  ----------------------
 *   create cgroup with limits
 *   clone(NEWPID|NEWUTS|NEWNS|NEWNET) ----> starts, waits on sync pipe
 *   put child pid into the cgroup
 *   write 1 byte to sync pipe  ----------->  hostname, mounts, chroot,
 *                                            /proc, drop capabilities,
 *   read error pipe:                         execvp(command)
 *     EOF  = exec worked (start time)  <---  (pipe is close-on-exec)
 *     text = setup failed               <--- or writes an error message
 *   poll waitpid(WNOHANG) every 10 ms,
 *   SIGKILL the box on timeout
 *   read OOM counter, remove cgroup, report
 */
#define _GNU_SOURCE
#include "run.h"
#include "cgroup.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/capability.h>

#define STACK_SIZE (1024 * 1024)  /* 1 MB stack for the cloned child */

volatile int kage_stop_requested = 0;

long long kage_now_ms(void)
{
    struct timespec ts;
    /* MONOTONIC: only moves forward, unaffected by NTP / date changes,
     * so it is the right clock for measuring durations. */
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void on_signal(int sig)
{
    (void)sig;
    kage_stop_requested = 1;  /* only set a flag: safe inside a handler */
}

void kage_install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

void kage_default_opts(struct kage_opts *o)
{
    memset(o, 0, sizeof(*o));
    o->mem_bytes = 256LL * 1024 * 1024;
    o->cpu = 0.5;
    o->pids = 64;
    o->timeout_s = 60;
    o->rootfs = "./rootfs";
    o->mount_dst = "/work";
}

/* ------------------------------------------------------------------ */
/* Child side: runs inside the new namespaces                          */
/* ------------------------------------------------------------------ */

/* Data the child needs. Paths are already absolute (resolved by parent). */
struct child_args {
    const struct kage_opts *o;
    char rootfs[PATH_MAX];
    char mount_src[PATH_MAX];
    char ro_src[KAGE_MAX_RO][PATH_MAX];
    int sync_fd;   /* read end: parent says "you are in the cgroup, go" */
    int err_fd;    /* write end: we report setup errors here */
};

/* Report an error to the parent and exit. errno is appended. */
static void child_fail(int err_fd, const char *what, const char *path)
{
    char msg[512];
    int n = snprintf(msg, sizeof(msg), "%s %s: %s", what, path ? path : "",
                     strerror(errno));
    if (write(err_fd, msg, n) < 0) { /* nothing else we can do */ }
    _exit(125);
}

/* mkdir -p for a path inside the rootfs, so mount points exist. */
static int mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
        return -1;
    return 0;
}

/* Create an empty file to use as a mount point for a device node. */
static int touch(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

/* Bind-mount a host path read-only. Two steps are needed because the
 * kernel ignores MS_RDONLY on the first MS_BIND call; it only takes
 * effect on a remount. No MS_REC: submounts are NOT carried along, so
 * nothing writable sneaks in underneath. */
static int bind_ro(const char *src, const char *dst)
{
    if (mount(src, dst, NULL, MS_BIND, NULL) < 0)
        return -1;
    return mount(NULL, dst, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY |
                 MS_NOSUID | MS_NODEV, NULL);
}

/* Capabilities are root's individual super-powers. Removing these from the
 * "bounding set" means the command we exec can never have them, even
 * though it runs as uid 0. Most important:
 *   SYS_ADMIN  - would allow mount/umount, e.g. remounting /usr read-write
 *   SYS_CHROOT - classic chroot escape needs a second chroot()
 *   SYS_MODULE - loading kernel modules = owning the host
 *   DAC_READ_SEARCH - open_by_handle_at() can reach files outside the chroot
 *   MKNOD      - could create a device node for the host disk */
static const int dropped_caps[] = {
    CAP_SYS_ADMIN, CAP_SYS_CHROOT, CAP_SYS_MODULE, CAP_SYS_RAWIO,
    CAP_SYS_PTRACE, CAP_SYS_BOOT, CAP_SYS_TIME, CAP_SYS_RESOURCE,
    CAP_SYS_NICE, CAP_SYS_PACCT, CAP_SYS_TTY_CONFIG, CAP_DAC_READ_SEARCH,
    CAP_MKNOD, CAP_NET_ADMIN, CAP_NET_RAW, CAP_SYSLOG, CAP_MAC_ADMIN,
    CAP_MAC_OVERRIDE, CAP_AUDIT_CONTROL, CAP_AUDIT_WRITE, CAP_LEASE,
    CAP_WAKE_ALARM, CAP_BLOCK_SUSPEND, CAP_LINUX_IMMUTABLE,
    CAP_SETPCAP,  /* last: we need it to drop the others */
};

static int child_main(void *arg)
{
    struct child_args *a = arg;
    const struct kage_opts *o = a->o;
    char path[PATH_MAX * 2];
    char c;

    /* If kage dies (crash, kill -9), the kernel sends us SIGKILL. Since we
     * are PID 1 of the box, that takes down everything inside too. */
    prctl(PR_SET_PDEATHSIG, SIGKILL);

    /* Wait until the parent has put us in the cgroup, so the limits apply
     * before the untrusted command runs. EOF means the parent died. */
    if (read(a->sync_fd, &c, 1) != 1)
        _exit(125);
    close(a->sync_fd);

    /* UTS namespace: this hostname is only visible inside the box. */
    if (sethostname("kage", 4) < 0)
        child_fail(a->err_fd, "sethostname", NULL);

    /* We got a COPY of the host's mounts. Mark them all private first,
     * otherwise mounts we make here could propagate back to the host
     * (systemd makes "/" shared by default). */
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
        child_fail(a->err_fd, "make mounts private", "/");

    /* Bind the rootfs onto itself so it becomes a separate mount that we
     * can later make read-only without touching the host's view. */
    if (mount(a->rootfs, a->rootfs, NULL, MS_BIND, NULL) < 0)
        child_fail(a->err_fd, "bind rootfs", a->rootfs);

    /* Create all mount points first (while the rootfs is still writable). */
    const char *dirs[] = {"/proc", "/dev", "/tmp", "/work"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", a->rootfs, dirs[i]);
        if (mkdir_p(path) < 0)
            child_fail(a->err_fd, "mkdir", path);
    }

    /* --mount HOST:/work : the only writable host directory in the box. */
    if (o->mount_src) {
        snprintf(path, sizeof(path), "%s%s", a->rootfs, o->mount_dst);
        if (mkdir_p(path) < 0)
            child_fail(a->err_fd, "mkdir", path);
        if (mount(a->mount_src, path, NULL, MS_BIND, NULL) < 0)
            child_fail(a->err_fd, "bind mount", a->mount_src);
        /* nosuid/nodev: files in the work dir can't become setuid programs
         * or device nodes. */
        if (mount(NULL, path, NULL, MS_REMOUNT | MS_BIND | MS_NOSUID |
                  MS_NODEV, NULL) < 0)
            child_fail(a->err_fd, "remount", path);
    }

    /* --ro HOST:PATH : read-only host directories (e.g. /usr in lite mode). */
    for (int i = 0; i < o->n_ro; i++) {
        snprintf(path, sizeof(path), "%s%s", a->rootfs, o->ro_dst[i]);
        if (mkdir_p(path) < 0)
            child_fail(a->err_fd, "mkdir", path);
        if (bind_ro(a->ro_src[i], path) < 0)
            child_fail(a->err_fd, "read-only bind mount", a->ro_src[i]);
    }

    /* /tmp: a fresh in-memory filesystem, thrown away when the box exits.
     * Its pages count against the box's memory limit. */
    snprintf(path, sizeof(path), "%s/tmp", a->rootfs);
    if (mount("tmpfs", path, "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777,size=64m") < 0)
        child_fail(a->err_fd, "mount tmpfs", path);

    /* /dev: a tiny tmpfs with only a few harmless devices bind-mounted
     * from the host (programs expect /dev/null etc.). No disks, no tty. */
    snprintf(path, sizeof(path), "%s/dev", a->rootfs);
    if (mount("tmpfs", path, "tmpfs", MS_NOSUID, "mode=755,size=64k") < 0)
        child_fail(a->err_fd, "mount tmpfs", path);
    const char *devs[] = {"null", "zero", "random", "urandom"};
    for (size_t i = 0; i < sizeof(devs) / sizeof(devs[0]); i++) {
        char host[64];
        snprintf(host, sizeof(host), "/dev/%s", devs[i]);
        snprintf(path, sizeof(path), "%s/dev/%s", a->rootfs, devs[i]);
        if (touch(path) < 0 || mount(host, path, NULL, MS_BIND, NULL) < 0)
            child_fail(a->err_fd, "bind device", host);
    }

    /* Now freeze the rootfs itself: the box can only write to /work, /tmp. */
    if (mount(NULL, a->rootfs, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) < 0)
        child_fail(a->err_fd, "make rootfs read-only", a->rootfs);

    /* chroot changes what "/" means for this process. pivot_root would be
     * stronger (it detaches the old root completely) but needs more steps;
     * chroot is enough because we also drop CAP_SYS_CHROOT below, which
     * blocks the well-known "chroot again to escape" trick. */
    if (chroot(a->rootfs) < 0)
        child_fail(a->err_fd, "chroot", a->rootfs);
    if (chdir("/work") < 0)
        child_fail(a->err_fd, "chdir", "/work");

    /* A fresh /proc for our PID namespace: ps / ls /proc show only the
     * box's own processes, and we are PID 1. */
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) < 0)
        child_fail(a->err_fd, "mount", "/proc");

    /* Drop dangerous capabilities (see dropped_caps above). */
    for (size_t i = 0; i < sizeof(dropped_caps) / sizeof(dropped_caps[0]); i++)
        if (prctl(PR_CAPBSET_DROP, dropped_caps[i], 0, 0, 0) < 0 && errno != EINVAL)
            child_fail(a->err_fd, "drop capability", NULL);
    /* no_new_privs: setuid binaries can't give the box extra privileges. */
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);

    /* Clean environment: never leak the host's variables (API keys,
     * tokens!) into untrusted code. */
    clearenv();
    setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
    setenv("HOME", "/tmp", 1);
    setenv("LANG", "C.UTF-8", 1);
    setenv("HOSTNAME", "kage", 1);

    execvp(o->argv[0], o->argv);
    /* Only reached if exec failed. Use the shell's codes: 127 = not found,
     * 126 = found but cannot run. */
    int code = (errno == ENOENT) ? 127 : 126;
    char msg[512];
    int n = snprintf(msg, sizeof(msg), "exec %s: %s", o->argv[0], strerror(errno));
    if (write(a->err_fd, msg, n) < 0) { /* ignore */ }
    _exit(code);
}

/* ------------------------------------------------------------------ */
/* Parent side                                                          */
/* ------------------------------------------------------------------ */

static void set_error(struct kage_result *res, const char *msg)
{
    res->status = ST_ERROR;
    snprintf(res->error, sizeof(res->error), "%s", msg);
}

/* Resolve a host path to an absolute path and check it is a directory
 * (or, for --ro, any existing path). */
static int resolve(const char *in, char *out, const char *what,
                   struct kage_result *res)
{
    if (!realpath(in, out)) {
        /* %.150s: cut very long paths so the message fits in res->error */
        snprintf(res->error, sizeof(res->error), "%s %.150s: %s", what, in,
                 strerror(errno));
        res->status = ST_ERROR;
        return -1;
    }
    return 0;
}

int kage_run(const struct kage_opts *o, struct kage_result *res)
{
    memset(res, 0, sizeof(*res));
    res->exit_code = 125;

    /* Child args live on the heap: struct is large (PATH_MAX buffers). */
    struct child_args *a = calloc(1, sizeof(*a));
    char *stack = malloc(STACK_SIZE);
    if (!a || !stack) {
        set_error(res, "out of memory");
        free(a);
        free(stack);
        return -1;
    }
    a->o = o;

    struct stat st;
    if (resolve(o->rootfs, a->rootfs, "rootfs", res) < 0)
        goto out_free;
    if (stat(a->rootfs, &st) < 0 || !S_ISDIR(st.st_mode)) {
        set_error(res, "rootfs is not a directory (run scripts/make_rootfs.sh)");
        goto out_free;
    }
    if (strcmp(a->rootfs, "/") == 0) {
        set_error(res, "refusing to use / as rootfs");
        goto out_free;
    }
    if (o->mount_src && resolve(o->mount_src, a->mount_src, "mount dir", res) < 0)
        goto out_free;
    for (int i = 0; i < o->n_ro; i++)
        if (resolve(o->ro_src[i], a->ro_src[i], "ro path", res) < 0)
            goto out_free;

    /* 1. cgroup with the limits. Name it after our PID: unique per kage
     * process, also in batch mode where every worker is its own process. */
    struct kage_cgroup cg;
    char cgname[64];
    snprintf(cgname, sizeof(cgname), "kage-%d", (int)getpid());
    if (cg_create(&cg, cgname, o->mem_bytes, o->cpu, o->pids,
                  res->error, sizeof(res->error)) < 0) {
        res->status = ST_ERROR;
        goto out_free;
    }

    /* 2. Two pipes: sync (parent -> child "go") and err (child -> parent).
     * O_CLOEXEC on the error pipe: a successful execvp closes it, so the
     * parent sees EOF = "the command is running". */
    int sync_pipe[2], err_pipe[2];
    if (pipe2(sync_pipe, O_CLOEXEC) < 0 || pipe2(err_pipe, O_CLOEXEC) < 0) {
        set_error(res, "pipe failed");
        goto out_cg;
    }
    a->sync_fd = sync_pipe[0];
    a->err_fd = err_pipe[1];

    /* 3. clone() instead of fork(): same idea (new process), but lets us
     * pass CLONE_NEW* flags so the child starts in NEW namespaces, and we
     * give it its own stack (stacks grow down, so pass the top). */
    int flags = CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWNS | SIGCHLD;
    if (!o->net)
        flags |= CLONE_NEWNET;  /* empty network: only a down loopback */

    long long t0 = kage_now_ms();
    pid_t pid = clone(child_main, stack + STACK_SIZE, flags, a);
    if (pid < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "clone failed: %s (are you root?)", strerror(errno));
        set_error(res, msg);
        close(sync_pipe[0]); close(sync_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        goto out_cg;
    }
    close(sync_pipe[0]);
    close(err_pipe[1]);

    /* 4. Put the child in the cgroup, then let it continue. */
    if (cg_add(&cg, pid, res->error, sizeof(res->error)) < 0) {
        res->status = ST_ERROR;
        kill(pid, SIGKILL);
        close(sync_pipe[1]);
        close(err_pipe[0]);
        waitpid(pid, NULL, 0);
        goto out_cg;
    }
    if (write(sync_pipe[1], "x", 1) != 1) { /* child died; waitpid sees it */ }
    close(sync_pipe[1]);

    /* 5. Wait for exec (EOF) or an error message. read() may be
     * interrupted by Ctrl-C (EINTR); just retry, the poll loop handles it. */
    char errbuf[sizeof(res->error)];
    ssize_t n;
    do {
        n = read(err_pipe[0], errbuf, sizeof(errbuf) - 1);
    } while (n < 0 && errno == EINTR);
    close(err_pipe[0]);
    res->start_ms = kage_now_ms() - t0;
    if (n > 0) {
        errbuf[n] = '\0';
        set_error(res, errbuf);
    } else if (!o->quiet) {
        fprintf(stderr, "[KAGE] container started in %ld ms (cgroup v%d)\n",
                res->start_ms, cg.version);
    }

    /* 6. Poll for exit every 10 ms. The parent enforces the timeout
     * because the child is untrusted: it could ignore signals, fork-bomb
     * or sleep forever. Killing PID 1 of a PID namespace makes the kernel
     * kill every other process in that namespace too. */
    int wstatus = 0;
    long long deadline = t0 + (long long)o->timeout_s * 1000;
    struct timespec tick = {0, 10 * 1000 * 1000};
    int killed_by_us = 0;
    for (;;) {
        pid_t r = waitpid(pid, &wstatus, WNOHANG);
        if (r == pid)
            break;
        if (r < 0 && errno != EINTR) {
            set_error(res, "waitpid failed");
            break;
        }
        if (!killed_by_us && o->timeout_s > 0 && kage_now_ms() >= deadline) {
            res->timed_out = 1;
            killed_by_us = 1;
            kill(pid, SIGKILL);
        }
        if (!killed_by_us && kage_stop_requested) {
            killed_by_us = 1;
            kill(pid, SIGKILL);
            if (res->status != ST_ERROR)
                set_error(res, "interrupted (SIGINT/SIGTERM)");
        }
        nanosleep(&tick, NULL);
    }
    res->duration_ms = kage_now_ms() - t0;

    /* 7. Work out what happened. */
    if (WIFEXITED(wstatus))
        res->exit_code = WEXITSTATUS(wstatus);
    else if (WIFSIGNALED(wstatus))
        res->exit_code = 128 + WTERMSIG(wstatus);  /* shell convention */

    res->oom_killed = cg_oom_killed(&cg);

    if (res->status == ST_ERROR)
        ;  /* keep the error */
    else if (res->timed_out)
        res->status = ST_TIMEOUT;
    else if (res->oom_killed)
        res->status = ST_OOM;
    else if (res->exit_code == 0)
        res->status = ST_PASSED;
    else
        res->status = ST_FAILED;

out_cg:
    cg_destroy(&cg);
out_free:
    free(stack);
    free(a);
    return res->status == ST_ERROR ? -1 : 0;
}

int kage_exit_code(const struct kage_result *res)
{
    switch (res->status) {
    case ST_PASSED:  return 0;
    case ST_FAILED:  return res->exit_code;
    case ST_TIMEOUT: return 124;  /* same as coreutils `timeout` */
    case ST_OOM:     return 137;  /* 128 + SIGKILL(9), what the OOM killer sends */
    case ST_ERROR:
        /* exec problems keep the shell codes 126/127; others are 125 */
        if (res->exit_code == 126 || res->exit_code == 127)
            return res->exit_code;
        return 125;
    }
    return 125;
}
