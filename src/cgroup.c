/*
 * cgroup.c - create a cgroup, write limits, detect OOM, clean up.
 *
 * A cgroup is just a directory in a special filesystem. Creating the
 * directory creates the group; writing to files inside it sets limits;
 * writing a PID into cgroup.procs moves a process into it. The kernel then
 * enforces the limits on that process and all of its children.
 */
#define _GNU_SOURCE
#include "cgroup.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CG_ROOT "/sys/fs/cgroup"

/* Write a string to a file. Used for every cgroup setting. open() without
 * O_CREAT: cgroup files always exist, so a missing file means "this is not
 * a real cgroup directory" and must be an error, not a new regular file. */
static int write_file(const char *dir, const char *file, const char *val)
{
    char path[CG_PATH_MAX + 64];
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    /* the kernel validates the value during write(), e.g. EINVAL */
    ssize_t len = (ssize_t)strlen(val);
    int ok = write(fd, val, len) == len;
    close(fd);
    return ok ? 0 : -1;
}

static int file_exists(const char *dir, const char *file)
{
    char path[CG_PATH_MAX + 64];
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    return access(path, F_OK) == 0;
}

/* Find "key N" in a file like memory.events and return N (or 0). */
static long long read_key(const char *dir, const char *file, const char *key)
{
    char path[CG_PATH_MAX + 64], line[256];
    long long val = 0;
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    size_t klen = strlen(key);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0 && line[klen] == ' ') {
            val = atoll(line + klen + 1);
            break;
        }
    }
    fclose(f);
    return val;
}

/* 1 if the file contains a line starting with "key ". */
static int has_key(const char *dir, const char *file, const char *key)
{
    char path[CG_PATH_MAX + 64], line[256];
    int found = 0;
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    size_t klen = strlen(key);
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, key, klen) == 0 && line[klen] == ' ')
            found = 1;
    fclose(f);
    return found;
}

static long long read_number(const char *dir, const char *file)
{
    char path[CG_PATH_MAX + 64];
    long long val = 0;
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    if (fscanf(f, "%lld", &val) != 1)
        val = 0;
    fclose(f);
    return val;
}

int cg_detect_version(void)
{
    const char *force = getenv("KAGE_CGROUP");
    if (force && strcmp(force, "v1") == 0)
        return 1;
    if (force && strcmp(force, "v2") == 0)
        return 2;

    /* On a pure v2 system /sys/fs/cgroup itself is the unified tree and
     * cgroup.controllers lists the controllers we can use. */
    FILE *f = fopen(CG_ROOT "/cgroup.controllers", "r");
    if (f) {
        char buf[512] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        fclose(f);
        if (strstr(buf, "memory"))
            return 2;
    }
    return 1;
}

/* mkdir that is fine if the directory already exists (leftover from a crash) */
static int make_dir(const char *path, char *err, size_t errlen)
{
    if (mkdir(path, 0755) == 0 || errno == EEXIST)
        return 0;
    snprintf(err, errlen, "cannot create cgroup %s: %s (are you root?)",
             path, strerror(errno));
    return -1;
}

static int create_v2(struct kage_cgroup *cg, const char *name, long long mem,
                     double cpu, int pids, char *err, size_t errlen)
{
    char buf[64];

    /* Controllers must be enabled in the parent's subtree_control before a
     * child cgroup gets memory.max etc. Usually systemd already did this;
     * we try anyway and ignore errors (each one separately, because one
     * unavailable controller makes the whole write fail). */
    write_file(CG_ROOT, "cgroup.subtree_control", "+memory");
    write_file(CG_ROOT, "cgroup.subtree_control", "+cpu");
    write_file(CG_ROOT, "cgroup.subtree_control", "+pids");

    /* cgroup.controllers only exists on a real cgroup2 filesystem. */
    if (!file_exists(CG_ROOT, "cgroup.controllers")) {
        snprintf(err, errlen, "no cgroup v2 at " CG_ROOT " (try KAGE_CGROUP=v1, "
                 "or see the .wslconfig note in the README)");
        return -1;
    }
    snprintf(cg->v2, sizeof(cg->v2), CG_ROOT "/%s", name);
    if (make_dir(cg->v2, err, errlen) < 0)
        return -1;

    snprintf(buf, sizeof(buf), "%lld", mem);
    if (write_file(cg->v2, "memory.max", buf) < 0) {
        snprintf(err, errlen, "cannot write %s/memory.max (memory controller "
                 "not enabled? see README)", cg->v2);
        return -1;
    }
    /* Without this, a box on a machine with swap (WSL has swap!) gets
     * swapped out instead of OOM-killed and just becomes very slow. */
    if (file_exists(cg->v2, "memory.swap.max"))
        write_file(cg->v2, "memory.swap.max", "0");

    /* cpu.max = "QUOTA PERIOD": may use QUOTA us of CPU time every PERIOD us.
     * 50000 100000 = 50 ms per 100 ms = half a core. */
    snprintf(buf, sizeof(buf), "%ld 100000", (long)(cpu * 100000));
    if (write_file(cg->v2, "cpu.max", buf) < 0) {
        snprintf(err, errlen, "cannot write %s/cpu.max", cg->v2);
        return -1;
    }

    snprintf(buf, sizeof(buf), "%d", pids);
    if (write_file(cg->v2, "pids.max", buf) < 0) {
        snprintf(err, errlen, "cannot write %s/pids.max", cg->v2);
        return -1;
    }
    return 0;
}

static int create_v1(struct kage_cgroup *cg, const char *name, long long mem,
                     double cpu, int pids, char *err, size_t errlen)
{
    char buf[64];

    snprintf(cg->mem, sizeof(cg->mem), CG_ROOT "/memory/%s", name);
    snprintf(cg->cpu, sizeof(cg->cpu), CG_ROOT "/cpu/%s", name);
    snprintf(cg->pids, sizeof(cg->pids), CG_ROOT "/pids/%s", name);
    if (make_dir(cg->mem, err, errlen) < 0 || make_dir(cg->cpu, err, errlen) < 0 ||
        make_dir(cg->pids, err, errlen) < 0)
        return -1;

    snprintf(buf, sizeof(buf), "%lld", mem);
    if (write_file(cg->mem, "memory.limit_in_bytes", buf) < 0) {
        snprintf(err, errlen, "cannot write %s/memory.limit_in_bytes", cg->mem);
        return -1;
    }
    /* memsw = memory + swap. Setting it equal to the memory limit means
     * "no swap". Must be written after limit_in_bytes (kernel rule). */
    if (file_exists(cg->mem, "memory.memsw.limit_in_bytes"))
        write_file(cg->mem, "memory.memsw.limit_in_bytes", buf);

    snprintf(buf, sizeof(buf), "100000");
    write_file(cg->cpu, "cpu.cfs_period_us", buf);
    snprintf(buf, sizeof(buf), "%ld", (long)(cpu * 100000));
    if (write_file(cg->cpu, "cpu.cfs_quota_us", buf) < 0) {
        snprintf(err, errlen, "cannot write %s/cpu.cfs_quota_us", cg->cpu);
        return -1;
    }

    snprintf(buf, sizeof(buf), "%d", pids);
    if (write_file(cg->pids, "pids.max", buf) < 0) {
        snprintf(err, errlen, "cannot write %s/pids.max", cg->pids);
        return -1;
    }
    return 0;
}

int cg_create(struct kage_cgroup *cg, const char *name, long long mem_bytes,
              double cpu, int pids, char *err, size_t errlen)
{
    memset(cg, 0, sizeof(*cg));
    cg->version = cg_detect_version();
    int rc = cg->version == 2
        ? create_v2(cg, name, mem_bytes, cpu, pids, err, errlen)
        : create_v1(cg, name, mem_bytes, cpu, pids, err, errlen);
    if (rc < 0)
        cg_destroy(cg);  /* don't leave half-made directories behind */
    return rc;
}

int cg_add(struct kage_cgroup *cg, pid_t pid, char *err, size_t errlen)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", (int)pid);
    if (cg->version == 2) {
        if (write_file(cg->v2, "cgroup.procs", buf) < 0)
            goto fail;
    } else {
        if (write_file(cg->mem, "cgroup.procs", buf) < 0 ||
            write_file(cg->cpu, "cgroup.procs", buf) < 0 ||
            write_file(cg->pids, "cgroup.procs", buf) < 0)
            goto fail;
    }
    return 0;
fail:
    snprintf(err, errlen, "cannot move pid %d into cgroup: %s", (int)pid,
             strerror(errno));
    return -1;
}

int cg_oom_killed(struct kage_cgroup *cg)
{
    if (cg->version == 2)
        /* memory.events has a line "oom_kill N": how many processes the
         * OOM killer killed in this group. */
        return read_key(cg->v2, "memory.events", "oom_kill") > 0;

    /* v1: newer kernels (4.13+) add "oom_kill N" to memory.oom_control.
     * Older ones don't, so fall back to memory.failcnt (how many times the
     * limit was hit) - less precise, but better than nothing. */
    if (read_key(cg->mem, "memory.oom_control", "oom_kill") > 0)
        return 1;
    if (has_key(cg->mem, "memory.oom_control", "oom_kill"))
        return 0;  /* the precise counter exists and said 0 */
    return read_number(cg->mem, "memory.failcnt") > 0;
}

/* SIGKILL every process listed in dir/cgroup.procs. */
static void kill_all(const char *dir)
{
    char path[CG_PATH_MAX + 64];
    snprintf(path, sizeof(path), "%s/cgroup.procs", dir);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    int pid;
    while (fscanf(f, "%d", &pid) == 1)
        kill(pid, SIGKILL);
    fclose(f);
}

/* rmdir fails with EBUSY while dying processes are still in the group,
 * so retry for up to ~2 seconds. */
static void remove_dir(const char *dir)
{
    if (dir[0] == '\0')
        return;
    struct timespec ts = {0, 10 * 1000 * 1000};  /* 10 ms */
    int err = 0;
    for (int i = 0; i < 200; i++) {
        if (rmdir(dir) == 0 || errno == ENOENT)
            return;
        err = errno;  /* save it: kill/nanosleep may change errno */
        kill_all(dir);
        nanosleep(&ts, NULL);
    }
    fprintf(stderr, "[KAGE] warning: could not remove cgroup %s: %s\n",
            dir, strerror(err));
}

void cg_destroy(struct kage_cgroup *cg)
{
    if (cg->version == 2) {
        /* cgroup.kill (kernel 5.14+) kills the whole group in one write */
        if (cg->v2[0] && file_exists(cg->v2, "cgroup.kill"))
            write_file(cg->v2, "cgroup.kill", "1");
        remove_dir(cg->v2);
    } else {
        remove_dir(cg->mem);
        remove_dir(cg->cpu);
        remove_dir(cg->pids);
    }
}
