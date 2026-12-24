/*
 * report.h - turn a kage_result into text (human or JSON).
 */
#ifndef KAGE_REPORT_H
#define KAGE_REPORT_H

#include <stdio.h>
#include "run.h"

const char *kage_status_name(enum kage_status s);

/* One JSON object on one line. job_id may be NULL (kage run). */
void report_json(FILE *out, const char *job_id, const struct kage_result *r);

/* Friendly multi-line report for humans, with a [KAGE] tag. */
void report_human(FILE *out, const struct kage_result *r);

/* Write s as a JSON string literal (with quotes and escapes). */
void json_string(FILE *out, const char *s);

#endif
