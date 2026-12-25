/* Reading /proc. Only files that cannot block on another process are used here: stat, status
 * and exe, never cmdline, maps, smaps or io. */
#include "guard.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif

#define RECENT_MS 2000
#define MARK_MS 10000
#define SCAN_MS 500 /* during a stall every look can take long, and nothing is decided meanwhile */

ms_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (ms_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

ssize_t read_small(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n >= 0) buf[n] = 0;
    return n;
}

long long parse_field(const char *text, const char *name)
{
    size_t len = strlen(name);
    for (const char *s = text; s; s = strchr(s, '\n')) {
        if (*s == '\n') s++;
        if (!strncmp(s, name, len) && (s[len] == ' ' || s[len] == '\t'))
            return strtoll(s + len, NULL, 10);
    }
    return -1;
}

int parse_meminfo(const char *text, struct meminfo *m)
{
    m->total = (long)parse_field(text, "MemTotal:");
    m->avail = (long)parse_field(text, "MemAvailable:");
    m->free = (long)parse_field(text, "MemFree:");
    m->swap_total = (long)parse_field(text, "SwapTotal:");
    m->swap_free = (long)parse_field(text, "SwapFree:");
    m->anon = (long)parse_field(text, "AnonPages:");
    m->shmem = (long)parse_field(text, "Shmem:");
    return m->total > 0 && m->avail >= 0 ? 0 : -1;
}

double parse_psi_full10(const char *text)
{
    const char *s = strstr(text, "full avg10=");
    return s ? strtod(s + 11, NULL) : 0;
}

int parse_stat(const char *text, struct proc *p)
{
    /* the name may itself contain spaces and brackets, so look for the last ')' */
    const char *left = strchr(text, '('), *right = strrchr(text, ')');
    if (!left || !right || right < left) return -1;
    size_t len = (size_t)(right - left - 1);
    if (len >= sizeof p->comm) len = sizeof p->comm - 1;
    int ppid, pgid, threads;
    char state;
    unsigned long long stime, start, stack;
    if (sscanf(right + 1, " %c %d %d %*d %*d %*d %*u %*u %*u %*u %*u %*u %llu %*d %*d %*d %*d %d %*d %llu"
               " %*u %*d %*u %*u %*u %llu", &state, &ppid, &pgid, &stime, &threads, &start, &stack) != 7)
        return -1;
    p->pid = atoi(text), p->ppid = ppid, p->pgid = pgid;
    p->state = state, p->threads = threads, p->start = start, p->stack = stack;
    memcpy(p->comm, left + 1, len);
    p->comm[len] = 0;
    p->now.kernel_ms = (long)(stime * 1000 / (unsigned long long)sysconf(_SC_CLK_TCK));
    return 0;
}

void parse_status(const char *text, struct usage *u)
{
    long long rss = parse_field(text, "RssAnon:"), swap = parse_field(text, "VmSwap:"),
              shm = parse_field(text, "RssShmem:");
    u->mem_kb = (long)((rss > 0 ? rss : 0) + (swap > 0 ? swap : 0));
    u->shm_kb = (long)(shm > 0 ? shm : 0);
}

bool is_stopped(const struct proc *p) { return p->state == 'T' || p->state == 't'; }

static bool same_process(const struct proc *p)
{
    char path[64], buf[1024];
    struct proc q;
    snprintf(path, sizeof path, "/proc/%d/stat", (int)p->pid);
    return read_small(path, buf, sizeof buf) > 0 && !parse_stat(buf, &q) && q.start == p->start;
}

int send_signal(const struct proc *p, int sig)
{
    if (p->pidfd >= 0) return (int)syscall(SYS_pidfd_send_signal, p->pidfd, sig, NULL, 0);
    if (!same_process(p)) { errno = ESRCH; return -1; } /* kernels before 5.3 */
    return kill(p->pid, sig);
}

struct proc *lookup(struct table *t, pid_t pid)
{
    static int hint; /* /proc lists pids in order, so the next one is usually here */
    for (int k = 0; k < t->n; k++) {
        int i = (hint + k) % t->n;
        if (t->p[i].pid == pid) { hint = i + 1; return &t->p[i]; }
    }
    return NULL;
}

static void drop(struct table *t, int i)
{
    if (t->p[i].pidfd >= 0) close(t->p[i].pidfd);
    memmove(&t->p[i], &t->p[i + 1], (size_t)(t->n - i - 1) * sizeof *t->p);
    t->n--;
}

bool wanted(uid_t uid)
{
    uid_t me = geteuid();
    return me ? uid == me : uid >= 1000 && uid < 65534;
}

static void scan_one(struct table *t, const struct config *c, pid_t pid)
{
    char path[64], buf[4096];
    struct proc now = {.pidfd = -1};
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    if (read_small(path, buf, sizeof buf) <= 0 || parse_stat(buf, &now)) return;
    struct proc *p = lookup(t, pid);
    if (p && p->start != now.start) drop(t, (int)(p - t->p)), p = NULL; /* pid reused */
    if (now.state == 'Z') {
        /* its first thread has ended, but until the others have, its memory is still in use */
        if (p && now.threads > 1) p->state = 'Z', p->seen = true;
        return;
    }
    snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
    if (read_small(path, buf, sizeof buf) <= 0) return;
    parse_status(buf, &now.now);

    bool fresh = !p, renamed = fresh || p->stack != now.stack || strcmp(p->comm, now.comm); /* exec */
    if (fresh) {
        if (t->n == MAX_PROCS) return;
        const struct proc *parent = lookup(t, now.ppid);
        p = &t->p[t->n++];
        *p = now;
        p->now.mem_kb = 0;
        if (parent && parent->stack == now.stack && now.stack) /* forked: it only borrows that memory */
            p->inherited_kb = parent->now.mem_kb + parent->inherited_kb;
        if (parent && parent->adj_raised) p->adj_raised = true, p->adj_before = parent->adj_before;
        p->pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
        if (p->pidfd >= 0 && !same_process(p)) { drop(t, t->n - 1); return; }
    } else if (p->stack != now.stack) { /* exec: all new */
        p->inherited_kb = 0;
    } else if (p->ppid != now.ppid) { /* the parent is gone: the memory is its own now, but that is no growth */
        for (int i = 0; i < 2; i++) p->recent[i].mem_kb += p->inherited_kb, p->mark[i].mem_kb += p->inherited_kb;
        p->inherited_kb = 0;
    }
    if (p->inherited_kb > now.now.mem_kb) p->inherited_kb = now.now.mem_kb;
    now.now.mem_kb -= p->inherited_kb;
    now.now.written_kb = p->now.written_kb; /* counted in read_reports() */
    if (renamed) {
        char exe[512];
        snprintf(path, sizeof path, "/proc/%d/exe", (int)pid);
        ssize_t len = readlink(path, exe, sizeof exe - 1);
        exe[len > 0 ? len : 0] = 0;
        memcpy(p->comm, now.comm, sizeof p->comm);
        p->protect = is_protected(c, p->comm, exe) || pid == getpid();
    }
    p->ppid = now.ppid, p->pgid = now.pgid, p->threads = now.threads;
    p->stack = now.stack, p->state = now.state, p->now = now.now;
    /* what already ran before us is not "growing"; what starts later is */
    if (fresh && !t->primed) p->recent[0] = p->recent[1] = p->mark[0] = p->mark[1] = p->now;
    p->seen = true;
}

void keep_history(struct table *t, ms_t now)
{
    if (!t->primed) {
        t->recent[0] = t->recent[1] = t->mark[0] = t->mark[1] = t->now;
        t->recent_at = t->marked_at = now;
        t->primed = true;
    }
    if (now - t->recent_at >= RECENT_MS) {
        for (struct proc *p = t->p; p < t->p + t->n; p++) {
            /* after 512 x 2 s = 17 minutes only a third counts; for paused ones time stands still */
            p->blame_kb += net_change(t, p) - (p->paused ? 0 : p->blame_kb / 512);
            p->recent[1] = p->recent[0], p->recent[0] = p->now;
        }
        t->recent[1] = t->recent[0], t->recent[0] = t->now;
        t->recent_at = now;
    }
    if (now - t->marked_at >= MARK_MS) {
        for (struct proc *p = t->p; p < t->p + t->n; p++) p->mark[1] = p->mark[0], p->mark[0] = p->now;
        t->mark[1] = t->mark[0], t->mark[0] = t->now;
        t->marked_at = now;
    }
}

void scan(struct table *t, const struct config *c, const struct meminfo *m, ms_t now)
{
    static DIR *dir;
    struct dirent *e;
    struct stat st;
    ms_t end = now_ms() + SCAN_MS;
    if (!dir && !(dir = opendir("/proc"))) return;
    if (!t->unfinished) {
        rewinddir(dir);
        for (int i = 0; i < t->n; i++) t->p[i].seen = false;
    }
    t->unfinished = false;
    while (!t->unfinished && (e = readdir(dir))) {
        if (isdigit((unsigned char)e->d_name[0]) && !fstatat(dirfd(dir), e->d_name, &st, 0) && wanted(st.st_uid))
            scan_one(t, c, atoi(e->d_name));
        t->unfinished = t->primed && now_ms() > end;
    }
    for (int i = t->n - 1; i >= 0 && !t->unfinished; i--)
        if (!t->p[i].seen) drop(t, i);
    t->now.anon_kb = m->anon, t->now.shmem_kb = m->shmem;
    keep_history(t, now);
}
