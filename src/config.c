#include "guard.h"

#include <errno.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* The ways in (ssh, shells, multiplexers, editors) and the coding agents that run jobs. */
static const char PROTECT[] =
    "sshd* sftp-server systemd (sd-pam) dbus-daemon bash zsh fish sh dash tmux* screen login su sudo server-guard "
    "*/.vscode-server/* */.cursor-server/* */.claude/* */claude/* codex* opencode*";

long parse_size(const char *s, long total_kb)
{
    long best = -1;
    while (*s) {
        char *end;
        double v = strtod(s, &end);
        if (end == s || !(v >= 0) || v > 1e12) return -1;
        switch (*end) {
        case '%': v = v * total_kb / 100; end++; break;
        case 'T': case 't': v *= 1024; /* fall through */
        case 'G': case 'g': v *= 1024; /* fall through */
        case 'M': case 'm': v *= 1024; end++; break;
        case 'K': case 'k': end++; break;
        default: return -1; /* a bare number would be ambiguous */
        }
        if (*end && *end != ' ' && *end != '\t') return -1;
        if (best < 0 || v < best) best = (long)v;
        s = end + strspn(end, " \t");
    }
    return best;
}

void config_defaults(struct config *c, long total_kb)
{
    memset(c, 0, sizeof *c);
    c->pause_kb = parse_size("8% 12G", total_kb);
    c->resume_kb = parse_size("12% 18G", total_kb);
    c->stop_kb = parse_size("5% 8G", total_kb);
    c->kill_kb = parse_size("2.5% 4G", total_kb);
    c->min_job_kb = parse_size("0.5%", total_kb);
    c->stall_pct = 60;
    c->stall_ms = 30 * 1000;
    c->grace_ms = 5 * 1000;
    c->pause_max_ms = 30 * 60 * 1000;
    c->oom_adj = 250;
    c->disk_min_kb = parse_size("10G", 0);
    c->gpu_check = true;
    snprintf(c->protect, sizeof c->protect, "%s", PROTECT);
    const char *home = getenv("HOME");
    if (geteuid() == 0 || !home)
        snprintf(c->log, sizeof c->log, "/var/log/server-guard.log");
    else
        snprintf(c->log, sizeof c->log, "%s/.local/state/server-guard.log", home);
}

static int parse_number(const char *s, double lo, double hi, double *out)
{
    char *end;
    *out = strtod(s, &end);
    return end == s || *end || !(*out >= lo && *out <= hi) ? -1 : 0;
}

static const char *trim(char *s)
{
    s += strspn(s, " \t");
    for (char *e = s + strlen(s); e > s && strchr(" \t\r\n", e[-1]);) *--e = 0;
    return s;
}

const char *config_line(struct config *c, char *line, long total_kb)
{
    line[strcspn(line, "#")] = 0;
    char *eq = strchr(line, '=');
    if (!eq) return *trim(line) ? "expected key = value" : NULL;
    *eq = 0;
    const char *key = trim(line), *val = trim(eq + 1);
    double num;

    const struct { const char *key; long *kb; } sizes[] = {
        {"pause", &c->pause_kb}, {"resume", &c->resume_kb}, {"stop", &c->stop_kb},
        {"kill", &c->kill_kb}, {"min_job", &c->min_job_kb}, {"disk_min", &c->disk_min_kb},
    };
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++)
        if (!strcmp(key, sizes[i].key)) {
            long kb = parse_size(val, total_kb);
            if (kb < 0) return "expected a size such as 8%, 12G or 8% 12G";
            *sizes[i].kb = kb;
            return NULL;
        }
    const struct { const char *key; ms_t *ms; int unit; } times[] = {
        {"stall_seconds", &c->stall_ms, 1000}, {"grace_seconds", &c->grace_ms, 1000},
        {"pause_max_minutes", &c->pause_max_ms, 60000},
    };
    for (size_t i = 0; i < sizeof times / sizeof *times; i++)
        if (!strcmp(key, times[i].key)) {
            if (parse_number(val, 0, 1e6, &num)) return "expected a number";
            *times[i].ms = (ms_t)(num * times[i].unit);
            return NULL;
        }
    if (!strcmp(key, "stall")) {
        if (parse_number(val, 1, 101, &num)) return "expected a percentage from 1 to 101";
        c->stall_pct = num;
    } else if (!strcmp(key, "oom_score_adj")) {
        if (parse_number(val, 0, 1000, &num)) return "expected a number from 0 to 1000";
        c->oom_adj = (int)num;
    } else if (!strcmp(key, "gpu_check")) {
        if (strcasecmp(val, "yes") && strcasecmp(val, "no")) return "expected yes or no";
        c->gpu_check = !strcasecmp(val, "yes");
    } else if (!strcmp(key, "protect")) {
        /* added to the built-in list: losing "sshd" by accident would defeat the purpose */
        size_t used = strlen(c->protect);
        if (used + strlen(val) + 2 > sizeof c->protect) return "the list is too long";
        snprintf(c->protect + used, sizeof c->protect - used, " %s", val);
    } else if (!strcmp(key, "log")) {
        if (*val != '/' || strlen(val) >= sizeof c->log) return "expected an absolute path";
        snprintf(c->log, sizeof c->log, "%s", val);
    } else {
        return "unknown setting";
    }
    return NULL;
}

int config_load(struct config *c, const char *path, bool required, long total_kb)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        if (!required && errno == ENOENT) return 0;
        fprintf(stderr, "server-guard: %s: %s\n", path, strerror(errno));
        return -1;
    }
    char line[2048];
    int bad = 0;
    for (int n = 1; fgets(line, sizeof line, f); n++) {
        const char *err = config_line(c, line, total_kb);
        if (err) fprintf(stderr, "server-guard: %s:%d: %s\n", path, n, err), bad = 1;
    }
    fclose(f);
    if (!(c->kill_kb < c->stop_kb && c->stop_kb < c->pause_kb && c->pause_kb < c->resume_kb)) {
        fprintf(stderr, "server-guard: %s: need kill < stop < pause < resume\n", path);
        bad = 1;
    }
    return bad ? -1 : 0;
}

bool is_protected(const struct config *c, const char *comm, const char *exe)
{
    char pat[256];
    for (const char *s = c->protect; *(s += strspn(s, " \t"));) {
        size_t len = strcspn(s, " \t");
        if (len < sizeof pat) {
            memcpy(pat, s, len);
            pat[len] = 0;
            if (!fnmatch(pat, strchr(pat, '/') ? exe : comm, 0)) return true;
        }
        s += len;
    }
    return false;
}
