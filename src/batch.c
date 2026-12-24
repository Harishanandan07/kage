/*
 * batch.c - batch mode: a fork()-based worker pool.
 *
 * The parent keeps at most N workers alive. Each worker is a normal
 * process that calls kage_run() for ONE job, sends the result back
 * through a pipe and exits. When waitpid(-1) tells the parent that any
 * worker finished, it records the result and starts the next job.
 *
 * Why processes and not threads? kage_run() creates a cgroup named after
 * getpid() and uses waitpid() on its own child - separate processes keep
 * every job fully independent and need no locks.
 */
#define _GNU_SOURCE
#include "batch.h"
#include "report.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

struct job {
    char *id;
    char *workdir;
    char *command;
};

/* One running worker. */
struct slot {
    pid_t pid;     /* 0 = free */
    int job;       /* index into jobs[] */
    int fd;        /* read end of the result pipe */
};

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r'))
        *--e = '\0';
    return s;
}

/* Read the jobs file. Returns number of jobs, or -1 on error. */
static int load_jobs(const char *path, struct job **out)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "kage: cannot open jobs file %s: %s\n", path, strerror(errno));
        return -1;
    }
    struct job *jobs = NULL;
    int n = 0, cap = 0, lineno = 0;
    char *line = NULL;
    size_t len = 0;
    while (getline(&line, &len, f) != -1) {
        lineno++;
        char *s = trim(line);
        if (*s == '\0' || *s == '#')
            continue;
        /* split on the first two '|' only: the command may contain '|' */
        char *p1 = strchr(s, '|');
        char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
        if (!p2) {
            fprintf(stderr, "kage: %s:%d: expected JOB_ID|HOST_WORKDIR|COMMAND\n",
                    path, lineno);
            free(line);
            fclose(f);
            return -1;
        }
        *p1 = '\0';
        *p2 = '\0';
        /* the id becomes a log file name, so no '/' (no ../../ tricks) */
        if (*trim(s) == '\0' || strchr(s, '/')) {
            fprintf(stderr, "kage: %s:%d: job id must be non-empty and "
                    "contain no '/'\n", path, lineno);
            free(line);
            fclose(f);
            return -1;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            jobs = realloc(jobs, cap * sizeof(*jobs));
            if (!jobs) {
                fprintf(stderr, "kage: out of memory\n");
                exit(125);
            }
        }
        jobs[n].id = strdup(trim(s));
        jobs[n].workdir = strdup(trim(p1 + 1));
        jobs[n].command = strdup(trim(p2 + 1));
        n++;
    }
    free(line);
    fclose(f);
    *out = jobs;
    return n;
}

/* Code that runs in the forked worker process. Never returns. */
static void worker(const struct job *j, const struct kage_opts *base,
                   const char *logs_dir, int result_fd)
{
    /* If the batch parent is killed, take this worker (and therefore its
     * box, which has the same rule) down too. */
    prctl(PR_SET_PDEATHSIG, SIGKILL);

    /* Job output must not mix on the terminal: send it to a log file. */
    int in = open("/dev/null", O_RDONLY);
    if (in >= 0) {
        dup2(in, 0);
        close(in);
    }
    int outfd = -1;
    if (logs_dir) {
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s.log", logs_dir, j->id);
        outfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
    if (outfd < 0)
        outfd = open("/dev/null", O_WRONLY);
    if (outfd >= 0) {
        dup2(outfd, 1);
        dup2(outfd, 2);
        close(outfd);
    }

    struct kage_opts o = *base;
    char *argv[] = {"/bin/sh", "-c", j->command, NULL};
    o.mount_src = j->workdir;
    o.mount_dst = "/work";
    o.argv = argv;
    o.quiet = 1;
    o.json = 0;

    struct kage_result r;
    kage_run(&o, &r);
    /* A struct this small (< PIPE_BUF) is written atomically. */
    if (write(result_fd, &r, sizeof(r)) != (ssize_t)sizeof(r))
        _exit(1);
    _exit(0);
}

int kage_batch(const char *jobs_file, int workers, const struct kage_opts *base,
               const char *out_path, const char *logs_dir)
{
    struct job *jobs = NULL;
    int n = load_jobs(jobs_file, &jobs);
    if (n < 0)
        return 125;
    if (workers < 1)
        workers = 1;

    FILE *out = stdout;
    if (out_path) {
        out = fopen(out_path, "w");
        if (!out) {
            fprintf(stderr, "kage: cannot write %s: %s\n", out_path, strerror(errno));
            return 125;
        }
    }

    struct slot *slots = calloc(workers, sizeof(*slots));
    if (!slots) {
        fprintf(stderr, "kage: out of memory\n");
        return 125;
    }

    int counts[5] = {0};  /* indexed by enum kage_status */
    int next = 0, running = 0, done = 0;
    long long t0 = kage_now_ms();

    if (!base->quiet)
        fprintf(stderr, "[BATCH] %d jobs, %d workers\n", n, workers);

    while (next < n || running > 0) {
        /* Fill free slots with new jobs (unless Ctrl-C was pressed). */
        while (running < workers && next < n && !kage_stop_requested) {
            int s = 0;
            while (slots[s].pid != 0)
                s++;
            int fds[2];
            if (pipe2(fds, O_CLOEXEC) < 0) {
                perror("kage: pipe");
                break;
            }
            /* Flush before fork, or buffered text would be printed twice. */
            fflush(out);
            fflush(stderr);
            pid_t pid = fork();
            if (pid < 0) {
                perror("kage: fork");
                close(fds[0]);
                close(fds[1]);
                break;
            }
            if (pid == 0) {
                close(fds[0]);
                worker(&jobs[next], base, logs_dir, fds[1]);
            }
            close(fds[1]);
            slots[s].pid = pid;
            slots[s].job = next;
            slots[s].fd = fds[0];
            running++;
            next++;
        }
        if (running == 0)
            break;  /* stopped early by Ctrl-C, nothing left to wait for */

        /* Sleep until ANY worker exits. */
        int wstatus;
        pid_t pid = waitpid(-1, &wstatus, 0);
        if (pid < 0) {
            if (errno == EINTR)
                continue;  /* Ctrl-C: workers kill their boxes, keep reaping */
            perror("kage: waitpid");
            break;
        }
        int s;
        for (s = 0; s < workers && slots[s].pid != pid; s++)
            ;
        if (s == workers)
            continue;  /* not one of ours */

        struct job *j = &jobs[slots[s].job];
        struct kage_result r;
        if (read(slots[s].fd, &r, sizeof(r)) != (ssize_t)sizeof(r)) {
            /* worker crashed before reporting */
            memset(&r, 0, sizeof(r));
            r.status = ST_ERROR;
            r.exit_code = 125;
            snprintf(r.error, sizeof(r.error), "worker died without a result");
        }
        close(slots[s].fd);
        slots[s].pid = 0;
        running--;
        done++;
        counts[r.status]++;

        report_json(out, j->id, &r);
        if (!base->quiet)
            fprintf(stderr, "[BATCH] [%d/%d] %s: %s (exit %d, %ld ms)\n", done, n,
                    j->id, kage_status_name(r.status), r.exit_code, r.duration_ms);
    }

    long long wall = kage_now_ms() - t0;

    /* Summary: last JSON line in the results + a human line on stderr. */
    fprintf(out, "{\"summary\":true,\"total\":%d,\"passed\":%d,\"failed\":%d,"
            "\"timeout\":%d,\"oom\":%d,\"error\":%d,\"workers\":%d,\"wall_ms\":%lld}\n",
            done, counts[ST_PASSED], counts[ST_FAILED], counts[ST_TIMEOUT],
            counts[ST_OOM], counts[ST_ERROR], workers, wall);
    fprintf(stderr, "[BATCH] summary: total=%d passed=%d failed=%d timeout=%d "
            "oom=%d error=%d wall=%lld ms\n", done, counts[ST_PASSED],
            counts[ST_FAILED], counts[ST_TIMEOUT], counts[ST_OOM],
            counts[ST_ERROR], wall);
    if (done < n)
        fprintf(stderr, "[BATCH] stopped early: %d of %d jobs not run\n", n - done, n);

    if (out != stdout)
        fclose(out);
    else
        fflush(out);
    for (int i = 0; i < n; i++) {
        free(jobs[i].id);
        free(jobs[i].workdir);
        free(jobs[i].command);
    }
    free(jobs);
    free(slots);
    return (counts[ST_PASSED] == n) ? 0 : 1;
}
