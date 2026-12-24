/*
 * cgroup.h - resource limits (memory, CPU, number of processes).
 *
 * Linux has two cgroup interfaces:
 *   v2 ("unified"): one directory tree, e.g. /sys/fs/cgroup/kage-123/memory.max
 *   v1 ("legacy"):  one tree per controller, e.g.
 *                   /sys/fs/cgroup/memory/kage-123/memory.limit_in_bytes
 * Kage prefers v2 (modern distros, WSL with cgroup_no_v1=all) and falls back
 * to v1. Set KAGE_CGROUP=v1 or KAGE_CGROUP=v2 to force one.
 */
#ifndef KAGE_CGROUP_H
#define KAGE_CGROUP_H

#include <sys/types.h>

#define CG_PATH_MAX 256

struct kage_cgroup {
    int version;                 /* 1 or 2 */
    char v2[CG_PATH_MAX];        /* v2: the one directory */
    char mem[CG_PATH_MAX];       /* v1: one directory per controller */
    char cpu[CG_PATH_MAX];
    char pids[CG_PATH_MAX];
};

/* Create the cgroup "name" and write the limits. 0 on success, -1 + msg. */
int cg_create(struct kage_cgroup *cg, const char *name, long long mem_bytes,
              double cpu, int pids, char *err, size_t errlen);

/* Move process pid into the cgroup (must happen before it execs). */
int cg_add(struct kage_cgroup *cg, pid_t pid, char *err, size_t errlen);

/* 1 if the kernel OOM-killed something in this cgroup, else 0. */
int cg_oom_killed(struct kage_cgroup *cg);

/* Kill anything left inside and remove the cgroup directories. */
void cg_destroy(struct kage_cgroup *cg);

/* Which version would be used right now (for logs and tests). */
int cg_detect_version(void);

#endif
