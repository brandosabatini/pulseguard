/* Shared command-line options for pulseguardd (QNX and POSIX builds).
 * SPDX-License-Identifier: MIT */
#ifndef PG_DAEMON_OPTS_H
#define PG_DAEMON_OPTS_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *shm;
    const char *mount;     /* QNX: resmgr prefix; POSIX: output directory */
    unsigned    tick_us;
    int         prio;
    int         verbose;
    int         daemonize;
    double      run_s;     /* 0 = forever */
} pgd_opts_t;

static inline void pgd_usage(const char *argv0, const char *mount_default)
{
    fprintf(stderr,
        "usage: %s [-s shm] [-m mount] [-t tick_us] [-p prio] [-T seconds] [-d] [-v]\n"
        "  -s  shared-memory name (default %s)\n"
        "  -m  where views are published (default %s)\n"
        "  -t  analysis tick in microseconds (default 2000)\n"
        "  -p  SCHED_FIFO priority for the daemon (default: inherit)\n"
        "  -T  exit after this many seconds (default: run forever)\n"
        "  -d  daemonize\n"
        "  -v  verbose: print incidents\n", argv0, "/pulseguard", mount_default);
}

static inline int pgd_parse(pgd_opts_t *o, int argc, char **argv, const char *mount_default)
{
    memset(o, 0, sizeof(*o));
    o->shm = "/pulseguard";
    o->mount = mount_default;
    o->tick_us = 2000;
    int c;
    while ((c = getopt(argc, argv, "s:m:t:p:T:dvh")) != -1) {
        switch (c) {
        case 's': o->shm = optarg; break;
        case 'm': o->mount = optarg; break;
        case 't': o->tick_us = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'p': o->prio = atoi(optarg); break;
        case 'T': o->run_s = atof(optarg); break;
        case 'd': o->daemonize = 1; break;
        case 'v': o->verbose++; break;
        default: pgd_usage(argv[0], mount_default); return -1;
        }
    }
    if (o->tick_us < 100) o->tick_us = 100;
    return 0;
}
#endif
