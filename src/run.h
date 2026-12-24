/*
 * run.h - one container ("box") run: options in, result out.
 *
 * kage_run() is the heart of Kage. Batch mode
 * simply calls it many times in parallel worker processes.
 */
#ifndef KAGE_RUN_H
#define KAGE_RUN_H

#include <sys/types.h>

#define KAGE_MAX_RO 16   /* max number of --ro HOST:PATH mounts */

/* Everything the user can configure for one run. */
struct kage_opts {
    long long mem_bytes;     /* memory limit, e.g. 256M -> 268435456 */
    double cpu;              /* CPU limit in cores, 0.5 = half a core */
    int pids;                /* max number of processes inside the box */
    int timeout_s;           /* wall-clock limit, enforced by the parent */
    const char *rootfs;      /* directory that becomes "/" inside the box */
    const char *mount_src;   /* host dir for --mount (may be NULL) */
    const char *mount_dst;   /* where it appears inside, normally /work */
    const char *ro_src[KAGE_MAX_RO];  /* --ro host paths */
    const char *ro_dst[KAGE_MAX_RO];  /* --ro paths inside the box */
    int n_ro;
    int net;                 /* 1 = share the host network (--net) */
    int json;                /* 1 = print the report as one JSON line */
    int quiet;               /* 1 = no [KAGE] log lines */
    char **argv;             /* command to run inside, NULL terminated */
};

/* How a run ended. Order does not matter, names match the JSON "status". */
enum kage_status { ST_PASSED, ST_FAILED, ST_TIMEOUT, ST_OOM, ST_ERROR };

struct kage_result {
    enum kage_status status;
    int exit_code;           /* child's exit code (128+N if killed by signal N) */
    long duration_ms;        /* from clone() to reaping the child */
    long start_ms;           /* from clone() until the command was exec'd */
    int oom_killed;          /* cgroup reported an OOM kill */
    int timed_out;           /* we killed it because of --timeout */
    char error[256];         /* message when status == ST_ERROR */
};

/* Fill opts with the defaults from the spec (256M, 0.5 CPU, 64 pids, 60 s). */
void kage_default_opts(struct kage_opts *o);

/* Run one box. Always fills *res. Returns 0, or -1 if status is ST_ERROR. */
int kage_run(const struct kage_opts *o, struct kage_result *res);

/* The exit code kage itself should return for a result (see README). */
int kage_exit_code(const struct kage_result *res);

/* Set by the SIGINT/SIGTERM handler; kage_run kills the box when it is 1. */
extern volatile int kage_stop_requested;
void kage_install_signal_handlers(void);

/* Monotonic clock in milliseconds (never jumps when the wall clock changes). */
long long kage_now_ms(void);

#endif
