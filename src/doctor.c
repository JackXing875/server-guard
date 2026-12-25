/* "server-guard doctor": what would go wrong on this machine if memory ran out? */
#include "guard.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void line(const char *verdict, const char *text) { printf("%-5s %s\n", verdict, text); }

static void check_memory(const struct meminfo *m)
{
    char t[400];
    snprintf(t, sizeof t, "memory: %.1f of %.1f GB available", GB(m->avail), GB(m->total));
    line(m->avail > m->total / 10 ? "ok" : "WARN", t);
    bool full = m->swap_free < m->swap_total / 10;
    snprintf(t, sizeof t, "swap: %.1f of %.1f GB free%s", GB(m->swap_free), GB(m->swap_total),
             !m->swap_total ? ": no cushion when memory runs out" : full ? ": no cushion left" : "");
    line(full || !m->swap_total ? "WARN" : "ok", t);

    long mine, old;
    shm_files(&mine, &old);
    snprintf(t, sizeof t, "files in memory (/dev/shm and other tmpfs): %.1f GB, no kill can free them; %.1f GB are yours, "
             "%.1f GB of that unused for a week", GB(m->shmem), GB(mine), GB(old));
    line(m->shmem > m->total / 10 ? "WARN" : "ok", t);
}

/* The kernel kills the highest oom_score first. Is that a process whose death would help? */
static void check_oom_order(void)
{
    static struct { int score; long kb; char name[16]; } p[8192];
    int n = 0, big = -1, before = 0, first = -1;
    char path[300], buf[4096], t[400];
    DIR *d = opendir("/proc");
    for (struct dirent *e; d && (e = readdir(d));) {
        struct proc q;
        if (!isdigit((unsigned char)e->d_name[0]) || n == 8192) continue;
        snprintf(path, sizeof path, "/proc/%s/status", e->d_name);
        if (read_small(path, buf, sizeof buf) <= 0) continue;
        parse_status(buf, &q.now);
        if (!(p[n].kb = q.now.mem_kb)) continue;
        snprintf(path, sizeof path, "/proc/%s/stat", e->d_name);
        if (read_small(path, buf, sizeof buf) <= 0 || parse_stat(buf, &q)) continue;
        snprintf(path, sizeof path, "/proc/%s/oom_score", e->d_name);
        if (read_small(path, buf, sizeof buf) <= 0) continue;
        memcpy(p[n].name, q.comm, sizeof q.comm);
        p[n++].score = atoi(buf);
    }
    if (d) closedir(d);
    for (int i = 0; i < n; i++) if (big < 0 || p[i].kb > p[big].kb) big = i;
    for (int i = 0; i < n; i++) {
        if (p[i].score <= p[big].score || p[i].kb > 100 * 1024) continue;
        before++;
        if (first < 0 || p[i].score > p[first].score) first = i;
    }
    if (before)
        snprintf(t, sizeof t, "kernel OOM killer: would kill %d small processes first (%s: score %d, %ld MB), "
                 "before the biggest one (%s: score %d, %.1f GB)", before, p[first].name, p[first].score,
                 p[first].kb / 1024, p[big].name, p[big].score, GB(p[big].kb));
    else
        snprintf(t, sizeof t, "kernel OOM killer: would start with a big process");
    line(before ? "WARN" : "ok", t);
}

static void check_system(void)
{
    char buf[256], cmd[128];
    if (read_small("/sys/kernel/mm/lru_gen/min_ttl_ms", buf, sizeof buf) > 0 && atoi(buf) == 0)
        line("note", "thrashing protection of the kernel is off (lru_gen/min_ttl_ms = 0); only root can turn it on");
    snprintf(cmd, sizeof cmd, "systemctl is-active -q systemd-oomd && systemctl show user-%u.slice -p "
             "ManagedOOMMemoryPressure --value 2>/dev/null", geteuid());
    FILE *p = popen(cmd, "r");
    if (p && fgets(buf, sizeof buf, p) && !strncmp(buf, "auto", 4))
        line("note", "systemd-oomd runs, but does not watch programs started from ssh sessions");
    if (p) pclose(p);
}

static int ssh_port(void)
{
    char buf[256];
    int port = 22;
    FILE *f = fopen("/etc/ssh/sshd_config", "r");
    while (f && fgets(buf, sizeof buf, f)) if (sscanf(buf, " Port %d", &port) == 1) break;
    if (f) fclose(f);
    return port;
}

static void check_ssh(void)
{
    char buf[64] = "", t[200];
    int port = ssh_port(), fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct timeval limit = {.tv_sec = 15};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    ms_t start = now_ms();
    bool ok = !connect(fd, (struct sockaddr *)&a, sizeof a) && recv(fd, buf, sizeof buf - 1, 0) > 0 &&
              !strncmp(buf, "SSH-", 4);
    ms_t took = now_ms() - start;
    close(fd);
    if (ok) snprintf(t, sizeof t, "ssh: port %d answers in %lld ms", port, took);
    else snprintf(t, sizeof t, "ssh: no answer on port %d of this machine", port);
    line(ok && took < 2000 ? "ok" : "WARN", t);
}

int cmd_doctor(const struct config *c)
{
    static char buf[8192];
    char t[1200];
    struct meminfo m;
    struct statvfs v;
    if (read_small("/proc/meminfo", buf, sizeof buf) <= 0 || parse_meminfo(buf, &m)) return 1;
    check_memory(&m);
    check_oom_order();
    check_system();
    if (read_small("/proc/pressure/memory", buf, sizeof buf) <= 0)
        line("WARN", "no /proc/pressure/memory: stalls with free memory left cannot be noticed");
    check_ssh();
    if (!statvfs("/", &v)) {
        double kb = (double)v.f_bavail * v.f_frsize / 1024;
        snprintf(t, sizeof t, "disk: %.1f GB left on /", GB(kb));
        line(kb < c->disk_min_kb ? "WARN" : "ok", t);
    }
    if (!gpu_report(buf, 1024)) {
        snprintf(t, sizeof t, "%.1024s", *buf ? buf : "GPUs: the driver answers and no card is full");
        line(*buf ? "WARN" : "ok", t);
    }
    fflush(stdout);
    return cmd_status() ? 1 : 0;
}
