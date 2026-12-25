/* Plays whole incidents through the real decisions in a fraction of a second. Memory, processes, time
 * and signals are simulated; no real process is looked at or signalled. The machine has 125 GB, no swap. */
#define send_signal simulated_signal
#include "guard.c"
#undef send_signal

#include <math.h>

#define G (1024L * 1024)
#define STEP 0.05                   /* seconds */

struct phase { double rate, target, hold; }; /* GB/s up to the target in GB, then hold for so many seconds */
struct sim {
    int pid, pgid;
    const char *name;
    double start;                   /* when it starts */
    double mem, wrote, kernel;      /* GB, GB written to /dev/shm, seconds */
    struct phase plan[6];
    int step;
    double held, busy;              /* busy: share of a CPU spent in the kernel */
    double exit_s;                  /* how long it takes to exit after SIGTERM */
    bool writer, foreign;           /* writes to /dev/shm; belongs to somebody else */
    bool thrashes, stuck;           /* stalls the machine; even when it is paused */
    bool lives, done, stopped;
    double dies_at, got;            /* 0: not asked to; got: the most memory it had */
    int pauses, terms;
};

static struct sim sims[64];
static int nsims;
static double clock_s, rest_gb, files_gb, lowest, pressure;
static struct config conf;

int simulated_signal(const struct proc *p, int sig)
{
    for (struct sim *s = sims; s < sims + nsims; s++) {
        if (s->pid != p->pid || !s->lives) continue;
        if (sig == SIGSTOP) s->pauses++, s->stopped = !s->stuck;
        if (sig == SIGCONT) s->stopped = false;
        if (sig == SIGTERM) s->terms++, s->dies_at = clock_s + s->exit_s;
        if (sig == SIGKILL) s->terms++, s->dies_at = clock_s + 0.05;
        return 0;
    }
    errno = ESRCH;
    return -1;
}

static double available(void)
{
    double used = rest_gb + files_gb;
    for (struct sim *s = sims; s < sims + nsims; s++) if (s->lives) used += s->mem;
    return 125 - used;
}

/* one step of everybody */
static void live(void)
{
    clock_s += STEP;
    for (struct sim *s = sims; s < sims + nsims; s++) {
        if (!s->lives && !s->done && clock_s >= s->start) s->lives = true;
        if (s->lives && s->dies_at > 0 && clock_s >= s->dies_at) s->lives = false, s->done = true;
        if (!s->lives || s->stopped) continue;
        s->kernel += s->busy * STEP;
        const struct phase *p = &s->plan[s->step];
        if (s->step >= 6 || (!p->rate && !p->hold)) continue;
        double *have = s->writer ? &s->wrote : &s->mem, left = p->target - *have, more = p->rate * STEP;
        if (p->hold && (s->held += STEP) >= p->hold) s->held = 0, s->step++;
        if (p->hold) continue;
        if (more >= fabs(left)) more = left, s->step++;
        else if (left < 0) more = -more;
        if (more > available() - 0.2) continue; /* it hangs in the kernel */
        *have += more;
        if (s->writer) files_gb += more;
        if (s->mem > s->got) s->got = s->mem;
    }
    if (available() < lowest) lowest = available();
}

/* what scan() and read_reports() would see */
static void look(const struct meminfo *m, ms_t now)
{
    for (int i = 0; i < procs.n; i++) procs.p[i].seen = false;
    for (const struct sim *s = sims; s < sims + nsims; s++) {
        if (!s->lives || s->foreign) continue;
        struct proc *p = NULL;
        for (int i = 0; i < procs.n; i++) if (procs.p[i].pid == s->pid) p = &procs.p[i];
        bool fresh = !p;
        if (fresh) {
            p = &procs.p[procs.n++];
            *p = (struct proc){.pid = s->pid, .pgid = s->pgid, .pidfd = -1};
            snprintf(p->comm, sizeof p->comm, "%s", s->name);
        }
        p->now = (struct usage){.mem_kb = (long)(s->mem * G), .written_kb = (long)(s->wrote * G),
                                .kernel_ms = (long)(s->kernel * 1000)};
        if (fresh && !procs.primed) p->recent[0] = p->recent[1] = p->mark[0] = p->mark[1] = p->now;
        p->state = s->stopped ? 'T' : 'R', p->seen = true;
    }
    for (int i = procs.n - 1; i >= 0; i--)
        if (!procs.p[i].seen) memmove(&procs.p[i], &procs.p[i + 1], (size_t)(--procs.n - i) * sizeof *procs.p);
    procs.now = (struct totals){.anon_kb = m->anon, .shmem_kb = m->shmem, .files_kb = m->shmem};
    keep_history(&procs, now);
}

static struct state shared;
static struct memo memo;

/* Lets so many seconds pass. stall: pressure that comes from outside, in percent. */
static void play(double seconds, double stall)
{
    double end = clock_s + seconds, raw = 0, next_psi = 0;
    int steps = 0;
    for (live(); clock_s < end;) {
        double used = 0;
        for (struct sim *s = sims; s < sims + nsims; s++) if (s->lives) used += s->mem;
        struct meminfo m = {.total = 125 * G, .avail = (long)(available() * G), .anon = (long)(used * G),
                            .shmem = (long)(files_gb * G)};
        ms_t now = (ms_t)(clock_s * 1000);
        if (!procs.primed) look(&m, now);
        follow_up(m.avail, pressure, now);
        int n = build_jobs(&procs, &conf, now, jobs, MAX_JOBS);
        struct decision d = decide(&conf, &memo, &m, pressure, is_ours(&conf, &procs), jobs, n, now);
        perform(&d, &m, pressure, now);
        if (getenv("VERBOSE") && d.act) printf("%8.1f %s\n", clock_s - 1000, last_event + 20);
        look(&m, now);
        npending = 0;
        for (int i = d.again ? 0 : m.avail < conf.resume_kb || pressure >= 10 ? 5 : 20; i > 0; i--) {
            live();
            bool thrash = false;
            for (struct sim *s = sims; s < sims + nsims; s++) thrash |= s->thrashes && s->lives && !s->stopped;
            raw += thrash ? 95 : stall, steps++;
            if (clock_s < next_psi) continue;
            pressure = pressure * exp(-0.2) + raw / steps * (1 - exp(-0.2)), raw = steps = 0, next_psi = clock_s + 2;
        }
    }
}

static int failed, checks;
static const char *scene;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("%s: %s\n", scene, #x); } } while (0)

/* Starts a new scene in which so many GB are available once the given processes have started. */
static void begin(const char *name, double avail)
{
    scene = name, nsims = 0, files_gb = 0, rest_gb = 125 - avail;
    memset(&procs, 0, sizeof procs), memset(&shared, 0, sizeof shared), memset(&memo, 0, sizeof memo);
    clock_s = 1000, lowest = 125, pressure = 0;
    if (getenv("VERBOSE")) printf("--- %s\n", name);
}
static struct sim *add(const char *name, double mem, double start)
{
    struct sim *s = &sims[nsims];
    *s = (struct sim){.pid = 100 + nsims, .pgid = 100 + nsims, .name = name, .mem = mem, .start = clock_s + start,
                      .exit_s = 0.2};
    if (!start) rest_gb -= mem;
    nsims++;
    return s;
}
static struct sim *load(const char *name, double start, double rate, double target)
{
    struct sim *s = add(name, 0, start);
    s->plan[0] = (struct phase){rate, target, 0};
    return s;
}
/* a job that takes so much while it loads and keeps less; and one that ends after some time */
static struct sim *serve(const char *name, double start, double rate, double peak, double keeps)
{
    struct sim *s = load(name, start, rate, peak);
    s->plan[1] = (struct phase){0, 0, 10}, s->plan[2] = (struct phase){10, keeps, 0};
    return s;
}
static struct sim *train(const char *name, double start, double mem, double seconds)
{
    struct sim *s = load(name, start, 0.2, mem);
    s->plan[1] = (struct phase){0, 0, seconds}, s->plan[2] = (struct phase){20, 0.01, 0};
    return s;
}
static bool well(const struct sim *s) { return s->lives && !s->terms; }

/* ---- what really happened on a shared GPU server with 125 GB ---- */

static void real_incidents(void)
{
    begin("seven jobs of 22 GB start together", 110);
    struct sim *big[7];
    for (int i = 0; i < 7; i++) big[i] = load("big", 5 + 0.2 * i, 0.4, 22);
    play(3 * 3600, 0);
    int whole = 0, lost = 0;
    for (int i = 0; i < 7; i++) whole += big[i]->got > 21.9, lost += big[i]->terms > 0;
    CHECK(lowest > 5 && whole >= 4 && lost <= 3); /* there is room for four */

    begin("two jobs grow slowly, to 12 and 15 GB", 28);
    struct sim *a = load("job", 5, 0.031, 12.1), *b = load("job", 5, 0.038, 15), *old = add("trainer", 8, 0);
    play(1700, 0);
    CHECK(well(a) && well(b) && well(old) && !old->pauses && lowest > 9);

    begin("six trainers, then a server that needs 27 GB for a moment", 45);
    struct sim *t[6], *server;
    for (int i = 0; i < 6; i++) t[i] = train("trainer", 5, 4, 1000);
    server = serve("server", 28, 0.35, 27, 4);
    play(1700, 0);
    for (int i = 0; i < 6; i++) CHECK(t[i]->lives && !t[i]->terms && t[i]->got > 3.9);
    CHECK(well(server) && server->got > 26.9 && lowest > 9);

    begin("four servers start in the same second, next to trainers and many small programs", 75);
    struct sim *s[4];
    for (int i = 0; i < 6; i++) t[i] = train("trainer", 2, 4, 1000);
    for (int i = 0; i < 26; i++) load("worker", 20, 0.05, 0.6)->pgid = 900;
    for (int i = 0; i < 8; i++) load("tool", 10, 0.1, 1.5);
    for (int i = 0; i < 4; i++) s[i] = serve("server", 30, 0.35, 27, 4);
    play(2 * 3600, 0);
    whole = lost = 0;
    for (int i = 0; i < 4; i++) whole += s[i]->got > 26.9, lost += s[i]->terms > 0;
    for (int i = 0; i < 6; i++) CHECK(!t[i]->terms);
    CHECK(lowest > 5 && whole >= 2 && lost <= 2);
}

/* ---- what reviewers came up with ---- */

static void made_up_incidents(void)
{
    begin("a model is loaded next to an old trainer, and there is no room for both", 16);
    struct sim *old = add("trainer", 20, 0), *loader = load("loader", 5, 0.5, 30), *more;
    play(1700, 0);
    CHECK(well(old) && !old->pauses && well(loader) && loader->stopped && loader->pauses == 1 && lowest > 9);
    play(2000, 0); /* after 30 minutes it may try again, and pays for it itself */
    CHECK(well(old) && !old->pauses && loader->terms);

    begin("the same, but the trainer ends", 16);
    old = train("trainer", 0, 20, 300), old->mem = 20, rest_gb -= 20;
    loader = load("loader", 5, 0.5, 24);
    play(900, 0);
    CHECK(well(loader) && loader->got > 23.9 && loader->pauses == 1 && !old->terms);

    begin("an old trainer writes a checkpoint four minutes after a server has filled the memory", 38);
    old = add("trainer", 20, 0), load("server", 5, 0.5, 27);
    old->plan[0] = (struct phase){0, 0, 300}, old->plan[1] = (struct phase){6, 26, 0};
    play(3000, 0);
    CHECK(well(old));

    begin("an old notebook loads 40 GB next to a new trainer", 45);
    struct sim *notebook = add("notebook", 1, 0);
    notebook->plan[0] = (struct phase){0, 0, 120}, notebook->plan[1] = (struct phase){0.5, 41, 0};
    old = load("trainer", 5, 0.4, 12);
    play(3000, 0);
    CHECK(well(old) && !old->pauses);

    begin("a slow leak of 5 MB per second", 20);
    old = add("trainer", 30, 0);
    struct sim *leak = add("leak", 1, 0);
    leak->plan[0] = (struct phase){0.005, 100, 0};
    play(4 * 3600, 0);
    CHECK(well(old) && !old->pauses && leak->terms);

    begin("a job waits, and another one grows slowly for hours", 40);
    loader = load("server", 5, 0.5, 33), old = add("trainer", 1, 0), more = train("trainer", 0, 20, 300);
    more->mem = 20, rest_gb -= 20;
    more = train("tool", 0, 4, 80), more->mem = 4, rest_gb -= 4;
    old->plan[0] = (struct phase){0, 0, 110}, old->plan[1] = (struct phase){0.012, 12, 0};
    play(1000, 0);
    CHECK(well(old) && well(loader) && loader->pauses && loader->got > 32.9);

    begin("a file is copied to /dev/shm", 20);
    old = add("trainer", 20, 0);
    struct sim *cp = load("cp", 5, 1.5, 15);
    cp->writer = true, cp->mem = 0.002;
    play(4000, 0); /* what it has copied stays in memory; that must not cost anybody else his job */
    CHECK(well(old) && cp->pauses);

    begin("26 small workers, each a group of its own", 14);
    old = add("trainer", 20, 0);
    for (int i = 0; i < 26; i++) load("worker", 5, 0.05, 0.6);
    play(600, 0);
    CHECK(well(old) && !old->pauses && lowest > 6);

    begin("somebody else uses up the memory", 75);
    old = add("trainer", 10, 0), loader = load("loader", 60, 0.05, 4);
    load("other", 0.01, 0.8, 68)->foreign = true;
    play(1000, 0);
    double had = loader->mem;
    CHECK(well(old) && well(loader) && loader->stopped);
    play(1500, 0); /* the loader does not have to wait for ever */
    CHECK(well(old) && loader->got > had);

    begin("something allocates 12 GB in one second", 16);
    old = add("trainer", 20, 0), load("burst", 5.3, 12, 11);
    play(100, 0);
    CHECK(well(old) && !old->pauses);

    begin("six trainers grow slowly, and a server needs more than there is", 22);
    for (int i = 0; i < 6; i++) add("trainer", 2, 0)->plan[0] = (struct phase){0.06, 4.4, 0};
    loader = serve("server", 5, 0.5, 27, 4);
    play(3 * 3600, 0);
    for (int i = 0; i < 6; i++) CHECK(well(&sims[i]));
    CHECK(loader->terms && lowest > 5);

    begin("a trainer that breathes, two loaders", 13);
    old = add("trainer", 20, 0);
    old->plan[0] = (struct phase){0, 0, 6}, old->plan[1] = (struct phase){0.1, 22, 0};
    load("loader", 0.01, 0.5, 4), load("late", 20, 4, 6), load("busy", 0.01, 0.02, 1);
    play(3000, 0);
    CHECK(well(old));

    begin("a stopped job takes four seconds to exit", 14);
    old = add("trainer", 20, 0), loader = load("server", 5, 6, 40), more = add("trainer", 8, 0);
    loader->exit_s = 4;
    play(4000, 0);
    CHECK(well(old) && well(more));

    begin("the machine stalls although 40 GB are available, and it is not our fault", 40);
    for (int i = 0; i < 4; i++) add("trainer", 20 - 4 * i, 0)->busy = 0.3;
    play(3000, 90);
    for (int i = 0; i < 4; i++) CHECK(well(&sims[i]));

    begin("one job stalls the machine whenever it runs", 40);
    old = add("trainer", 20, 0), old->busy = 0.3;
    struct sim *hog = add("hog", 12, 0);
    hog->busy = 3, hog->thrashes = true;
    play(3600, 0);
    CHECK(well(old) && !old->pauses && well(hog) && hog->pauses > 1 && hog->pauses <= 10);

    begin("one job stalls the machine and cannot be paused", 40);
    old = add("trainer", 20, 0), old->busy = 0.3;
    hog = add("hog", 12, 0);
    hog->busy = 3, hog->thrashes = hog->stuck = true;
    play(300, 0);
    CHECK(well(old) && hog->terms && pressure < 20);
}

int main(void)
{
    st = &shared, cfg = &conf, log_fd = open("/dev/null", O_WRONLY);
    config_defaults(&conf, 125 * G);
    real_incidents();
    made_up_incidents();
    printf("simulation: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
