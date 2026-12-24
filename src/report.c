/*
 * report.c - exit reports. Kept separate so run.c only deals with
 * processes, and the output format can change in one place.
 */
#include "report.h"

const char *kage_status_name(enum kage_status s)
{
    switch (s) {
    case ST_PASSED:  return "passed";
    case ST_FAILED:  return "failed";
    case ST_TIMEOUT: return "timeout";
    case ST_OOM:     return "oom";
    case ST_ERROR:   return "error";
    }
    return "error";
}

/* JSON strings must escape quotes, backslashes and control characters,
 * otherwise a job id like a"b would break every parser reading the file. */
void json_string(FILE *out, const char *s)
{
    fputc('"', out);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            fprintf(out, "\\%c", c);
        else if (c == '\n')
            fputs("\\n", out);
        else if (c == '\t')
            fputs("\\t", out);
        else if (c < 0x20)
            fprintf(out, "\\u%04x", c);
        else
            fputc(c, out);
    }
    fputc('"', out);
}

void report_json(FILE *out, const char *job_id, const struct kage_result *r)
{
    fputc('{', out);
    if (job_id) {
        fputs("\"id\":", out);
        json_string(out, job_id);
        fputc(',', out);
    }
    fprintf(out, "\"status\":\"%s\",\"exit_code\":%d,\"duration_ms\":%ld,"
            "\"oom_killed\":%s,\"timed_out\":%s",
            kage_status_name(r->status), r->exit_code, r->duration_ms,
            r->oom_killed ? "true" : "false", r->timed_out ? "true" : "false");
    if (r->status == ST_ERROR) {
        fputs(",\"error\":", out);
        json_string(out, r->error);
    }
    fputs("}\n", out);
    fflush(out);  /* callers (PatchPilot) read this line right away */
}

void report_human(FILE *out, const struct kage_result *r)
{
    fprintf(out, "[KAGE] ---- exit report ----\n");
    fprintf(out, "[KAGE] status     : %s\n", kage_status_name(r->status));
    fprintf(out, "[KAGE] exit code  : %d\n", r->exit_code);
    fprintf(out, "[KAGE] duration   : %ld ms\n", r->duration_ms);
    fprintf(out, "[KAGE] oom killed : %s\n", r->oom_killed ? "yes" : "no");
    fprintf(out, "[KAGE] timed out  : %s\n", r->timed_out ? "yes" : "no");
    if (r->status == ST_ERROR)
        fprintf(out, "[KAGE] error      : %s\n", r->error);
}
