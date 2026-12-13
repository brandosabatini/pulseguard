/*
 * pg_noisy: a real "noisy neighbour". Burns CPU in bursts at a chosen
 * SCHED_FIFO priority, with a duty cycle that ramps up over time, so a
 * lower-priority control loop sees its response time creep towards the
 * deadline. Use on QNX to create genuine interference (no synthetic delays).
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#ifdef __QNXNTO__
#include <sys/neutrino.h>
#endif
#include "pulseguard.h"

/* pin the calling thread to one CPU so interference is real on multi-core targets */
static void pin_cpu(int cpu)
{
    if (cpu < 0) return;
#ifdef __QNXNTO__
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << cpu)) == -1) perror("ThreadCtl(_NTO_TCTL_RUNMASK)");
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) perror("sched_setaffinity");
#endif
}

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

int main(int argc, char **argv)
{
    double period_ms = 1.0, max_duty = 0.45, ramp_s = 5.0, hold_s = 3.0, delay_s = 3.0;
    int prio = 0, cpu = -1;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--period-ms")) period_ms = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--max-duty")) max_duty = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--ramp")) ramp_s = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--hold")) hold_s = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--delay")) delay_s = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--prio")) prio = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--cpu")) cpu = atoi(argv[i + 1]);
        else { fprintf(stderr, "usage: %s [--prio N] [--cpu N] [--period-ms 1] [--max-duty 0.45] [--delay 3] [--ramp 5] [--hold 3]\n", argv[0]); return 2; }
    }
    pin_cpu(cpu);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    if (prio > 0) {
        struct sched_param sp = { .sched_priority = prio };
        int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        if (e) fprintf(stderr, "pg_noisy: SCHED_FIFO %d unavailable (%s)\n", prio, strerror(e));
    }
    const uint64_t T = (uint64_t)(period_ms * 1e6);
    uint64_t t0 = pg_now_ns(), next = t0;
    const double total = delay_s + ramp_s + hold_s + ramp_s;
    printf("pg_noisy: prio %d, period %.2f ms, duty 0 -> %.0f%% over %.1f s (after %.1f s), hold %.1f s\n",
           prio, period_ms, max_duty * 100, ramp_s, delay_s, hold_s);
    fflush(stdout);
    while (!g_stop) {
        double t = (double)(pg_now_ns() - t0) / 1e9;
        if (t > total) break;
        double duty = 0;
        if (t > delay_s && t <= delay_s + ramp_s) duty = max_duty * (t - delay_s) / ramp_s;
        else if (t > delay_s + ramp_s && t <= delay_s + ramp_s + hold_s) duty = max_duty;
        else if (t > delay_s + ramp_s + hold_s) duty = max_duty * (total - t) / ramp_s;
        next += T;
        struct timespec ts = { (time_t)(next / 1000000000ull), (long)(next % 1000000000ull) };
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        uint64_t until = pg_now_ns() + (uint64_t)(duty * (double)T);
        while (pg_now_ns() < until) { }
    }
    printf("pg_noisy: done\n");
    return 0;
}
