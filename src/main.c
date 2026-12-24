/*
 * main.c - command line parsing for `kage run` and `kage batch`.
 *
 * Parsing is done by hand (no getopt_long) so every option is visible in
 * one place and the "--" separator is easy to handle.
 */
#define _GNU_SOURCE
#include "batch.h"
#include "report.h"
#include "run.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *out)
{
    fprintf(out,
"kage - a tiny container runtime\n"
"\n"
"Usage:\n"
"  kage run   [options] -- COMMAND [ARGS...]\n"
"  kage batch JOBS_FILE [--workers 4] [--out results.jsonl] [--logs DIR] [options]\n"
"\n"
"Options (run and batch):\n"
"  --mem SIZE        memory limit, e.g. 256M, 1G, 512K   (default 256M)\n"
"  --cpu N           CPU cores, e.g. 0.5                 (default 0.5)\n"
"  --pids N          max processes inside the box        (default 64)\n"
"  --timeout SEC     kill the box after SEC seconds, 0=never (default 60)\n"
"  --rootfs DIR      root filesystem of the box          (default ./rootfs)\n"
"  --ro HOST:PATH    bind HOST read-only at PATH (repeatable, max %d)\n"
"  --net             share the host network (default: no network)\n"
"  --quiet           no [KAGE]/[BATCH] log lines\n"
"Run only:\n"
"  --mount HOST:/work  bind HOST dir read-write inside (usually at /work)\n"
"  --json            print the exit report as one JSON line on stdout\n"
"Batch only:\n"
"  --workers N       max boxes running at the same time  (default 4)\n"
"  --out FILE        JSON lines with one result per job (default stdout)\n"
"  --logs DIR        save each job's output to DIR/JOB_ID.log (default: discard)\n"
"  Jobs file: one job per line: JOB_ID|HOST_WORKDIR|COMMAND\n"
"             (COMMAND runs with /bin/sh -c, HOST_WORKDIR is mounted at /work)\n"
"\n"
"Exit codes: child's own exit code, 124 timeout, 137 out of memory,\n"
"            125 kage error, 126/127 command not runnable / not found.\n"
"Env: KAGE_CGROUP=v1|v2 forces the cgroup version.\n",
        KAGE_MAX_RO);
}

static void die_usage(const char *msg, const char *arg)
{
    fprintf(stderr, "kage: %s%s%s\n", msg, arg ? ": " : "", arg ? arg : "");
    fprintf(stderr, "Try 'kage --help'.\n");
    exit(125);
}

/* "256M" -> bytes. Accepts K, M, G (powers of 1024) or plain bytes. */
static long long parse_size(const char *s)
{
    char *end;
    double v = strtod(s, &end);
    if (end == s || v <= 0)
        die_usage("bad size", s);
    long long mult = 1;
    switch (*end) {
    case 'k': case 'K': mult = 1024LL; end++; break;
    case 'm': case 'M': mult = 1024LL * 1024; end++; break;
    case 'g': case 'G': mult = 1024LL * 1024 * 1024; end++; break;
    case '\0': break;
    default: die_usage("bad size (use K, M or G)", s);
    }
    if (*end == 'b' || *end == 'B')
        end++;
    if (*end != '\0')
        die_usage("bad size", s);
    long long bytes = (long long)(v * mult);
    if (bytes < 4 * 1024 * 1024)
        die_usage("memory limit too small (min 4M)", s);
    return bytes;
}

static long parse_int(const char *s, const char *what, long min)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < min)
        die_usage(what, s);
    return v;
}

/* Split "HOST:PATH". PATH must be absolute inside the box. */
static void parse_pair(char *s, const char **host, const char **inside, const char *opt)
{
    char *colon = strrchr(s, ':');
    if (!colon || colon == s || colon[1] != '/')
        die_usage("expected HOST:/PATH for", opt);
    *colon = '\0';
    *host = s;
    *inside = colon + 1;
    if (strstr(*inside, ".."))
        die_usage("path inside the box must not contain '..'", *inside);
}

/* Parses options common to both commands. Returns 1 if argv[*i] was used. */
static int parse_common(int argc, char **argv, int *i, struct kage_opts *o)
{
    const char *a = argv[*i];
#define NEED_VALUE() do { if (*i + 1 >= argc) die_usage("missing value for", a); } while (0)
    if (strcmp(a, "--mem") == 0) {
        NEED_VALUE();
        o->mem_bytes = parse_size(argv[++*i]);
    } else if (strcmp(a, "--cpu") == 0) {
        NEED_VALUE();
        char *end;
        o->cpu = strtod(argv[++*i], &end);
        if (*end != '\0' || o->cpu < 0.01 || o->cpu > 1024)
            die_usage("bad --cpu value (example: 0.5)", argv[*i]);
    } else if (strcmp(a, "--pids") == 0) {
        NEED_VALUE();
        o->pids = (int)parse_int(argv[++*i], "bad --pids value", 1);
    } else if (strcmp(a, "--timeout") == 0) {
        NEED_VALUE();
        o->timeout_s = (int)parse_int(argv[++*i], "bad --timeout value", 0);
    } else if (strcmp(a, "--rootfs") == 0) {
        NEED_VALUE();
        o->rootfs = argv[++*i];
    } else if (strcmp(a, "--ro") == 0) {
        NEED_VALUE();
        if (o->n_ro >= KAGE_MAX_RO)
            die_usage("too many --ro options", NULL);
        parse_pair(argv[++*i], &o->ro_src[o->n_ro], &o->ro_dst[o->n_ro], "--ro");
        o->n_ro++;
    } else if (strcmp(a, "--net") == 0) {
        o->net = 1;
    } else if (strcmp(a, "--quiet") == 0 || strcmp(a, "-q") == 0) {
        o->quiet = 1;
    } else {
        return 0;
    }
#undef NEED_VALUE
    return 1;
}

static int cmd_run(int argc, char **argv)
{
    struct kage_opts o;
    kage_default_opts(&o);
    int i;
    for (i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (parse_common(argc, argv, &i, &o))
            continue;
        if (strcmp(argv[i], "--mount") == 0) {
            if (i + 1 >= argc)
                die_usage("missing value for", "--mount");
            parse_pair(argv[++i], &o.mount_src, &o.mount_dst, "--mount");
        } else if (strcmp(argv[i], "--json") == 0) {
            o.json = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (argv[i][0] == '-') {
            die_usage("unknown option", argv[i]);
        } else {
            break;  /* allow "kage run CMD" without "--" */
        }
    }
    if (i >= argc)
        die_usage("no command given (kage run [options] -- COMMAND)", NULL);
    o.argv = &argv[i];

    if (geteuid() != 0)
        fprintf(stderr, "kage: warning: not root - namespaces and cgroups "
                "will probably fail (use sudo)\n");

    kage_install_signal_handlers();
    struct kage_result r;
    kage_run(&o, &r);

    if (r.status == ST_ERROR)
        fprintf(stderr, "[KAGE] error: %s\n", r.error);
    if (o.json)
        report_json(stdout, NULL, &r);
    else if (!o.quiet)
        report_human(stderr, &r);
    return kage_exit_code(&r);
}

static int cmd_batch(int argc, char **argv)
{
    struct kage_opts o;
    kage_default_opts(&o);
    const char *jobs = NULL, *out = NULL, *logs = NULL;
    int workers = 4;
    for (int i = 2; i < argc; i++) {
        if (parse_common(argc, argv, &i, &o))
            continue;
        if (strcmp(argv[i], "--workers") == 0) {
            if (i + 1 >= argc)
                die_usage("missing value for", "--workers");
            workers = (int)parse_int(argv[++i], "bad --workers value", 1);
        } else if (strcmp(argv[i], "--out") == 0) {
            if (i + 1 >= argc)
                die_usage("missing value for", "--out");
            out = argv[++i];
        } else if (strcmp(argv[i], "--logs") == 0) {
            if (i + 1 >= argc)
                die_usage("missing value for", "--logs");
            logs = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (argv[i][0] == '-') {
            die_usage("unknown option", argv[i]);
        } else if (!jobs) {
            jobs = argv[i];
        } else {
            die_usage("unexpected argument", argv[i]);
        }
    }
    if (!jobs)
        die_usage("no jobs file given (kage batch JOBS_FILE)", NULL);
    if (geteuid() != 0)
        fprintf(stderr, "kage: warning: not root - this will probably fail (use sudo)\n");

    kage_install_signal_handlers();
    return kage_batch(jobs, workers, &o, out, logs);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(stderr);
        return 125;
    }
    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0 ||
        strcmp(argv[1], "help") == 0) {
        usage(stdout);
        return 0;
    }
    if (strcmp(argv[1], "run") == 0)
        return cmd_run(argc, argv);
    if (strcmp(argv[1], "batch") == 0)
        return cmd_batch(argc, argv);
    die_usage("unknown command (use run or batch)", argv[1]);
    return 125;
}
