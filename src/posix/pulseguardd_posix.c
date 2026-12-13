/*
 * pulseguardd, POSIX build (Linux/macOS host). Same daemon core and models as
 * the QNX resource manager; views are published as files in a directory
 * (default /tmp/pulseguard) instead of /dev/pulseguard, and there is no pulse
 * delivery (clients still get the zero-syscall advice word).
 * Used for development, CI and the replayable host demo.
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "pgd_core.h"
#include "daemon_opts.h"

#define RENDER_CAP (512 * 1024)

static volatile sig_atomic_t g_stop;
static pgd_t g_d;
static pgd_opts_t g_o;
static char g_buf[RENDER_CAP];

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static void on_incident(void *ctx, const pgd_incident_t *in)
{
    (void)ctx;
    if (!g_o.verbose) return;
    if (in->kind == PGI_ATTACH || in->kind == PGI_DETACH)
        printf("pulseguardd: %s %s\n", pgd_kind_name(in->kind), in->name);
    else
        printf("pulseguardd: %-15s task=%-12s u=%.3f ub=%.3f lead=%.1fms p=%.4f\n", pgd_kind_name(in->kind),
               in->name, in->u, in->ub, (double)in->lead_ns / 1e6, in->pvalue);
    fflush(stdout);
}

static void publish(int view, const char *name)
{
    size_t n = pgd_render(&g_d, view, g_buf, sizeof(g_buf));
    char path[512], tmp[520];
    snprintf(path, sizeof(path), "%s/%s", g_o.mount, name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fwrite(g_buf, 1, n, f);
    fclose(f);
    rename(tmp, path);   /* atomic: readers never see a torn file */
}

static void publish_all(void)
{
    publish(PGD_VIEW_METRICS, "metrics");
    publish(PGD_VIEW_STATUS, "status");
    publish(PGD_VIEW_INCIDENTS, "incidents");
    publish(PGD_VIEW_TRACE, "trace");
}

int main(int argc, char **argv)
{
    if (pgd_parse(&g_o, argc, argv, "/tmp/pulseguard") != 0) return EXIT_FAILURE;
    mkdir(g_o.mount, 0755);
    if (pgd_init(&g_d, g_o.shm) != 0) { perror("pulseguardd: shm"); return EXIT_FAILURE; }
    g_d.on_incident = on_incident;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (g_o.prio > 0) {
        struct sched_param sp = { .sched_priority = g_o.prio };
        int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        if (e) fprintf(stderr, "pulseguardd: SCHED_FIFO %d unavailable (%s), continuing\n", g_o.prio, strerror(e));
    }
    if (g_o.daemonize && daemon(0, 1) != 0) { perror("daemon"); return EXIT_FAILURE; }

    printf("pulseguardd: POSIX build, views in %s/{metrics,status,incidents,trace}, tick %u us, shm %s\n",
           g_o.mount, g_o.tick_us, g_o.shm);
    fflush(stdout);

    uint64_t start = pg_now_ns();
    uint64_t next = start, last_pub = 0;
    uint64_t tick_ns = (uint64_t)g_o.tick_us * 1000ull;
    while (!g_stop) {
        next += tick_ns;
        struct timespec ts = { (time_t)(next / 1000000000ull), (long)(next % 1000000000ull) };
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR && !g_stop) {}
        pgd_tick(&g_d);
        uint64_t now = pg_now_ns();
        if (now - last_pub >= 200000000ull) { publish_all(); last_pub = now; }
        if (g_o.run_s > 0 && (double)(now - start) / 1e9 >= g_o.run_s) break;
        if (now > next + 50 * tick_ns) next = now;   /* do not try to catch up after a long stall */
    }
    pgd_tick(&g_d);
    publish_all();
    pgd_close(&g_d);
    return EXIT_SUCCESS;
}
