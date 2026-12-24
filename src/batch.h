/*
 * batch.h - run many boxes in parallel with a worker pool.
 *
 * Jobs file: one job per line, "JOB_ID|HOST_WORKDIR|COMMAND".
 * Blank lines and lines starting with # are ignored.
 */
#ifndef KAGE_BATCH_H
#define KAGE_BATCH_H

#include "run.h"

/* Run every job in jobs_file with at most `workers` boxes at once.
 * base holds the limits shared by all jobs. Results go to out_path
 * (NULL = stdout) as JSON lines; job output goes to logs_dir/ID.log
 * (NULL = discarded). Returns kage's exit code: 0 if all jobs passed,
 * 1 if any did not, 125 on a usage/setup error. */
int kage_batch(const char *jobs_file, int workers, const struct kage_opts *base,
               const char *out_path, const char *logs_dir);

#endif
