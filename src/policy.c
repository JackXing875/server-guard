/* What to do, given the numbers. No system calls here, so all of it can be tested. */
#include "guard.h"

#include <limits.h>

static long least(long a, long b) { return a < b ? a : b; }
static long most(long a, long b) { return a > b ? a : b; }
static long rise(long now, long before) { return now > before ? now - before : 0; }

/* Files in /dev/shm belong to no process: while they grow, whoever maps more of them or writes to them
 * is taken for the cause. */
static long shared(const struct table *t, const struct proc *p, const struct usage *was, const struct totals *all)
{
    long mapped = least(rise(p->now.shm_kb, was->shm_kb), rise(t->now.shmem_kb, all->shmem_kb));
    long written = least(rise(p->now.written_kb, was->written_kb), rise(t->now.files_kb, all->files_kb));
    return most(mapped, written);
}

/* Memory it took in the last 10-20 s, and in the last 2-4 s */
static long growth(const struct table *t, const struct proc *p)
{
    return rise(p->now.mem_kb, p->mark[1].mem_kb) + shared(t, p, &p->mark[1], &t->mark[1]);
}
static long rising(const struct table *t, const struct proc *p)
{
    return rise(p->now.mem_kb, p->recent[1].mem_kb) + shared(t, p, &p->recent[1], &t->recent[1]);
}

long net_change(const struct table *t, const struct proc *p)
{
    return p->now.mem_kb - p->recent[0].mem_kb + shared(t, p, &p->recent[0], &t->recent[0]);
}
static long blame(const struct table *t, const struct proc *p) { return p->blame_kb + net_change(t, p); }
static long kernel_ms(const struct proc *p) { return rise(p->now.kernel_ms, p->mark[1].kernel_ms); }

static void join(const struct table *t, struct job *a, const struct job *b)
{
    if (!a->nprocs || t->p[b->biggest].now.mem_kb > t->p[a->biggest].now.mem_kb) a->biggest = b->biggest;
    if (b->npaused && (!a->npaused || b->paused_at < a->paused_at)) a->paused_at = b->paused_at;
    a->nprocs += b->nprocs, a->npaused += b->npaused;
    a->mem_kb += b->mem_kb, a->paused_kb += b->paused_kb, a->running_kb += b->running_kb;
    a->growth_kb += b->growth_kb, a->rising_kb += b->rising_kb, a->blame_kb += b->blame_kb;
    a->kernel_ms += b->kernel_ms;
    a->stuck |= b->stuck, a->immune |= b->immune, a->stopping |= b->stopping;
}

int build_jobs(struct table *t, const struct config *c, ms_t now, struct job *j, int max)
{
    static int moved[MAX_JOBS];
    int n = 1, kept = 1;
    j[0] = (struct job){0};
    for (int i = 0; i < t->n; i++) {
        struct proc *p = &t->p[i];
        p->job = -1;
        if (p->protect) continue;
        int k = 1;
        while (k < n && j[k].pgid != p->pgid) k++;
        if (k == n) {
            if (n == max || n == MAX_JOBS) continue;
            j[n++] = (struct job){.pgid = p->pgid};
        }
        p->job = k;
        struct job one = {.nprocs = 1, .biggest = i, .mem_kb = p->now.mem_kb, .blame_kb = blame(t, p),
                          .immune = p->immune_until > now, .stopping = p->stop_at > 0};
        if (p->paused) {
            one.npaused = 1, one.paused_at = p->paused_at, one.paused_kb = p->now.mem_kb;
            one.stuck = now - p->paused_at >= 10000 && p->now.kernel_ms - p->recent[1].kernel_ms >= 500;
        } else if (!is_stopped(p)) { /* what its owner stopped does not run either */
            one.running_kb = p->now.mem_kb, one.kernel_ms = kernel_ms(p);
            one.growth_kb = growth(t, p), one.rising_kb = rising(t, p);
        }
        join(t, &j[k], &one);
    }
    /* Those that are too small to matter count together: fifty of them can fill the memory as well. */
    for (int k = 1; k < n; k++)
        if (j[k].mem_kb < c->min_job_kb && j[k].growth_kb < c->min_job_kb) moved[k] = 0, join(t, &j[0], &j[k]);
        else moved[k] = kept, j[kept++] = j[k];
    for (int i = 0; i < t->n; i++) if (t->p[i].job > 0) t->p[i].job = moved[t->p[i].job];
    return kept;
}

bool is_ours(const struct config *c, const struct table *t)
{
    long mine = 0, before = 0, grown = 0;
    for (int i = 0; i < t->n; i++) {
        mine += t->p[i].now.mem_kb;
        before += t->p[i].mark[1].mem_kb;
        grown += growth(t, &t->p[i]);
    }
    /* what is not ours belongs to others */
    long others = rise(t->now.anon_kb, mine) + rise(t->now.shmem_kb, t->now.files_kb);
    long others_before = rise(t->mark[1].anon_kb, before) + rise(t->mark[1].shmem_kb, t->mark[1].files_kb);
    return mine + t->now.files_kb >= others || (grown >= c->min_job_kb && grown >= others - others_before);
}

/* Reasons to choose a job */
enum reason {
    RISING,   /* it is taking memory at the moment */
    KERNEL,   /* it keeps the kernel busy */
    STUCK,    /* it does so even though it is paused: it does not get out of the kernel to stop */
    BLAMED,   /* it took most of the memory lately, or was paused for that */
    BIGGEST,  /* none at all */
};

static int best_by(enum reason why, const struct job *j, int n, const struct config *c, bool to_pause)
{
    int best = -1;
    long top = 0, some = c->min_job_kb;
    for (int i = 0; i < n; i++) {
        const struct job *k = &j[i];
        bool fits = false;
        long v = 0;
        switch (why) {
        case RISING: /* fast, or slowly for a long time; but not one that has finished loading */
            v = k->rising_kb;
            fits = (k->growth_kb >= some || (k->growth_kb >= some / 8 && k->blame_kb >= some)) && v >= k->growth_kb / 16;
            break;
        case KERNEL:  v = k->kernel_ms, fits = v >= 2000; break;
        case STUCK:   v = k->mem_kb, fits = k->stuck; break;
        case BLAMED:  v = k->blame_kb, fits = v >= some || k->paused_kb >= some; break;
        case BIGGEST: v = k->mem_kb, fits = v >= some; break;
        }
        if (!fits || k->stopping || (to_pause && k->immune)) continue;
        if (best < 0 || v > top || (v == top && k->mem_kb > j[best].mem_kb)) top = v, best = i;
    }
    return best;
}

struct decision decide(const struct config *c, struct memo *m, const struct meminfo *mem, double psi,
                       bool ours, const struct job *j, int n, ms_t now)
{
    long avail_kb = mem->avail, room_kb = mem->avail + mem->swap_free;
    bool low = avail_kb <= c->pause_kb;
    bool shortage = room_kb <= c->stop_kb; /* nothing has to die while there is free swap */
    bool stalled = psi >= c->stall_pct;
    bool calm = avail_kb >= c->resume_kb && psi < c->stall_pct / 3;
    bool second_look = m->nobody, stopping = false;
    m->nobody = false;
    if (!stalled) m->stalled_since = 0;
    else if (!m->stalled_since) m->stalled_since = now;
    if (!calm) m->calm_since = 0;
    else if (!m->calm_since) m->calm_since = now, m->room_before = 0;

    int oldest = -1, running = 0, i = -1;
    bool loading = false;
    ms_t newest = 0;
    for (int k = 0; k < n; k++) {
        stopping |= j[k].stopping;
        loading |= j[k].growth_kb >= c->min_job_kb && j[k].rising_kb >= j[k].growth_kb / 16;
        running += j[k].pgid && j[k].running_kb >= c->min_job_kb;
        if (!j[k].npaused || j[k].stopping) continue;
        if (oldest < 0 || j[k].paused_at < j[oldest].paused_at) oldest = k;
        if (j[k].paused_at > newest) newest = j[k].paused_at;
    }

    /* Stop one job at a time. The pressure is an average and needs 10 s to show what that changed. */
    bool long_stall = stalled && now - m->stalled_since >= c->stall_ms;
    if (shortage && !m->room_before) m->room_before = room_kb;
    if ((shortage || long_stall) && ours && !stopping && now - m->last_stop >= (shortage ? 1000 : 10000)) {
        if (long_stall) i = best_by(STUCK, j, n, c, false);
        /* With enough memory left, a stall is no reason to stop anything else: a job that is really
         * paused does not cause it. */
        if (i < 0 && (shortage || low)) i = best_by(BLAMED, j, n, c, false);
        if (i < 0 && low && stalled) i = best_by(KERNEL, j, n, c, false);
        /* Nobody to blame: then the biggest, but only if memory goes on falling or hardly any is left,
         * and only one in a stall. */
        bool worse = room_kb < m->room_before - c->pause_kb / 16 || room_kb <= c->kill_kb ||
                     (long_stall && m->last_stop < m->stalled_since);
        if (i < 0 && worse && (shortage || low)) {
            i = best_by(BIGGEST, j, n, c, false);
            if (i >= 0 && !second_look) { /* one that has just begun to grow is not in the numbers yet */
                m->nobody = true;
                return (struct decision){.act = ACT_NONE, .job = -1, .again = true};
            }
        }
        if (i >= 0) {
            m->last_stop = now, m->room_before = most(room_kb, 1);
            return (struct decision){.act = room_kb <= c->kill_kb ? ACT_KILL : ACT_STOP, .job = i,
                                     .need_kb = most(c->pause_kb - avail_kb, shortage ? 0 : c->pause_kb / 2),
                                     .why = shortage ? "memory is nearly used up" : "the machine is stalled on memory"};
        }
    }

    /* Pause one job at a time, the next only if memory keeps falling or nothing improved. If nobody grows
     * but everything waits for memory, take the one that spends most time in the kernel. */
    i = low ? best_by(RISING, j, n, c, true) : -1;
    bool by_kernel = i < 0 && stalled;
    if (by_kernel) i = best_by(KERNEL, j, n, c, true);
    bool falling = low && !by_kernel && avail_kb < m->avail_at_pause - c->pause_kb / 16;
    if (i >= 0 && (falling || now - m->last_pause >= (by_kernel ? 10000 : 5000))) {
        if (m->last_resume && now - m->last_resume < 60000) m->relapses++;
        else if (now - m->last_pause > 600000) m->relapses = 0;
        m->last_pause = now, m->avail_at_pause = avail_kb;
        return (struct decision){.act = ACT_PAUSE, .job = i, .need_kb = LONG_MAX, .by_kernel = by_kernel,
                                 .why = by_kernel ? "the machine is stalled and this job uses most kernel time"
                                                  : "memory is short and this job is growing"};
    }

    /* Resume one at a time, and not while another job is still loading, unless that never ends. */
    if (oldest >= 0 && now - j[oldest].paused_at >= 2 * c->pause_max_ms) loading = false;
    if (oldest >= 0 && !stopping && !loading && now - m->last_resume >= 15000 && now - m->last_stop >= 15000) {
        struct decision d = {.act = ACT_RESUME, .job = oldest, .need_kb = LONG_MAX};
        ms_t patience = 5000LL << least(m->relapses, 10); /* longer each time if the trouble comes back */
        if (patience > c->pause_max_ms) patience = c->pause_max_ms;
        /* Nobody is left who could free memory, or it has waited long enough: let it go on, and do not
         * pause it again soon. */
        bool alone = !running && !shortage && !stalled && avail_kb < c->resume_kb && now - newest >= 10000;
        bool overdue = now - j[oldest].paused_at >= c->pause_max_ms;
        if (calm && now - m->calm_since >= patience) d.why = "memory is available again";
        else if (alone) d.immune = true, d.why = "no other job is left that could free memory";
        else if (overdue) d.immune = true, d.why = "it was paused for the longest time allowed";
        if (d.why) { m->last_resume = now; return d; }
    }
    return (struct decision){.act = ACT_NONE, .job = -1};
}

#define GUILTY (1LL << 40)

/* The order in which the processes of a job are signalled; 0: not at all. */
static long long rank(const struct table *t, const struct proc *p, const struct decision *d)
{
    long b = blame(t, p), mem = p->now.mem_kb;
    if (d->act == ACT_RESUME) return p->paused;
    if (d->act == ACT_PAUSE) return p->paused || is_stopped(p) ? 0 : d->by_kernel ? kernel_ms(p) : rising(t, p);
    return p->paused || b > mem / 4 ? GUILTY + most(b, 0) : mem;
}

int pick_members(const struct table *t, const struct decision *d, int *out, int max)
{
    bool stop = d->act == ACT_STOP || d->act == ACT_KILL;
    long long top = 0;
    long top_weight = 0;
    int n = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < t->n; i++) {
            const struct proc *p = &t->p[i];
            if (p->job != d->job || p->protect || p->stop_at) continue;
            long long r = rank(t, p, d);
            long weight = p->now.mem_kb + growth(t, p);
            if (pass == 0) {
                if (r >= GUILTY && top < GUILTY) top_weight = 0;
                if (r >= GUILTY || top < GUILTY) top_weight = most(top_weight, weight);
                if (r > top) top = r;
                continue;
            }
            /* Pause only those who cause it. When stopping, do not go on from the guilty ones to
             * those that run steadily: one script may have started several experiments. And leave
             * small helpers alone: often one of them is the launcher that has to handle the failure. */
            if (stop ? r / GUILTY != top / GUILTY || weight < top_weight / 20 : !r || r < top / 4) continue;
            int k = n < max ? n++ : max;
            for (; k > 0 && rank(t, &t->p[out[k - 1]], d) < r; k--)
                if (k < max) out[k] = out[k - 1];
            if (k < max) out[k] = i;
        }
    long freed = 0;
    int keep = 0;
    while (keep < n && (!keep || freed < d->need_kb)) freed += t->p[out[keep++]].now.mem_kb;
    return keep;
}
