#include "guard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char USAGE[] =
    "server-guard " VERSION ": keeps a server reachable when memory runs out\n"
    "\n"
    "  server-guard run [-n] [-c FILE]   watch and act; -n only reports what it would do\n"
    "  server-guard status               what it sees, what it paused\n"
    "  server-guard resume               continue everything it paused\n"
    "  server-guard doctor               check this machine for weak spots\n"
    "\n"
    "Settings: ~/.config/server-guard.conf, or /etc/server-guard.conf for root.\n";

int main(int argc, char **argv)
{
    static struct config c;
    static char buf[8192];
    struct meminfo m;
    const char *cmd = argc > 1 ? argv[1] : "", *file = NULL;
    bool dry_run = false;

    if (!strcmp(cmd, "status")) return cmd_status();
    if (!strcmp(cmd, "resume")) return cmd_resume();
    if (strcmp(cmd, "run") && strcmp(cmd, "doctor")) {
        bool help = !strcmp(cmd, "-h") || !strcmp(cmd, "--help") || !strcmp(cmd, "help") || !strcmp(cmd, "--version");
        fputs(USAGE, help ? stdout : stderr);
        return help ? 0 : 2;
    }
    argc--, argv++;
    for (int opt; (opt = getopt(argc, argv, "nc:")) != -1;) {
        if (opt == 'n') dry_run = true;
        else if (opt == 'c') file = optarg;
        else return fputs(USAGE, stderr), 2;
    }
    if (read_small("/proc/meminfo", buf, sizeof buf) <= 0 || parse_meminfo(buf, &m)) {
        fprintf(stderr, "server-guard: cannot read /proc/meminfo (Linux 3.14 or later is needed)\n");
        return 1;
    }
    config_defaults(&c, m.total);
    const char *home = getenv("HOME");
    char standard[512];
    if (geteuid() == 0 || !home) snprintf(standard, sizeof standard, "/etc/server-guard.conf");
    else snprintf(standard, sizeof standard, "%s/.config/server-guard.conf", home);
    if (config_load(&c, file ? file : standard, file != NULL, m.total)) return 2;
    c.dry_run = dry_run;
    return !strcmp(cmd, "run") ? cmd_run(&c) : cmd_doctor(&c);
}
