/* The daemon. The main process must never wait for anything: its memory is locked, it writes to no
 * disk, and what may block is left to two other processes, see helper.c and shm.c. */
#include "guard.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef SYS_process_mrelease
#define SYS_process_mrelease 448
#endif

/* Not in /dev/shm: there everybody could create or lock the file of root first. */
#define ROOT_STATE "/run/server-guard"
#define IMMUNE_MS (10 * 60 * 1000)

/* Shared with "status" and "resume", and with the next guard if this one dies. */
struct state {
    char magic[16];
    int pid, npaused;
    bool raised;                    /* oom_score_adj of big jobs is raised at the moment */
    bool dry_run;
    struct { int pid; unsigned long long start; } paused[MAX_PROCS];
    char text[8192];
};
static const char MAGIC[16] = "server-guard 2"; /* change it together with struct state */

static struct state *st;
static int lock_fd = -1;            /* the state file; its lock says that a guard is running */
static volatile bool *tight;        /* memory is short: the helper then starts nothing extra */
static struct table procs;
static struct job jobs[MAX_JOBS];
static const struct config *cfg;
static volatile sig_atomic_t quit;
static char last_event[256] = "none";

static void on_signal(int sig) { (void)sig; quit = 1; }

/* ---- the two other processes ------------------------------------------------ */

static int log_fd = -1, shm_fd = -1;
static bool helper_lost, watcher_lost;

static void run_helper(int fd) { help(cfg, tight, fd); }

/* Returns our end of a pipe to a new process that does the work, or -1. */
static int start_child(void (*work)(int), bool it_reads)
{
    int fd[2];
    if (pipe2(fd, O_CLOEXEC)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fd[!it_reads], 3); /* and close the rest, above all the lock: it belongs to the guard */
        if (syscall(SYS_close_range, 4, ~0U, 0)) for (int i = 4; i < 1024; i++) close(i);
        work(3);
        _exit(0);
    }
    close(fd[!it_reads]);
    if (pid < 0) { close(fd[it_reads]); return -1; }
    fcntl(fd[it_reads], F_SETFL, O_NONBLOCK);
    return fd[it_reads];
}

static void start_children(void)
{
    if (log_fd < 0 || helper_lost) close(log_fd), log_fd = start_child(run_helper, true), helper_lost = log_fd < 0;
    if (shm_fd < 0 || watcher_lost) close(shm_fd), shm_fd = start_child(watch_shm, false), watcher_lost = shm_fd < 0;
}

/* ---- log: lines wait in memory until the helper takes them ------------------ */

static char pending[1 << 16];
static size_t npending;

static void flush_log(void)
{
    while (npending) {
        ssize_t w = write(log_fd, pending, npending); /* never blocks */
        if (w <= 0) { helper_lost = w < 0 && errno != EAGAIN && errno != EINTR; return; }
        npending -= (size_t)w;
        memmove(pending, pending + w, npending);
    }
}

__attribute__((format(printf, 2, 3))) static void say(bool event, const char *fmt, ...)
{
    char line[1024];
    size_t n = stamp(line, sizeof line);
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(line + n, sizeof line - n - 1, fmt, ap);
    va_end(ap);
    n += w < 0 ? 0 : (size_t)w < sizeof line - n - 1 ? (size_t)w : sizeof line - n - 2;
    if (event) snprintf(last_event, sizeof last_event, "%.*s", (int)n, line);
    line[n++] = '\n';
    if (npending + n <= sizeof pending) memcpy(pending + npending, line, n), npending += n;
    flush_log();
}

/* ---- shared state ------------------------------------------------------------- */

static void state_path(char *buf, size_t cap)
{
    if (geteuid()) snprintf(buf, cap, "/dev/shm/server-guard-%u", geteuid());
    else snprintf(buf, cap, ROOT_STATE);
}

/* Everybody may read the state of root, and could then lock it: so root locks another file. */
static int lock_state(int fd)
{
    static int own = -1;
    if (geteuid() == 0 && own < 0) own = open(ROOT_STATE ".lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    return flock(geteuid() ? fd : own, LOCK_EX | LOCK_NB);
}

static struct state *map_state(const char *path, bool create, int *fd_out)
{
    int fd = open(path, (create ? O_RDWR | O_CREAT : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC, geteuid() ? 0600 : 0644);
    struct stat s;
    if (fd < 0) return NULL;
    if (fstat(fd, &s) || !S_ISREG(s.st_mode) || (s.st_uid != geteuid() && s.st_uid != 0) ||
        (create && lock_state(fd)) ||
        (create && s.st_size != sizeof(struct state) && ftruncate(fd, sizeof(struct state))) ||
        (!create && s.st_size != sizeof(struct state))) {
        int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }
    /* if /dev/shm is full, writing to the file would crash the guard: keep the state to itself then */
    bool full = create && posix_fallocate(fd, 0, sizeof(struct state));
    struct state *m = mmap(NULL, sizeof *m, PROT_READ | (create ? PROT_WRITE : 0),
                           full ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_SHARED, full ? -1 : fd, 0);
    if (m == MAP_FAILED || !fd_out) close(fd); else *fd_out = fd;
    return m == MAP_FAILED ? NULL : m;
}

/* Somebody may clean up /dev/shm. Then make a new state file, or cron would soon start a second
 * guard. Returns false if one is running already. */
static bool keep_state(const char *path)
{
    struct stat a, b;
    if (geteuid() == 0) return true;
    if (!stat(path, &a) && !fstat(lock_fd, &b) && a.st_ino == b.st_ino && a.st_dev == b.st_dev) return true;
    int fd;
    struct state *fresh = map_state(path, true, &fd);
    if (!fresh) return errno != EWOULDBLOCK;
    memcpy(fresh, st, sizeof *st);
    munmap(st, sizeof *st), close(lock_fd);
    st = fresh, lock_fd = fd;
    return true;
}

static bool alive(const struct state *s) { return s && s->pid && (!kill(s->pid, 0) || errno == EPERM); }

static void save_paused(void)
{
    int n = 0;
    if (cfg->dry_run) return; /* the list may be that of a real guard that died */
    for (int i = 0; i < procs.n; i++)
        if (procs.p[i].paused)
            st->paused[n].pid = procs.p[i].pid, st->paused[n++].start = procs.p[i].start;
    st->npaused = n;
}

/* A guard that was killed leaves jobs paused; the next one takes them over. */
static void adopt_paused(ms_t now)
{
    int found = 0;
    for (int k = 0; k < st->npaused && k < MAX_PROCS && !cfg->dry_run; k++)
        for (int i = 0; i < procs.n; i++) {
            struct proc *p = &procs.p[i];
            if (p->pid != st->paused[k].pid || p->start != st->paused[k].start) continue;
            if (!is_stopped(p) && p->state != 'D') continue; /* continued by hand meanwhile */
            p->paused = true, p->paused_at = now, found++;
        }
    if (found) say(true, "took over %d process%s that an earlier guard had paused", found, found == 1 ? "" : "es");
}

/* ---- acting ------------------------------------------------------------------------ */

static int act_on(const struct proc *p, int sig) { return cfg->dry_run ? 0 : send_signal(p, sig); }

static void resume_proc(struct proc *p)
{
    act_on(p, SIGCONT);
    p->paused = false;
    p->recent[0] = p->recent[1] = p->mark[0] = p->mark[1] = p->now; /* growth counts from here */
}

static void perform(const struct decision *d, const struct meminfo *m, double psi, ms_t now)
{
    static int members[MAX_PROCS];
    static const struct { const char *verb; int sig; } how[] = {
        [ACT_PAUSE] = {"paused", SIGSTOP}, [ACT_RESUME] = {"resumed", SIGCONT},
        [ACT_STOP] = {"stopped", SIGTERM}, [ACT_KILL] = {"killed", SIGKILL},
    };
    if (d->act == ACT_NONE) return;
    const struct job *j = &jobs[d->job];
    int n = pick_members(&procs, d, members, MAX_PROCS), count = 0;
    long kb = 0;
    for (int i = 0; i < n && d->act == ACT_PAUSE; i++) {
        struct proc *p = &procs.p[members[i]];
        p->paused = true, p->paused_at = now, p->continued_at = 0;
    }
    save_paused(); /* before the signals, so that the next guard knows them even if this one dies here */
    for (int i = 0; i < n; i++) {
        struct proc *p = &procs.p[members[i]];
        if (d->act == ACT_RESUME) {
            resume_proc(p);
            if (d->immune) p->immune_until = now + IMMUNE_MS;
        } else if (act_on(p, how[d->act].sig)) { /* it has just ended */
            p->paused = false;
            continue;
        } else if (d->act != ACT_PAUSE) {
            if (p->paused || is_stopped(p)) act_on(p, SIGCONT), p->paused = false; /* or it never sees SIGTERM */
            p->stop_at = now, p->killed = d->act == ACT_KILL;
        }
        count++, kb += p->now.mem_kb;
    }
    save_paused();
    char name[32] = "small jobs";
    if (j->pgid) snprintf(name, sizeof name, "job %d", (int)j->pgid);
    say(true, "%s%s %s (%s): %d process%s, %.1f GB, +%.1f GB lately; %s (%.1f GB available, pressure %.0f%%)",
        cfg->dry_run ? "DRY RUN, not done: " : "", how[d->act].verb, name, procs.p[n ? members[0] : j->biggest].comm,
        count, count == 1 ? "" : "es", GB(kb), GB(j->growth_kb), d->why, GB(m->avail), psi);
}

static void follow_up(long room_kb, double psi, ms_t now)
{
    int continued = 0;
    const char *name = "";
    for (int i = 0; i < procs.n; i++) {
        struct proc *p = &procs.p[i];
        if (p->paused && !cfg->dry_run) {
            if (p->protect) resume_proc(p); /* it was renamed or the settings have changed */
            /* under pressure it may take a while to get out of the kernel and stop */
            else if (is_stopped(p) || p->state == 'D' || p->state == 'Z' || psi >= 20) p->continued_at = 0;
            else if (!p->continued_at) p->continued_at = now;
            else if (now - p->continued_at >= 1000) {
                /* its owner continued it, or its parent did, as tmux does: respect that */
                resume_proc(p);
                p->immune_until = now + IMMUNE_MS;
                continued++, name = p->comm;
            }
        }
        if (!p->stop_at) continue;
        ms_t age = now - p->stop_at;
        if (cfg->dry_run) {
            if (age > 60000) p->stop_at = 0;
        } else if (!p->killed && (age >= cfg->grace_ms || room_kb <= cfg->kill_kb)) {
            p->killed = !send_signal(p, SIGKILL);
            say(false, "process %d (%s) had not exited yet: killed", (int)p->pid, p->comm);
        } else if (p->killed && age >= cfg->grace_ms + 10000) {
            say(true, "process %d (%s) cannot be killed; ignoring it from now on", (int)p->pid, p->comm);
            p->stop_at = 0, p->protect = true;
        }
        if (p->killed && p->pidfd >= 0) syscall(SYS_process_mrelease, p->pidfd, 0); /* frees it sooner */
    }
    if (!continued) return;
    say(true, "somebody else continued %d paused process%s (%s): will not be paused again for 10 minutes",
        continued, continued == 1 ? "" : "es", name);
    save_paused();
}

/* While memory is short, make the kernel's own OOM killer choose a big job of ours rather
 * than small desktop services, which systemd gives a score of 200 and restarts at once. */
static void adjust_oom(bool raise)
{
    for (int i = 0; i < procs.n; i++) {
        struct proc *p = &procs.p[i];
        if (p->protect || p->adj_raised == raise || (raise && p->now.mem_kb < 100 * 1024)) continue;
        char path[64], buf[16];
        snprintf(path, sizeof path, "/proc/%d/oom_score_adj", (int)p->pid);
        if (raise) {
            if (read_small(path, buf, sizeof buf) <= 0) continue;
            p->adj_before = atoi(buf);
            if (p->adj_before == cfg->oom_adj) p->adj_before = 0; /* an earlier guard raised it */
            else if (p->adj_before > cfg->oom_adj) continue;
        }
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd < 0) continue;
        int n = snprintf(buf, sizeof buf, "%d", raise ? cfg->oom_adj : p->adj_before);
        if (write(fd, buf, (size_t)n) == n || !raise) p->adj_raised = raise;
        close(fd);
    }
}

/* ---- reporting --------------------------------------------------------------------- */

static void write_status(const struct meminfo *m, double psi, int n, const char *since)
{
    static char text[sizeof st->text];
    static bool shown[MAX_JOBS];
    size_t len = (size_t)snprintf(text, sizeof text,
        "server-guard %s, process %d, running since %s%s\n"
        "memory    %.1f of %.1f GB available; pause below %.1f, stop below %.1f, kill below %.1f\n"
        "pressure  %.0f%% of the last 10 s stalled on memory; limit %.0f%%\n"
        "last act  %s\n%8s %9s %9s %6s  %-15s %s\n",
        VERSION, (int)getpid(), since, cfg->dry_run ? ", DRY RUN: only reports" : "", GB(m->avail), GB(m->total),
        GB(cfg->pause_kb), GB(cfg->stop_kb), GB(cfg->kill_kb), psi, cfg->stall_pct,
        last_event, "job", "memory", "growth", "procs", "biggest", "state");
    memset(shown, 0, sizeof shown);
    for (int row = 0; row < 12; row++) {
        int best = -1;
        for (int i = 0; i < n; i++) /* paused ones first, then by size */
            if (!shown[i] && (jobs[i].npaused || jobs[i].mem_kb >= 50 * 1024) &&
                (best < 0 || !jobs[i].npaused < !jobs[best].npaused ||
                 (!jobs[i].npaused == !jobs[best].npaused && jobs[i].mem_kb > jobs[best].mem_kb)))
                best = i;
        if (best < 0 || len >= sizeof text - 200) break;
        const struct job *j = &jobs[best];
        shown[best] = true;
        char paused[32] = "", id[16] = "small";
        if (j->pgid) snprintf(id, sizeof id, "%d", (int)j->pgid);
        if (j->npaused == j->nprocs) snprintf(paused, sizeof paused, "PAUSED");
        else if (j->npaused) snprintf(paused, sizeof paused, "PAUSED: %d of %d", j->npaused, j->nprocs);
        len += (size_t)snprintf(text + len, sizeof text - len, "%8s %6.1f GB %6.1f GB %6d  %-15s %s\n",
                                id, GB(j->mem_kb), GB(j->growth_kb), j->nprocs, procs.p[j->biggest].comm,
                                j->stopping ? "stopping" : paused);
    }
    memcpy(st->text, text, sizeof text);
}

/* Numbers for the next investigation: during a stall no other tool gets to write any. */
static void write_evidence(int vmstat_fd, const struct meminfo *m, double psi, ms_t *slowest, ms_t now)
{
    static const char *const names[] = {"oom_kill", "allocstall_movable", "pgscan_direct",
                                        "workingset_refault_file", "compact_stall"};
    static long long before[5];
    static ms_t last;
    static char buf[16384];
    ssize_t n = pread(vmstat_fd, buf, sizeof buf - 1, 0);
    if (n <= 0) return;
    buf[n] = 0;
    long long v[5];
    double s = last ? (now - last) / 1000.0 : 0;
    for (int i = 0; i < 5; i++) v[i] = parse_field(buf, names[i]);
    if (s > 0 && s < 60)
        say(false, "watch: %.1f GB available, %.1f free, pressure %.0f%%, OOM kills +%lld; per second: "
            "%.0f direct reclaims, %.0f pages scanned, %.0f cache refaults, %.0f compactions; "
            "slowest look around took %lld ms",
            GB(m->avail), GB(m->free), psi, v[0] - before[0], (v[1] - before[1]) / s, (v[2] - before[2]) / s,
            (v[3] - before[3]) / s, (v[4] - before[4]) / s, *slowest);
    memcpy(before, v, sizeof v);
    last = now, *slowest = 0;
}

/* ---- main loop ------------------------------------------------------------------------ */

static void prepare_self(void)
{
    struct rlimit files;
    if (!getrlimit(RLIMIT_NOFILE, &files)) files.rlim_cur = files.rlim_max, setrlimit(RLIMIT_NOFILE, &files);
    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, NULL), sigaction(SIGTERM, &sa, NULL), sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN), signal(SIGCHLD, SIG_IGN);
    int self = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (self >= 0) { ssize_t r = geteuid() ? write(self, "0", 1) : write(self, "-1000", 5); (void)r; close(self); }
    if (geteuid() == 0) setpriority(PRIO_PROCESS, 0, -20);
}

int cmd_run(struct config *c)
{
    char path[64], since[32], buf[8192];
    cfg = c;
    const struct state *root = geteuid() ? map_state(ROOT_STATE, false, NULL) : NULL;
    if (alive(root) && !root->dry_run) {
        fprintf(stderr, "server-guard: one for all users is running already\n");
        return 0;
    }
    state_path(path, sizeof path);
    if (!(st = map_state(path, true, &lock_fd))) {
        if (errno == EWOULDBLOCK) { fprintf(stderr, "server-guard: already running\n"); return 0; }
        fprintf(stderr, "server-guard: %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (memcmp(st->magic, MAGIC, sizeof MAGIC)) memset(st, 0, sizeof *st), memcpy(st->magic, MAGIC, sizeof MAGIC);
    st->pid = getpid();
    st->dry_run = c->dry_run;
    tzset();
    stamp(since, sizeof since);
    prepare_self();
    tight = mmap(NULL, sizeof *tight, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (tight == MAP_FAILED) { perror("server-guard"); return 1; }
    start_children();

    int mem_fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC), vm_fd = open("/proc/vmstat", O_RDONLY | O_CLOEXEC);
    int psi_fd = open("/proc/pressure/memory", O_RDONLY | O_CLOEXEC);
    say(true, "started%s: pause below %.1f GB, stop below %.1f GB, kill below %.1f GB",
        c->dry_run ? " (DRY RUN)" : "", GB(c->pause_kb), GB(c->stop_kb), GB(c->kill_kb));
    struct stat file;
    if (fstat(lock_fd, &file) || file.st_blocks == 0)
        say(false, "warning: /dev/shm is full, so \"server-guard status\" will not work");
    if (mlockall(MCL_CURRENT | MCL_FUTURE)) say(false, "warning: cannot lock memory: %s", strerror(errno));
    if (psi_fd < 0) say(false, "warning: no /proc/pressure/memory: only low memory is noticed, not stalls");

    struct memo memo = {0};
    ms_t evidence_at = 0, children_at = now_ms(), slowest = 0;
    while (!quit) {
        struct meminfo m;
        ms_t now = now_ms();
        ssize_t n = pread(mem_fd, buf, sizeof buf - 1, 0);
        buf[n > 0 ? n : 0] = 0;
        if (parse_meminfo(buf, &m)) { say(true, "cannot read /proc/meminfo"); break; }
        n = psi_fd < 0 ? 0 : pread(psi_fd, buf, sizeof buf - 1, 0);
        buf[n > 0 ? n : 0] = 0;
        double psi = parse_psi_full10(buf);

        if (!procs.primed) {
            long old;
            shm_files(&procs.now.files_kb, &old);
            scan(&procs, c, &m, now);
            adopt_paused(now);
            if (st->raised) adjust_oom(true); /* an earlier guard did: take note, so that it is undone */
        }
        /* act on what the last scan saw: a new scan could take long right now */
        follow_up(m.avail + m.swap_free, psi, now);
        bool ours = geteuid() == 0 || is_ours(c, &procs);
        int njobs = build_jobs(&procs, c, now, jobs, MAX_JOBS);
        struct decision d = decide(c, &memo, &m, psi, ours, jobs, njobs, now);
        perform(&d, &m, psi, now);

        if (c->oom_adj && !c->dry_run) {
            if (m.avail <= c->pause_kb && ours) adjust_oom(true), st->raised = true;
            else if (st->raised && m.avail >= c->resume_kb) adjust_oom(false), st->raised = false;
        }
        if ((m.avail <= c->pause_kb || psi >= 20) && now - evidence_at >= 10000)
            write_evidence(vm_fd, &m, psi, &slowest, now), evidence_at = now;

        *tight = m.avail < c->resume_kb || psi >= 10;
        scan(&procs, c, &m, now);
        watcher_lost |= !read_reports(&procs, shm_fd);
        write_status(&m, psi, build_jobs(&procs, c, now, jobs, MAX_JOBS), since);
        if (!keep_state(path)) { say(true, "another guard has taken over"); break; }
        flush_log();
        if ((helper_lost || watcher_lost) && !*tight && now - children_at > 60000) start_children(), children_at = now;
        if (now_ms() - now > slowest) slowest = now_ms() - now;
        poll(NULL, 0, d.again ? 0 : *tight ? 250 : 1000);
    }
    for (int i = 0; i < procs.n; i++) if (procs.p[i].paused) resume_proc(&procs.p[i]);
    if (st->raised) adjust_oom(false), st->raised = false;
    save_paused();
    say(true, "stopped");
    st->pid = 0;
    return 0;
}

int cmd_status(void)
{
    char path[64];
    state_path(path, sizeof path);
    const struct state *s = map_state(path, false, NULL);
    if (!alive(s)) s = map_state(ROOT_STATE, false, NULL);
    if (!alive(s)) { printf("server-guard is not running\n"); return 3; }
    fputs(s->text, stdout);
    return 0;
}

int cmd_resume(void)
{
    char path[64], file[64], buf[1024];
    int n = 0;
    state_path(path, sizeof path);
    struct state *s = map_state(path, false, NULL);
    for (int i = 0; s && i < s->npaused && i < MAX_PROCS; i++) {
        struct proc p = {.pidfd = -1};
        snprintf(file, sizeof file, "/proc/%d/stat", s->paused[i].pid);
        if (read_small(file, buf, sizeof buf) > 0 && !parse_stat(buf, &p) && p.start == s->paused[i].start)
            n += !send_signal(&p, SIGCONT);
    }
    printf("continued %d process%s\n", n, n == 1 ? "" : "es");
    return 0;
}
