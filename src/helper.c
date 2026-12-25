/* What may block runs here, in a process of its own: writing the log file, looking at disks and GPUs. */
#include "guard.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_LOG (4 << 20)
#define GPU_WAIT_MS 20000

static const char *log_path;
static FILE *logfile;

size_t stamp(char *buf, size_t cap)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    return strftime(buf, cap, "%F %T ", &tm);
}

static void open_log(void)
{
    char name[600];
    struct stat old;
    snprintf(name, sizeof name, "%s", log_path);
    for (char *s = name + 1; (s = strchr(s, '/')); *s++ = '/') *s = 0, mkdir(name, 0755);
    if (logfile) fclose(logfile);
    if (!stat(log_path, &old) && old.st_size > MAX_LOG)
        snprintf(name, sizeof name, "%s.1", log_path), rename(log_path, name);
    if (!(logfile = fopen(log_path, "ae"))) fprintf(stderr, "server-guard: %s: %s\n", log_path, strerror(errno));
}

static void write_log(const char *text, size_t n)
{
    if (logfile && ftell(logfile) > MAX_LOG) open_log();
    if (logfile) fwrite(text, 1, n, logfile), fflush(logfile);
    if (isatty(1)) fwrite(text, 1, n, stdout), fflush(stdout);
}

/* Says which disk is almost full; empty when all is well. */
static void check_disk(long min_kb, char *out, size_t cap)
{
    const char *home = getenv("HOME");
    const char *dirs[] = {"/", "/tmp", home ? home : "/"};
    *out = 0;
    for (int i = 0; i < 3 && !*out; i++) {
        struct statvfs v;
        if (statvfs(dirs[i], &v)) continue;
        double free_kb = (double)v.f_bavail * v.f_frsize / 1024;
        if (free_kb < min_kb) snprintf(out, cap, "disk almost full: %.1f GB left on %s", GB(free_kb), dirs[i]);
    }
}

/* Runs nvidia-smi. Returns its exit code, or -1 if it did not end in time: when the driver
 * hangs, not even SIGKILL ends it, so nothing here may wait for it without a limit. */
static int run_nvidia_smi(char *text, size_t cap)
{
    static pid_t stuck;
    int fd[2], status = 0;
    size_t n = 0;
    *text = 0;
    if (stuck && waitpid(stuck, NULL, WNOHANG) == 0) return -1; /* the last one is still there */
    stuck = 0;
    if (pipe2(fd, O_CLOEXEC)) return 127;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fd[1], 1), dup2(fd[1], 2);
        execlp("nvidia-smi", "nvidia-smi", "--query-gpu=index,memory.used,memory.total",
               "--format=csv,noheader,nounits", (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    bool closed = pid < 0, ended = pid < 0;
    for (ms_t end = now_ms() + GPU_WAIT_MS, left; !ended && (left = end - now_ms()) > 0;) {
        struct pollfd p = {.fd = fd[0], .events = POLLIN};
        if (closed) {
            ended = waitpid(pid, &status, WNOHANG) != 0;
            if (!ended) poll(NULL, 0, 20);
        } else if (poll(&p, 1, (int)left) > 0) {
            ssize_t r = read(fd[0], text + n, cap - 1 - n);
            if (r > 0) n += (size_t)r; else closed = true;
        }
    }
    close(fd[0]);
    text[n] = 0;
    if (!ended) { kill(pid, SIGKILL), stuck = pid; return -1; }
    return pid > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 127;
}

int gpu_report(char *out, size_t cap)
{
    static char text[16384];
    int code = run_nvidia_smi(text, sizeof text);
    *out = 0;
    if (code == 127) return -1; /* no nvidia-smi here */
    if (code < 0) { snprintf(out, cap, "GPU problem: nvidia-smi does not answer"); return 0; }
    for (char *rest = text, *line; (line = strsep(&rest, "\n"));) {
        int gpu;
        long used, total;
        size_t n = strlen(out);
        if (!*line) continue;
        if (sscanf(line, "%d, %ld, %ld", &gpu, &used, &total) != 3)
            snprintf(out + n, cap - n, "%sGPU problem: %.150s", n ? "; " : "", line);
        else if (used >= total * 98 / 100)
            snprintf(out + n, cap - n, "%sGPU %d memory is full (%ld of %ld MB)", n ? "; " : "", gpu, used, total);
    }
    return 0;
}

/* Figures change all the time, so the text is compared without its digits. */
static void without_digits(char *to, const char *from)
{
    for (; *from; from++) if (*from < '0' || *from > '9') *to++ = *from;
    *to = 0;
}

static void report_change(char *before, const char *now_text, const char *good, size_t cap)
{
    char a[1024], b[1024];
    without_digits(a, before), without_digits(b, now_text);
    if (!strcmp(a, b)) return;
    size_t n = stamp(a, 32);
    n += (size_t)snprintf(a + n, sizeof a - n, "%.900s\n", *now_text ? now_text : good);
    write_log(a, n);
    snprintf(before, cap, "%s", now_text);
}

void help(const struct config *c, const volatile bool *tight, int in)
{
    static char buf[4096], disk[1024], gpu[1024], text[1024];
    signal(SIGINT, SIG_IGN), signal(SIGTERM, SIG_IGN), signal(SIGHUP, SIG_IGN); /* it ends when the guard has */
    signal(SIGCHLD, SIG_DFL);
    log_path = c->log;
    open_log();
    bool gpus = c->gpu_check;
    ms_t next_check = 0;
    for (;;) {
        struct pollfd p = {.fd = in, .events = POLLIN};
        if (poll(&p, 1, 10000) > 0) {
            ssize_t n = read(in, buf, sizeof buf);
            if (n <= 0) return; /* the guard is gone */
            write_log(buf, (size_t)n);
        }
        if (*tight || now_ms() < next_check) continue;
        next_check = now_ms() + 60000;
        check_disk(c->disk_min_kb, text, sizeof text);
        report_change(disk, text, "disk space is fine again", sizeof disk);
        if (gpus && gpu_report(text, sizeof text)) gpus = false;
        else if (gpus) report_change(gpu, text, "GPUs are fine again", sizeof gpu);
    }
}
