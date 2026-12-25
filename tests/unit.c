/* Tests of everything that decides. The last test forks two processes of its own; no other is touched. */
#include "guard.h"

#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed, checks;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

#define G (1024L * 1024) /* kB */
static struct config c;
static struct memo m;

static void reset(void) { config_defaults(&c, 125 * G); memset(&m, 0, sizeof m); }

static struct job job(int pgid, long mem, long growth)
{
    return (struct job){.pgid = pgid, .mem_kb = mem, .running_kb = mem, .growth_kb = growth, .rising_kb = growth / 4,
                        .blame_kb = growth, .nprocs = 1};
}

static void pause_job(struct job *j, ms_t at)
{
    j->npaused = 1, j->paused_at = at, j->paused_kb = j->mem_kb;
    j->running_kb = j->growth_kb = j->rising_kb = j->kernel_ms = 0;
}

static void resume_job(struct job *j, long growth)
{
    j->npaused = 0, j->paused_kb = 0, j->running_kb = j->mem_kb, j->growth_kb = j->rising_kb = growth;
    j->blame_kb += growth;
}

/* one round, on a machine without free swap; with the second look that an innocent job gets */
static struct decision at(long avail, double psi, bool ours, const struct job *j, int n, ms_t now)
{
    struct meminfo mem = {.total = 125 * G, .avail = avail};
    struct decision d = decide(&c, &m, &mem, psi, ours, j, n, now);
    if (!d.again) return d;
    CHECK(d.act == ACT_NONE);
    d = decide(&c, &m, &mem, psi, ours, j, n, now + 10);
    CHECK(!d.again);
    return d;
}

static void test_config(void)
{
    reset();
    CHECK(parse_size("8%", 100 * G) == 8 * G);
    CHECK(parse_size("8% 2G", 100 * G) == 2 * G);
    CHECK(parse_size("512M", 0) == 512 * 1024);
    CHECK(parse_size("12", 100) == -1 && parse_size("", 100) == -1 && parse_size("-1G", 100) == -1);
    CHECK(parse_size("nan%", 100) == -1 && parse_size("5Gx", 100) == -1);
    CHECK(c.pause_kb == 10 * G && c.kill_kb < c.stop_kb && c.stop_kb < c.pause_kb && c.pause_kb < c.resume_kb);
    char a[] = " pause = 20G  # comment", b[] = "nonsense = 1", d[] = "stall = 0", e[] = "", f[] = "protect = my_job*";
    CHECK(!config_line(&c, a, 125 * G) && c.pause_kb == 20 * G);
    CHECK(config_line(&c, b, 0) && config_line(&c, d, 0) && !config_line(&c, e, 0));
    CHECK(!config_line(&c, f, 0) && is_protected(&c, "my_job7", "") && is_protected(&c, "sshd", ""));
    CHECK(is_protected(&c, "2.1.355-8943e0b", "/home/u/.claude/remote/ccd-cli/2.1.355"));
    CHECK(is_protected(&c, "node", "/home/u/.vscode-server/cli/servers/x/server/node"));
    CHECK(!is_protected(&c, "python", "/usr/bin/python3.12"));
}

static void test_parsing(void)
{
    struct proc p = {0};
    CHECK(!parse_stat("42 (a) S (b) R 7 77 5 0 -1 4 1 2 3 4 10 250 0 0 20 0 9 0 987654 1 2 184 3 4 7777 6", &p));
    CHECK(p.pid == 42 && p.ppid == 7 && p.pgid == 77 && p.state == 'R' && p.threads == 9);
    CHECK(p.now.kernel_ms == 2500 && p.start == 987654 && p.stack == 7777 && !strcmp(p.comm, "a) S (b"));
    CHECK(parse_stat("garbage", &p) == -1 && parse_stat("1 (x) S 1", &p) == -1);
    struct usage u;
    parse_status("Name:\tx\nRssAnon:\t     100 kB\nRssShmem:\t 900 kB\nVmSwap:\t      20 kB\n", &u);
    CHECK(u.mem_kb == 120 && u.shm_kb == 900);
    parse_status("Name:\tkthreadd\n", &u);
    CHECK(u.mem_kb == 0 && u.shm_kb == 0);
    CHECK(parse_field("rchar: 5\nwchar: 12884901888\n", "wchar:") == 12884901888);
    CHECK(parse_psi_full10("some avg10=99.00 avg60=1 avg300=1 total=1\nfull avg10=97.25 avg60=1 avg300=1 total=1\n") == 97.25);
    CHECK(parse_psi_full10("") == 0);
    struct meminfo i;
    CHECK(!parse_meminfo("MemTotal:  1000 kB\nMemFree:  1 kB\nMemAvailable:   300 kB\nSwapTotal: 0 kB\n", &i) && i.avail == 300);
    CHECK(parse_meminfo("MemTotal: 1000 kB\n", &i) == -1);
}

/* This happened: trainers run steadily, a big server is being loaded. */
static void test_pause_the_growing_job(void)
{
    reset();
    struct job j[] = {job(1, 12 * G, 0), job(2, 9 * G, 8 * G), job(3, 14 * G, G)};
    struct decision d = at(21 * G, 0, true, j, 3, 100000);
    CHECK(d.act == ACT_NONE);
    d = at(9 * G, 0, true, j, 3, 101000);
    CHECK(d.act == ACT_PAUSE && d.job == 1);
    pause_job(&j[1], 101000);
    CHECK(at(9 * G, 0, true, j, 3, 102000).act == ACT_NONE); /* give it time */
    d = at(8 * G, 0, true, j, 3, 103000);                    /* still falling: the next one */
    CHECK(d.act == ACT_PAUSE && d.job == 2);
    pause_job(&j[2], 103000);
    d = at(6 * G, 0, true, j, 3, 104000); /* not enough: stop the one that took most, not the biggest */
    CHECK(d.act == ACT_STOP && d.job == 1 && d.need_kb == 4 * G);
    d = at(3 * G, 0, true, j, 3, 106000);
    CHECK(d.act == ACT_KILL && d.job == 1);
    j[1].stopping = true;
    CHECK(at(6 * G, 0, true, j, 3, 108000).act != ACT_STOP); /* one at a time */
}

/* one job loaded 10 GB some seconds ago and is done, another is still loading */
static void test_who_is_growing_now(void)
{
    reset();
    struct job j[] = {job(1, 40 * G, 0), job(2, 10 * G, 10 * G), job(3, 3 * G, 3 * G)};
    j[1].rising_kb = 0;
    struct decision d = at(9 * G, 0, true, j, 3, 100000);
    CHECK(d.act == ACT_PAUSE && d.job == 2);
    j[2].rising_kb = 0, memset(&m, 0, sizeof m);
    CHECK(at(9 * G, 0, true, j, 3, 100000).act == ACT_NONE); /* nobody grows: pausing would not help */
    d = at(6 * G, 0, true, j, 3, 101000);                    /* but who took most lately has to go */
    CHECK(d.act == ACT_STOP && d.job == 1);
}

/* This happened: two jobs grew by 35 MB/s each, for six minutes. */
static void test_slow_growth(void)
{
    reset();
    struct job j[] = {job(1, 20 * G, 100 * 1024), job(2, 9 * G, 300 * 1024)};
    j[0].blame_kb = 200 * 1024, j[1].blame_kb = 8 * G;
    struct decision d = at(9 * G, 0, true, j, 2, 100000);
    CHECK(d.act == ACT_PAUSE && d.job == 1);
    pause_job(&j[1], 100000);
    CHECK(at(8 * G, 0, true, j, 2, 110000).act == ACT_NONE); /* the other one only breathes */
}

static void test_stable_job_is_not_paused(void)
{
    reset();
    struct job j[] = {job(1, 60 * G, 0)};
    CHECK(at(9 * G, 0, true, j, 1, 100000).act == ACT_NONE); /* pausing it would free nothing */
    CHECK(at(6 * G, 0, true, j, 1, 101000).act == ACT_NONE); /* nor is there a need to stop it */
    CHECK(at(5 * G, 0, true, j, 1, 102000).act == ACT_STOP); /* unless memory goes on falling */
    reset();
    struct meminfo mem = {.total = 125 * G, .avail = 5 * G, .swap_free = 3 * G}; /* there is room left */
    CHECK(decide(&c, &m, &mem, 0, true, j, 1, 101000).act == ACT_NONE && !m.nobody);
    mem.swap_free = 0, m.room_before = 6 * G;
    CHECK(decide(&c, &m, &mem, 0, true, j, 1, 102000).again); /* look twice */
    struct job k[] = {j[0], job(2, 5 * G, 5 * G)};             /* there is the one that did it */
    struct decision d = decide(&c, &m, &mem, 0, true, k, 2, 102010);
    CHECK(d.act == ACT_STOP && d.job == 1);
    struct job tiny[] = {job(1, 100 * 1024, 0)};
    CHECK(at(G, 99, true, tiny, 1, 200000).act == ACT_NONE);
}

static struct table t;
static struct job jobs[MAX_JOBS];
static int out[MAX_PROCS];
static void clear_table(void) { memset(&t, 0, sizeof t); }
static struct proc *add(int pid, int pgid, long mem, long before)
{
    struct proc *p = &t.p[t.n++];
    *p = (struct proc){.pid = pid, .pgid = pgid, .pidfd = -1, .now.mem_kb = mem};
    p->recent[0].mem_kb = p->recent[1].mem_kb = p->mark[0].mem_kb = p->mark[1].mem_kb = before;
    return p;
}
static void settle(struct proc *p) { p->recent[0] = p->recent[1] = p->mark[0] = p->mark[1] = p->now, p->blame_kb = 0; }
static int pick(enum act act, int job_index, long need)
{
    const struct decision d = {.act = act, .job = job_index, .need_kb = need};
    return pick_members(&t, &d, out, MAX_PROCS);
}

/* This happened: somebody else used up the memory. */
static void test_other_users_shortage(void)
{
    reset();
    clear_table();
    add(1, 1, 6 * G, 6 * G);
    t.now.anon_kb = 86 * G, t.mark[0].anon_kb = t.mark[1].anon_kb = 26 * G;
    CHECK(!is_ours(&c, &t));
    t.p[0].mark[1].mem_kb = 3 * G; /* we grew too, but they grew 20 times as much */
    CHECK(!is_ours(&c, &t));
    t.mark[1].anon_kb = 81 * G; /* now we grew more than they did */
    CHECK(is_ours(&c, &t));
    t.p[0].mark[1].mem_kb = 6 * G;
    t.now.files_kb = t.now.shmem_kb = 90 * G; /* our files in /dev/shm use it up */
    CHECK(is_ours(&c, &t));
    t.now.files_kb = 0;                       /* theirs do */
    CHECK(!is_ours(&c, &t));

    struct job j[] = {job(1, 6 * G, 0)};
    CHECK(at(2 * G, 98, false, j, 1, 100000).act == ACT_NONE);
    CHECK(at(2 * G, 98, true, j, 1, 101000).act == ACT_KILL);
}

/* This happened: plenty of memory is available, yet everything waits for it. */
static void test_stall(void)
{
    reset();
    struct job j[] = {job(1, 13 * G, 0), job(2, G, 0), job(3, 20 * G, 0)};
    j[1].kernel_ms = 9000, j[0].kernel_ms = 3000;
    CHECK(at(40 * G, 17, true, j, 3, 100000).act == ACT_NONE); /* busy, not stalled */
    struct decision d = at(40 * G, 90, true, j, 3, 101000);
    CHECK(d.act == ACT_PAUSE && d.job == 1 && d.by_kernel);
    pause_job(&j[1], 101000);
    CHECK(at(40 * G, 90, true, j, 3, 107000).act == ACT_NONE); /* the average needs time to fall */
    d = at(40 * G, 90, true, j, 3, 112000);
    CHECK(d.act == ACT_PAUSE && d.job == 0);
    pause_job(&j[0], 112000);
    for (ms_t now = 113000; now < 400000; now += 250) /* somebody else causes it: we lose nothing */
        CHECK(at(40 * G, 90, true, j, 3, now).act == ACT_NONE);
    j[1].stuck = true; /* unless one of ours is caught in the kernel, where it cannot be paused */
    d = at(40 * G, 90, true, j, 3, 400000);
    CHECK(d.act == ACT_STOP && d.job == 1);
    j[1].stuck = false;
    d = at(40 * G, 90, true, j, 3, 101000 + c.pause_max_ms);
    CHECK(d.act == ACT_RESUME && d.job == 1 && d.immune); /* and do not wait for ever */

    reset(); /* memory is short as well: after 30 s a job has to go */
    struct job k[] = {job(1, 13 * G, 0), job(2, 20 * G, 0)};
    k[0].kernel_ms = 9000;
    CHECK(at(9 * G, 90, true, k, 2, 100000).act == ACT_PAUSE);
    pause_job(&k[0], 100000);
    CHECK(at(9 * G, 90, true, k, 2, 129000).act == ACT_NONE);
    d = at(9 * G, 90, true, k, 2, 131000);
    CHECK(d.act == ACT_STOP && d.job == 0 && d.need_kb == 5 * G);
}

static void test_resume(void)
{
    reset();
    struct job j[] = {job(1, 9 * G, 0), job(2, 5 * G, 0), job(3, 4 * G, 0)};
    pause_job(&j[0], 50000), pause_job(&j[1], 40000);
    m.last_pause = 50000;
    CHECK(at(12 * G, 0, true, j, 3, 100000).act == ACT_NONE); /* between pause and resume */
    CHECK(at(20 * G, 0, true, j, 3, 101000).act == ACT_NONE); /* calm must last 5 s */
    struct decision d = at(20 * G, 0, true, j, 3, 106500);
    CHECK(d.act == ACT_RESUME && d.job == 1 && !d.immune);    /* the oldest first */
    resume_job(&j[1], 0);
    CHECK(at(20 * G, 0, true, j, 3, 108000).act == ACT_NONE); /* then wait and see */
    CHECK(at(20 * G, 0, true, j, 3, 122000).act == ACT_RESUME);
}

/* a job that stalls the machine each time it goes on has to wait longer and longer */
static void test_relapse(void)
{
    reset();
    struct job j[] = {job(1, 20 * G, 0), job(2, 9 * G, 0)};
    ms_t now = 100000, waited = 0;
    for (int i = 0; i < 8; i++) {
        j[1].kernel_ms = 20000;
        CHECK(at(50 * G, 90, true, j, 2, now += 10000).act == ACT_PAUSE);
        pause_job(&j[1], now);
        ms_t since = now;
        while (at(50 * G, 0, true, j, 2, now += 250).act == ACT_NONE) if (now - since > 3000000) break;
        CHECK(now - since > waited - 1000 && now - since < c.pause_max_ms + 1000);
        waited = now - since;
        resume_job(&j[1], 0);
    }
    CHECK(waited > 500000);
    now += 700000; /* no trouble for ten minutes: all is forgiven */
    j[1].kernel_ms = 20000;
    CHECK(at(50 * G, 90, true, j, 2, now).act == ACT_PAUSE && m.relapses == 0);
}

static void test_no_endless_pause(void)
{
    reset();
    struct job j[] = {job(1, 9 * G, 0), job(2, 5 * G, 0)};
    pause_job(&j[0], 10000);
    CHECK(at(5 * G, 0, false, j, 2, 1000000).act == ACT_NONE); /* others use the memory up */
    struct decision d = at(5 * G, 0, false, j, 2, 1811000);
    CHECK(d.act == ACT_RESUME && d.immune);                    /* but we do not wait for them for ever */
}

static void test_no_deadlock(void)
{
    reset();
    struct job j[] = {{.nprocs = 40, .mem_kb = 2 * G, .running_kb = 2 * G}, job(1, 9 * G, 0), job(2, 5 * G, 0)};
    pause_job(&j[1], 90000), pause_job(&j[2], 95000);
    m.last_pause = 95000;
    CHECK(at(9 * G, 0, true, j, 3, 100000).act == ACT_NONE);
    struct decision d = at(9 * G, 0, true, j, 3, 106000); /* all are paused: nobody could free memory */
    CHECK(d.act == ACT_RESUME && d.job == 1 && d.immune);
    resume_job(&j[1], 2 * G), j[1].immune = true;
    CHECK(at(8 * G, 0, true, j, 3, 112000).act == ACT_NONE); /* it may go on */
    d = at(6 * G, 0, true, j, 3, 113000);                    /* but if it takes too much, it has to go */
    CHECK(d.act == ACT_STOP && d.job == 1);
    reset();
    struct job k[] = {job(1, 9 * G, 0), job(2, 5 * G, 0)};
    pause_job(&k[0], 10000);
    CHECK(at(9 * G, 0, true, k, 2, 1000000).act == ACT_NONE);
    d = at(9 * G, 0, true, k, 2, 1811000); /* 30 minutes */
    CHECK(d.act == ACT_RESUME && d.immune);
}

/* A paused job lets others load first, but not for ever. */
static void test_waiting_for_others(void)
{
    reset();
    struct job j[] = {job(1, 9 * G, 4 * G), job(2, 8 * G, 4 * G)};
    pause_job(&j[0], 100000);
    ms_t resumed = 0;
    for (ms_t now = 101000; !resumed && now < 100000 + 3 * c.pause_max_ms; now += 1000)
        if (at(60 * G, 0, true, j, 2, now).act == ACT_RESUME) resumed = now;
    CHECK(resumed == 100000 + 2 * c.pause_max_ms);
    reset();
    j[1].growth_kb = j[1].rising_kb = 300 * 1024; /* this is not loading */
    CHECK(at(60 * G, 0, true, j, 2, 101000).act == ACT_NONE);
    CHECK(at(60 * G, 0, true, j, 2, 107000).act == ACT_RESUME);
}

/* When nobody is to blame, a job is stopped only if memory goes on falling, and not one after another. */
static void test_innocent_jobs(void)
{
    reset();
    struct job j[] = {job(1, 9 * G, 0), job(2, 8 * G, 0), job(3, 7 * G, 0)};
    for (ms_t now = 100000; now < 200000; now += 250) CHECK(at(6 * G, 0, true, j, 3, now).act == ACT_NONE);
    CHECK(at(5 * G, 0, true, j, 3, 200000).act == ACT_STOP);
    for (ms_t now = 201000; now < 300000; now += 250) CHECK(at(5 * G, 0, true, j + 1, 2, now).act == ACT_NONE);
    CHECK(at(4 * G, 0, true, j + 1, 2, 300000).act == ACT_STOP);
    CHECK(at(3 * G, 0, true, j + 2, 1, 302000).act == ACT_KILL);  /* hardly anything is left */
    reset();
    CHECK(at(9 * G, 90, true, j, 3, 100000).act == ACT_NONE);
    CHECK(at(9 * G, 90, true, j, 3, 131000).act == ACT_STOP);     /* the machine stands still */
    for (ms_t now = 132000; now < 200000; now += 250) CHECK(at(9 * G, 90, true, j + 1, 2, now).act == ACT_NONE);
}

/* This happened: 26 workers of 0.6 GB in one group weigh more than any single process. */
static void test_jobs_and_members(void)
{
    reset();
    clear_table();
    add(10, 10, 4 * G, 4 * G);
    add(20, 20, 3 * 1024, 0); /* xargs */
    for (int i = 0; i < 26; i++) add(100 + i, 20, 6 * G / 10, 0);
    add(30, 30, 9 * G, 9 * G)->protect = true;
    int n = build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(n == 3 && jobs[0].nprocs == 0 && jobs[2].pgid == 20 && jobs[2].nprocs == 27);
    CHECK(jobs[2].mem_kb > 15 * G && jobs[2].growth_kb > 15 * G && t.p[1].job == 2 && t.p[t.n - 1].job == -1);
    struct decision d = at(6 * G, 0, true, jobs, n, 100000);
    CHECK(d.act == ACT_STOP && d.job == 2);
    int k = pick_members(&t, &d, out, MAX_PROCS);
    CHECK(k == 7);                                             /* 7 x 0.6 GB are enough */
    for (int i = 0; i < k; i++) CHECK(t.p[out[i]].pid >= 100); /* xargs stays */
    CHECK(pick(ACT_STOP, 2, LONG_MAX) == 26 && pick(ACT_PAUSE, 2, LONG_MAX) == 26);

    /* one script started old trainers and a render server that is loading: only the server is guilty */
    clear_table();
    for (int i = 0; i < 4; i++) add(1 + i, 1, 10 * G, 10 * G - i * 1024);
    struct proc *server = add(9, 1, 8 * G, 0), *second = add(8, 1, 5 * G, 3 * G);
    n = build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(n == 2 && jobs[1].growth_kb > 10 * G - 1 && jobs[1].growth_kb < 10 * G + 7 * 1024);
    CHECK(pick(ACT_PAUSE, 1, LONG_MAX) == 2 && t.p[out[0]].pid == 9 && t.p[out[1]].pid == 8);
    CHECK(pick(ACT_STOP, 1, 4 * G) == 1 && t.p[out[0]].pid == 9);
    int two[2]; /* a short output array keeps the most guilty ones */
    const struct decision all = {.act = ACT_STOP, .job = 1, .need_kb = LONG_MAX};
    CHECK(pick_members(&t, &all, two, 2) == 2 && t.p[two[0]].pid == 9 && t.p[two[1]].pid == 8);

    /* once it is paused, the rest of the group still counts as running and can be paused as well */
    server->paused = true, server->paused_at = 500;
    build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(jobs[1].npaused == 1 && jobs[1].growth_kb < 3 * G && jobs[1].running_kb == 45 * G);
    CHECK(jobs[1].paused_at == 500 && jobs[1].paused_kb == 8 * G);
    CHECK(pick(ACT_PAUSE, 1, LONG_MAX) == 1 && t.p[out[0]].pid == 8);
    CHECK(pick(ACT_RESUME, 1, LONG_MAX) == 1 && t.p[out[0]].pid == 9);
    CHECK(pick(ACT_STOP, 1, 4 * G) == 1 && t.p[out[0]].pid == 9); /* it took most */
    CHECK(pick(ACT_STOP, 1, LONG_MAX) == 2);                      /* but never those that run steadily */
    server->paused = false, settle(server), settle(second);
    second->now.mem_kb += 1024;
    CHECK(pick(ACT_STOP, 1, 4 * G) == 1 && t.p[out[0]].pid <= 4); /* nobody took any: the biggest */

    /* what its owner has stopped is not growing, whatever it did before */
    settle(second);
    server->mark[1].mem_kb = server->recent[1].mem_kb = 0;
    CHECK(pick(ACT_PAUSE, 1, LONG_MAX) == 1 && t.p[out[0]].pid == 9);
    server->state = 'T';
    build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(jobs[1].growth_kb < 7 * 1024 && jobs[1].rising_kb < 7 * 1024);
    CHECK(pick(ACT_PAUSE, 1, LONG_MAX) == 0 || t.p[out[0]].pid != 9);

    /* pausing for kernel time takes those who use it */
    t.p[0].now.kernel_ms = 9000, t.p[1].now.kernel_ms = 100;
    const struct decision kernel = {.act = ACT_PAUSE, .job = 1, .need_kb = LONG_MAX, .by_kernel = true};
    CHECK(pick_members(&t, &kernel, out, MAX_PROCS) == 1 && t.p[out[0]].pid == 1);

    /* a small helper that was paused is not worth a stop: the job as a whole runs steadily */
    clear_table();
    add(1, 1, 20 * G, 20 * G), add(2, 1, 2048, 2048)->paused = true;
    add(3, 3, 5 * G, 0)->paused = true;
    n = build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    d = at(6 * G, 0, true, jobs, n, 200000);
    CHECK(d.act == ACT_STOP && jobs[d.job].pgid == 3);
}

/* the same workers, but started one by one from a shell, so that each is a group of its own */
static void test_small_jobs_together(void)
{
    reset();
    clear_table();
    add(1, 1, 20 * G, 20 * G);
    for (int i = 0; i < 5; i++) add(10 + i, 10 + i, 100 * 1024, 100 * 1024);
    for (int i = 0; i < 26; i++) add(100 + i, 100 + i, 6 * G / 10, 0);
    int n = build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(n == 2 && jobs[0].nprocs == 31 && jobs[0].growth_kb > 15 * G && jobs[1].pgid == 1);
    struct decision d = at(9 * G, 0, true, jobs, n, 100000);
    CHECK(d.act == ACT_PAUSE && d.job == 0);
    int k = pick_members(&t, &d, out, MAX_PROCS);
    CHECK(k == 26);                                            /* not those that do nothing */
    for (int i = 0; i < k; i++) {
        struct proc *p = &t.p[out[i]];
        CHECK(p->pid >= 100);
        p->paused = true, p->paused_at = 1000;
    }
    n = build_jobs(&t, &c, 2000, jobs, MAX_JOBS);
    d = at(6 * G, 0, true, jobs, n, 101000);
    CHECK(d.act == ACT_STOP && d.job == 0 && pick_members(&t, &d, out, MAX_PROCS) == 7);
    CHECK(pick(ACT_RESUME, 0, LONG_MAX) == 26);
}

/* A file copied to /dev/shm uses memory that belongs to no process. */
static void test_shared_memory(void)
{
    reset();
    clear_table();
    add(1, 1, 20 * G, 20 * G);                             /* a trainer that must not pay for it */
    add(2, 2, 2 * 1024, 2 * 1024)->now.written_kb = 9 * G; /* cp file /dev/shm */
    int n = build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(n == 2 && !jobs[0].growth_kb);                   /* /dev/shm did not grow: writing is no offence */
    t.now.files_kb = t.now.shmem_kb = 8 * G;
    n = build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(n == 3 && jobs[1].growth_kb == 0 && jobs[2].growth_kb == 8 * G);
    struct decision d = at(9 * G, 0, true, jobs, n, 100000);
    CHECK(d.act == ACT_PAUSE && d.job == 2 && pick_members(&t, &d, out, MAX_PROCS) == 1);
    memset(&m, 0, sizeof m);
    d = at(6 * G, 0, true, jobs, n, 100000); /* too late to pause: stop it, although it holds nothing itself */
    CHECK(d.act == ACT_STOP && d.job == 2);

    clear_table(); /* the same through a mapping, as numpy.memmap or a data loader does it */
    add(1, 1, 20 * G, 20 * G);
    add(2, 1, G, G)->now.shm_kb = 5 * G;
    build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(jobs[1].growth_kb == 0); /* it only reads what was there already */
    t.now.shmem_kb = 4 * G;
    build_jobs(&t, &c, 1000, jobs, MAX_JOBS);
    CHECK(jobs[1].growth_kb == 4 * G && pick(ACT_PAUSE, 1, LONG_MAX) == 1 && t.p[out[0]].pid == 2);
}

/* What a job took long ago counts less and less, and what it gave back not at all. */
static void test_blame(void)
{
    reset();
    clear_table();
    add(1, 1, 20 * G, 20 * G), add(2, 2, 0, 0), add(3, 3, 5 * G, 5 * G);
    t.primed = true;
    for (int s = 2; s <= 4000; s += 2) {
        t.p[1].now.mem_kb = s <= 60 ? s * G / 2 : 30 * G - (s > 100 ? 26 * G : 0); /* loads 30 GB, keeps 4 */
        t.p[0].now.mem_kb = (s % 300 < 10 ? 25 : 20) * G;                          /* writes checkpoints */
        t.p[2].now.mem_kb = 5 * G + s * 5120;                                      /* leaks 5 MB per second */
        keep_history(&t, s * 1000);
        if (s == 60) CHECK(t.p[1].blame_kb > 28 * G && t.p[1].blame_kb < 30 * G);
        if (s == 120) CHECK(t.p[1].blame_kb > G && t.p[1].blame_kb < 4 * G);
        if (s % 300 == 200) CHECK(labs(t.p[0].blame_kb) < G / 4);
        if (s % 300 == 8) CHECK(t.p[0].blame_kb > 4 * G);
    }
    CHECK(t.p[1].blame_kb < G / 4 && t.p[2].blame_kb > 4 * G && t.p[2].blame_kb < 6 * G);
    t.p[2].paused = true; /* while it is paused, it is not forgotten */
    long was = t.p[2].blame_kb;
    for (int s = 4002; s < 8000; s += 2) keep_history(&t, s * 1000);
    CHECK(t.p[2].blame_kb == was);
}

static void *sleeper(void *arg) { (void)arg; sleep(60); return NULL; }

static const struct proc *find(pid_t pid)
{
    for (int i = 0; i < t.n; i++) if (t.p[i].pid == pid) return &t.p[i];
    return NULL;
}

/* Reads the real /proc: workers that a trainer forks share its memory and have not taken any. */
static void test_real_processes(void)
{
    reset();
    clear_table();
    struct meminfo mem = {.total = 125 * G, .avail = 100 * G};
    long size = 40 << 20;
    char *data = malloc((size_t)size);
    memset(data, 1, (size_t)size);
    scan(&t, &c, &mem, 1000);
    int gate[2];
    CHECK(!pipe(gate));
    pid_t kid = fork();
    if (!kid) {
        char go;
        close(gate[1]);
        if (read(gate[0], &go, 1) == 1) { char *own = malloc(8 << 20); memset(own, 2, 8 << 20); }
        if (read(gate[0], &go, 1) == 1) { /* its first thread ends, another one goes on */
            pthread_t other;
            pthread_create(&other, NULL, sleeper, NULL);
            pthread_exit(NULL);
        }
        _exit(0);
    }
    scan(&t, &c, &mem, 2000);
    const struct proc *me = find(getpid()), *worker = find(kid);
    CHECK(me && me->now.mem_kb >= size / 1024 && worker && worker->ppid == getpid());
    CHECK(worker && worker->now.mem_kb < 4 * 1024 && worker->inherited_kb >= size / 1024);
    CHECK(write(gate[1], "x", 1) == 1);
    usleep(300000);
    scan(&t, &c, &mem, 3000);
    worker = find(kid);
    CHECK(worker && worker->now.mem_kb >= 8 * 1024 && worker->now.mem_kb < 16 * 1024); /* its own memory counts */
    CHECK(write(gate[1], "x", 1) == 1);
    usleep(300000);
    scan(&t, &c, &mem, 4000);
    worker = find(kid);
    CHECK(worker && worker->state == 'Z' && worker->now.mem_kb >= 8 * 1024); /* not gone yet */
    kill(kid, SIGKILL);
    usleep(100000);
    scan(&t, &c, &mem, 5000);
    CHECK(!find(kid) && find(getpid()));
    waitpid(kid, NULL, 0);
    free(data);
}

int main(void)
{
    test_config();
    test_parsing();
    test_pause_the_growing_job();
    test_who_is_growing_now();
    test_slow_growth();
    test_stable_job_is_not_paused();
    test_other_users_shortage();
    test_stall();
    test_resume();
    test_relapse();
    test_no_endless_pause();
    test_no_deadlock();
    test_innocent_jobs();
    test_waiting_for_others();
    test_jobs_and_members();
    test_small_jobs_together();
    test_shared_memory();
    test_blame();
    test_real_processes();
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
