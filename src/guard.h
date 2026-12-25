/* server-guard: keep a shared server reachable when memory runs out. */
#ifndef GUARD_H
#define GUARD_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define VERSION   "0.1.0"
#define MAX_PROCS 4096
#define MAX_JOBS  2048
#define GB(kb)    ((kb) / 1048576.0)

typedef long long ms_t;

/* ---- config.c ---------------------------------------------------------- */

struct config {
    long pause_kb, resume_kb, stop_kb, kill_kb; /* limits on MemAvailable */
    long min_job_kb;      /* jobs that hold and grow less than this count together as one */
    double stall_pct;     /* memory pressure ("full avg10") that counts as a stall */
    ms_t stall_ms;        /* if memory is short, a stall this long gets a job stopped */
    ms_t grace_ms;        /* between SIGTERM and SIGKILL */
    ms_t pause_max_ms;    /* a job is resumed after this long at the latest */
    int oom_adj;          /* for big jobs while memory is short; 0 = leave alone */
    long disk_min_kb;     /* warn below this much free disk space */
    bool gpu_check;
    bool dry_run;
    char protect[1024];   /* patterns: on the name, or on the path if it has a '/' */
    char log[512];
};

void config_defaults(struct config *c, long total_kb);
/* Applies one "key = value" line. Returns NULL or an error message. */
const char *config_line(struct config *c, char *line, long total_kb);
/* Returns 0, or -1 after printing what is wrong. A missing file is fine unless required. */
int config_load(struct config *c, const char *path, bool required, long total_kb);
/* "8%", "12G", or both: the smaller one counts. Returns kB, or -1. */
long parse_size(const char *s, long total_kb);
bool is_protected(const struct config *c, const char *comm, const char *exe);

/* ---- proc.c ------------------------------------------------------------ */

struct meminfo { long total, avail, free, swap_total, swap_free, anon, shmem; }; /* kB */

struct usage {                      /* what one process has used */
    long mem_kb;                    /* anonymous memory + swap: what its death would free */
    long shm_kb;                    /* shared memory it has touched */
    long written_kb;                /* what it wrote while it had a file in /dev/shm open for that */
    long kernel_ms;                 /* CPU time in the kernel */
};

struct proc {
    pid_t pid, ppid, pgid;
    int threads;
    unsigned long long start;       /* start time; pid + start identifies a process */
    unsigned long long stack;       /* address of its stack: a forked child has that of its parent */
    char comm[16];
    char state;
    bool protect, seen;
    long inherited_kb;              /* memory it shares with the parent that forked it */
    long blame_kb;                  /* memory it took minus what it gave back; long ago counts less */
    struct usage now, recent[2], mark[2]; /* now; 0-2 and 2-4 s ago; 0-10 and 10-20 s ago */
    int pidfd;                      /* opened in good times, so a signal needs no lookup */
    int adj_before; bool adj_raised;
    bool paused;                    /* by us */
    ms_t paused_at, continued_at;   /* continued_at: it runs again, although we did not do that */
    ms_t immune_until;              /* no new pause before */
    ms_t stop_at; bool killed;      /* SIGTERM sent at; SIGKILL sent */
    int job;                        /* its index in the list of jobs, or -1 */
};

struct totals {                     /* of the whole machine */
    long anon_kb;                   /* anonymous memory of all processes */
    long shmem_kb;                  /* shared memory, files in /dev/shm included */
    long files_kb;                  /* only our own files in /dev/shm */
};

struct table {
    struct proc p[MAX_PROCS];
    int n;
    bool primed;                    /* the first scan is done */
    bool unfinished;                /* the last scan ran out of time; the next one goes on there */
    ms_t recent_at, marked_at;
    struct totals now, recent[2], mark[2];
};

int parse_meminfo(const char *text, struct meminfo *m);
double parse_psi_full10(const char *text);
/* Fills pid, ppid, comm, state, pgid, threads, start, stack and kernel_ms from /proc/PID/stat. */
int parse_stat(const char *text, struct proc *p);
void parse_status(const char *text, struct usage *u); /* mem_kb and shm_kb */
/* The value after "name" at the start of a line, or -1. */
long long parse_field(const char *text, const char *name);
ssize_t read_small(const char *path, char *buf, size_t cap);
void scan(struct table *t, const struct config *c, const struct meminfo *m, ms_t now);
void keep_history(struct table *t, ms_t now); /* called by scan: fills recent, mark and blame_kb */
struct proc *lookup(struct table *t, pid_t pid);
bool wanted(uid_t uid);                       /* do we look after this user? */
bool is_stopped(const struct proc *p);        /* by a signal or a debugger */
int send_signal(const struct proc *p, int sig);
ms_t now_ms(void);

/* ---- shm.c: files in /dev/shm use memory that belongs to no process ------ */

/* All of our own files there, and those that nobody used for a week. */
void shm_files(long *kb, long *old_kb);
/* A process of its own that reports who writes such files; the guard reads the reports. */
void watch_shm(int out);
bool read_reports(struct table *t, int in);   /* false when the watcher is gone */

/* ---- policy.c: pure decisions, no system calls -------------------------- */

struct job {                        /* one process group; pgid 0: all those that are too small */
    pid_t pgid;
    int nprocs, npaused;
    int biggest;                    /* index of its biggest process */
    long mem_kb, paused_kb, running_kb;
    long growth_kb, rising_kb;      /* memory taken in the last 10-20 s, in the last 2-4 s */
    long blame_kb;                  /* memory taken lately on balance, see struct proc */
    long kernel_ms;                 /* CPU time in the kernel in the last 10-20 s */
    bool stuck;                     /* one was paused, but still keeps the kernel busy */
    bool immune, stopping;
    ms_t paused_at;
};

enum act { ACT_NONE, ACT_PAUSE, ACT_RESUME, ACT_STOP, ACT_KILL };

struct memo {                       /* what the policy remembers between rounds */
    ms_t stalled_since, calm_since, last_pause, last_resume, last_stop;
    long avail_at_pause;
    long room_before;               /* at the last stop, or when the shortage began; 0: there is none */
    int relapses;                   /* how often a pause followed soon after a resume */
    bool nobody;                    /* the last round found nobody to blame for a shortage */
};

struct decision {
    enum act act;
    int job;                        /* index into the jobs */
    long need_kb;                   /* how much a stop should free */
    bool by_kernel;                 /* paused for its kernel time, not for its growth */
    bool immune;                    /* resumed although memory is still short */
    bool again;                     /* look again at once before stopping an innocent job */
    const char *why;
};

/* How much memory it took, or gave back, since the last call of keep_history that took note. */
long net_change(const struct table *t, const struct proc *p);
int build_jobs(struct table *t, const struct config *c, ms_t now, struct job *j, int max);
/* Did we cause the shortage? If somebody else did, stopping our own work would not help. */
bool is_ours(const struct config *c, const struct table *t);
struct decision decide(const struct config *c, struct memo *m, const struct meminfo *mem, double psi,
                       bool ours, const struct job *j, int n, ms_t now);
/* The processes to signal, the most guilty first, until need_kb is covered. */
int pick_members(const struct table *t, const struct decision *d, int *out, int max);

/* ---- helper.c: a process of its own for what may block: log, disks, GPUs -- */

void help(const struct config *c, const volatile bool *tight, int in);
/* Says what is wrong with the GPUs; empty when all is well. Returns -1 if there are none. */
int gpu_report(char *out, size_t cap);
size_t stamp(char *buf, size_t cap);          /* date and time for the log */

/* ---- guard.c, doctor.c --------------------------------------------------- */

int cmd_run(struct config *c);
int cmd_status(void);
int cmd_resume(void);
int cmd_doctor(const struct config *c);

#endif
