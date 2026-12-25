/* Files in /dev/shm use memory that belongs to no process. This finds out who writes them. It runs
 * as a process of its own: /proc/PID/io makes the reader wait while that process is stuck in execve
 * (on a dead network drive, say), and a walk through a million files takes seconds. */
#include "guard.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <time.h>
#include <unistd.h>

#define TMPFS 0x01021994

struct report { pid_t pid; long kb; }; /* pid wrote so much; or, if pid is 0, the size of all our files */

/* /tmp is on a disk on some systems and in memory on others. */
static bool in_memory(const char *dir)
{
    struct statfs s;
    return !statfs(dir, &s) && s.f_type == TMPFS;
}

static long walked_kb, walked_old_kb;

static int add_file(const char *path, const struct stat *s, int type, struct FTW *f)
{
    (void)path, (void)f;
    if (type != FTW_F || !wanted(s->st_uid)) return 0;
    time_t used = s->st_atime > s->st_mtime ? s->st_atime : s->st_mtime;
    walked_kb += s->st_blocks / 2;
    if (time(NULL) - used > 7 * 86400) walked_old_kb += s->st_blocks / 2;
    return 0;
}

void shm_files(long *kb, long *old_kb)
{
    walked_kb = walked_old_kb = 0;
    nftw("/dev/shm", add_file, 16, FTW_PHYS | FTW_MOUNT);
    if (in_memory("/tmp")) nftw("/tmp", add_file, 16, FTW_PHYS | FTW_MOUNT);
    *kb = walked_kb, *old_kb = walked_old_kb;
}

/* Does it have a file there open for writing? Deleted ones do not count: PyTorch hands data from
 * one process to another through such files, and that is seen as mapped memory. */
static bool writes_to_shm(pid_t pid, bool tmp)
{
    char path[64], to[4096];
    struct stat s;
    bool found = false;
    snprintf(path, sizeof path, "/proc/%d/fd", (int)pid);
    DIR *d = opendir(path);
    for (struct dirent *e; d && !found && (e = readdir(d));) {
        ssize_t n = readlinkat(dirfd(d), e->d_name, to, sizeof to - 1);
        to[n > 0 ? n : 0] = 0;
        if (strncmp(to, "/dev/shm/", 9) && (!tmp || strncmp(to, "/tmp/", 5))) continue;
        if (n > 10 && !strcmp(to + n - 10, " (deleted)")) continue;
        found = !fstatat(dirfd(d), e->d_name, &s, AT_SYMLINK_NOFOLLOW) && s.st_mode & S_IWUSR;
    }
    if (d) closedir(d);
    return found;
}

static void send_report(int out, pid_t pid, long kb)
{
    struct report r = {pid, kb};
    if (write(out, &r, sizeof r) != sizeof r) _exit(0); /* the guard is gone */
}

void watch_shm(int out)
{
    static struct { pid_t pid; long long bytes; } seen[2][MAX_PROCS]; /* the last round and this one */
    static char buf[8192];
    int n = 0, cur = 0;
    long shmem_kb = 0, grown_kb = 0;
    ms_t walked_at = 0;
    bool first = true, tmp = in_memory("/tmp");
    struct pollfd end = {.fd = out};
    DIR *proc = opendir("/proc");
    if (!proc) return;
    mlockall(MCL_CURRENT | MCL_FUTURE);
    do {
        struct meminfo m;
        if (read_small("/proc/meminfo", buf, sizeof buf) <= 0 || parse_meminfo(buf, &m)) return;
        ms_t now = now_ms();
        grown_kb = first ? 0 : m.shmem - shmem_kb, shmem_kb = m.shmem;
        if (now - walked_at >= (grown_kb > 0 ? 1000 : 10000)) {
            long kb, old;
            shm_files(&kb, &old);
            send_report(out, 0, kb);
            walked_at = now;
        }
        int before = n, k = 0;
        n = 0, cur = !cur;
        rewinddir(proc);
        for (struct dirent *e; n < MAX_PROCS && (e = readdir(proc));) {
            char path[300];
            struct stat s;
            if (!isdigit((unsigned char)e->d_name[0]) || fstatat(dirfd(proc), e->d_name, &s, 0) || !wanted(s.st_uid))
                continue;
            snprintf(path, sizeof path, "/proc/%s/io", e->d_name);
            long long bytes = read_small(path, buf, sizeof buf) > 0 ? parse_field(buf, "wchar:") : -1;
            if (bytes < 0) continue;
            pid_t pid = atoi(e->d_name);
            while (k < before && seen[!cur][k].pid < pid) k++; /* /proc is in the order of the pids */
            bool known = k < before && seen[!cur][k].pid == pid && seen[!cur][k].bytes <= bytes;
            long long more = known ? bytes - seen[!cur][k].bytes : bytes;
            seen[cur][n].pid = pid, seen[cur][n++].bytes = bytes;
            if (grown_kb > 0 && more >= 1 << 20 && writes_to_shm(pid, tmp)) send_report(out, pid, (long)(more >> 10));
        }
        first = false;
    } while (poll(&end, 1, grown_kb > 0 ? 250 : 1000) == 0); /* else the guard is gone */
}

bool read_reports(struct table *t, int in)
{
    struct report r;
    ssize_t n;
    while ((n = read(in, &r, sizeof r)) == sizeof r) {
        struct proc *p = r.pid ? lookup(t, r.pid) : NULL;
        if (!r.pid) t->now.files_kb = r.kb;
        else if (p) p->now.written_kb += r.kb;
    }
    return n < 0 && (errno == EAGAIN || errno == EINTR);
}
