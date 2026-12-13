/*
 * pg_demo: an instrumented periodic control loop (a 2-joint arm state
 * estimator with an optional model-predictive look-ahead), used to show
 * PulseGuard predicting deadline misses and avoiding them.
 *
 * On QNX the loop is released by a CLOCK_MONOTONIC timer that delivers a
 * pulse to a private channel (MsgReceivePulse). On POSIX it uses
 * clock_nanosleep(TIMER_ABSTIME). Both paths report the same samples.
 *
 * Each cycle:   base work (always)  +  optional look-ahead (skipped when
 * PulseGuard advises DEGRADE)  +  scenario interference (synthetic, optional).
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <sys/neutrino.h>
#endif

#include "pulseguard.h"
#include "core/pg_model.h"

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

typedef struct {
    double period_ms, deadline_ms, duration_s;
    double base_frac, opt_frac;
    const char *scenario, *name, *shm, *json;
    int guard, prio, quiet, cpu, sim;
} opts_t;

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

/* ------------------------- workload ------------------------- */
#define NX 6
static double g_x[NX], g_P[NX][NX], g_sink;

/* one Kalman-style predict/update of a 6-state model: the "must do" part */
static void base_step(void)
{
    double F[NX][NX] = {{0}}, tmp[NX][NX];
    for (int i = 0; i < NX; i++) { F[i][i] = 1.0; if (i + 3 < NX) F[i][i + 3] = 0.001; }
    for (int i = 0; i < NX; i++) {
        double s = 0;
        for (int j = 0; j < NX; j++) s += F[i][j] * g_x[j];
        g_x[i] = 0.999 * s + 1e-4 * sin((double)i + g_sink);
    }
    for (int i = 0; i < NX; i++)
        for (int j = 0; j < NX; j++) {
            double s = 0;
            for (int k = 0; k < NX; k++) s += F[i][k] * g_P[k][j];
            tmp[i][j] = s;
        }
    for (int i = 0; i < NX; i++)
        for (int j = 0; j < NX; j++) {
            double s = 0;
            for (int k = 0; k < NX; k++) s += tmp[i][k] * F[j][k];
            g_P[i][j] = s + (i == j ? 1e-6 : 0.0);
        }
    g_sink += g_x[0] * 1e-9;
}

/* one roll-out step of the look-ahead: the "nice to have" part */
static void opt_step(void)
{
    double y[NX];
    memcpy(y, g_x, sizeof(y));
    for (int s = 0; s < 8; s++)
        for (int i = 0; i < NX; i++) y[i] = y[i] + 0.001 * cos(y[(i + 1) % NX] + (double)s);
    g_sink += y[NX - 1] * 1e-12;
}

static void busy_until(uint64_t t_ns) { while (pg_now_ns() < t_ns) { } }

static unsigned calibrate(void (*fn)(void), double target_ns)
{
    unsigned n = 64;
    for (int round = 0; round < 6; round++) {
        uint64_t best = UINT64_MAX;
        for (int rep = 0; rep < 5; rep++) {
            uint64_t t0 = pg_now_ns();
            for (unsigned i = 0; i < n; i++) fn();
            uint64_t dt = pg_now_ns() - t0;
            if (dt < best) best = dt;
        }
        double per = (double)best / (double)n;
        if (per <= 0) per = 1;
        unsigned want = (unsigned)(target_ns / per);
        if (want < 1) want = 1;
        if (want == n) break;
        n = want;
    }
    return n;
}

/* synthetic interference profile (fraction of the deadline) */
static double scenario_inject(const char *sc, double t)
{
    if (strcmp(sc, "ramp") == 0) {
        /* 0-3 s calm, 3-8 s slow ramp (e.g. growing cache/memory contention),
         * 8-11 s plateau, 11-13 s recovery, then a short unpredictable spike. */
        if (t < 3.0) return 0.0;
        if (t < 8.0) return 0.45 * (t - 3.0) / 5.0;
        if (t < 11.0) return 0.45;
        if (t < 13.0) return 0.45 * (13.0 - t) / 2.0;
        if (t >= 15.0 && t < 15.012) return 0.22;
        return 0.0;
    }
    if (strcmp(sc, "spike") == 0) {
        double ph = fmod(t, 2.0);
        return (ph > 1.0 && ph < 1.01) ? 0.25 : 0.0;
    }
    return 0.0;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void usage(const char *a)
{
    fprintf(stderr,
        "usage: %s [--period-ms 1] [--deadline-ms P] [--duration 18] [--scenario ramp|spike|none]\n"
        "          [--guard|--no-guard] [--base 0.35] [--opt 0.30] [--prio N] [--cpu N] [--name ctl]\n"
        "          [--shm /pulseguard] [--json out.json] [--quiet] [--sim]\n"
        "  --sim  report modelled response times instead of executing the workload\n"
        "         (for noisy, non-real-time hosts; releases are still paced in real time)\n", a);
}

int main(int argc, char **argv)
{
    opts_t o = { 1.0, 0.0, 18.0, 0.35, 0.30, "ramp", "arm_ctl", PG_SHM_NAME_DEFAULT, NULL, 1, 0, 0, -1, 0 };
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (!strcmp(a, "--period-ms") && v) { o.period_ms = atof(v); i++; }
        else if (!strcmp(a, "--deadline-ms") && v) { o.deadline_ms = atof(v); i++; }
        else if (!strcmp(a, "--duration") && v) { o.duration_s = atof(v); i++; }
        else if (!strcmp(a, "--scenario") && v) { o.scenario = v; i++; }
        else if (!strcmp(a, "--base") && v) { o.base_frac = atof(v); i++; }
        else if (!strcmp(a, "--opt") && v) { o.opt_frac = atof(v); i++; }
        else if (!strcmp(a, "--prio") && v) { o.prio = atoi(v); i++; }
        else if (!strcmp(a, "--cpu") && v) { o.cpu = atoi(v); i++; }
        else if (!strcmp(a, "--name") && v) { o.name = v; i++; }
        else if (!strcmp(a, "--shm") && v) { o.shm = v; i++; }
        else if (!strcmp(a, "--json") && v) { o.json = v; i++; }
        else if (!strcmp(a, "--guard")) o.guard = 1;
        else if (!strcmp(a, "--no-guard")) o.guard = 0;
        else if (!strcmp(a, "--quiet")) o.quiet = 1;
        else if (!strcmp(a, "--sim")) o.sim = 1;
        else { usage(argv[0]); return 2; }
    }
    if (o.deadline_ms <= 0) o.deadline_ms = o.period_ms;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    const uint64_t T = (uint64_t)(o.period_ms * 1e6), D = (uint64_t)(o.deadline_ms * 1e6);
    for (int i = 0; i < NX; i++) { g_x[i] = 0.1 * (i + 1); g_P[i][i] = 1.0; }

    pin_cpu(o.cpu);
    if (o.prio > 0) {
        struct sched_param sp = { .sched_priority = o.prio };
        int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        if (e) fprintf(stderr, "pg_demo: SCHED_FIFO %d unavailable (%s), continuing\n", o.prio, strerror(e));
    }

#ifdef __QNXNTO__
    /* QNX timers expire on clock ticks (1 ms by default). A 1 kHz loop needs a
     * finer tick, otherwise every release can be up to a tick late. */
    struct _clockperiod old_cp = { 0, 0 }, new_cp = { 100000, 0 };
    int cp_changed = 0;
    if (!o.sim && ClockPeriod(CLOCK_REALTIME, NULL, &old_cp, 0) == 0 && old_cp.nsec > new_cp.nsec) {
        if (ClockPeriod(CLOCK_REALTIME, &new_cp, NULL, 0) == 0) cp_changed = 1;
        if (!o.quiet) printf("pg_demo: clock period %lu ns -> %s%s\n", (unsigned long)old_cp.nsec,
                             cp_changed ? "100000 ns" : "unchanged: ", cp_changed ? "" : strerror(errno));
    }
#endif
    unsigned n_base = o.sim ? 0 : calibrate(base_step, o.base_frac * (double)D);
    unsigned n_opt = o.sim ? 0 : calibrate(opt_step, o.opt_frac * (double)D);
    uint64_t srng = 0x9E3779B97F4A7C15ull;

    pg_task_t task;
    if (pg_attach(&task, o.shm, o.name, T, D) != 0) {
        fprintf(stderr, "pg_demo: cannot attach to PulseGuard (%s). Is pulseguardd running?\n", strerror(errno));
        return 1;
    }
    if (!o.quiet)
        printf("pg_demo: task '%s' slot %d period %.3f ms deadline %.3f ms, %s, scenario %s, guard %s\n",
               o.name, task.index, o.period_ms, o.deadline_ms, o.sim ? "SIMULATED timing" : "real workload",
               o.scenario, o.guard ? "ON" : "off");

    size_t cap = (size_t)(o.duration_s * 1e3 / o.period_ms) + 16;
    uint64_t *resp = calloc(cap, sizeof(uint64_t));
    uint64_t *rlat = calloc(cap, sizeof(uint64_t));   /* release latency: start - release */
    if (!resp || !rlat) return 1;

#ifdef __QNXNTO__
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = chid == -1 ? -1 : ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    timer_t tid;
    int use_timer = 0;
    if (coid != -1) {
        struct sigevent ev;
        SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, _PULSE_CODE_MINAVAIL, 0);
        if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == 0) use_timer = 1;
    }
    if (!use_timer) fprintf(stderr, "pg_demo: timer pulse unavailable (%s); using clock_nanosleep\n", strerror(errno));
#endif

    int timer_mode = 0;
#ifdef __QNXNTO__
    timer_mode = use_timer;
#endif
    uint64_t t0 = pg_now_ns() + 20 * T;   /* first release */
    t0 -= t0 % T;
#ifdef __QNXNTO__
    if (use_timer) {
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_value.tv_sec = (time_t)(t0 / 1000000000ull);
        its.it_value.tv_nsec = (long)(t0 % 1000000000ull);
        its.it_interval.tv_sec = (time_t)(T / 1000000000ull);
        its.it_interval.tv_nsec = (long)(T % 1000000000ull);
        timer_settime(tid, TIMER_ABSTIME, &its, NULL);
        /* Timers expire on clock ticks, so the real release phase is set by the
         * tick, not by t0. Take the phase from the first expiry: later releases
         * are measured against first_expiry + k*T. Without this, a period that
         * is not aligned with the tick adds up to one tick of fake lateness. */
        struct _pulse first;
        if (MsgReceivePulse(chid, &first, sizeof(first), NULL) != -1) t0 = pg_now_ns() + T;
    }
#endif

    uint64_t k = 0, misses = 0, degraded = 0, skipped = 0, n = 0, max_resp = 0;
    uint64_t next_report = t0 + 1000000000ull;
    uint64_t end_at = t0 + (uint64_t)(o.duration_s * 1e9);
    while (!g_stop) {
        uint64_t release = t0 + k * T;
        if (release >= end_at) break;
#ifdef __QNXNTO__
        if (use_timer) {
            struct _pulse pulse;
            if (MsgReceivePulse(chid, &pulse, sizeof(pulse), NULL) == -1) { if (errno == EINTR) continue; break; }
        } else
#endif
        {
            struct timespec ts = { (time_t)(release / 1000000000ull), (long)(release % 1000000000ull) };
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR && !g_stop) {}
        }
        uint64_t start = pg_now_ns();
        /* A timer pulse that arrives before its release was queued while we were
         * behind and its release has already been counted as skipped: drop it. */
        if (timer_mode && start + T / 2 < release) continue;
        /* A pulse slightly ahead of the grid means the tick phase drifted:
         * re-anchor the grid on it (never counts as early or late). */
        if (timer_mode && start < release) { t0 -= release - start; release = start; }
        /* More than a full period late: those releases are lost. With a real
         * workload each lost release is a missed deadline and counts as a miss.
         * With --sim the response times are modelled, so host scheduling noise
         * is reported only as skipped_releases. */
        if (start > release + T) {
            uint64_t late = (start - release) / T;
            skipped += late;
            if (!o.sim) misses += late;
            k += late;
            release = t0 + k * T;
        }

        int degrade = o.guard && pg_advice(&task) == PG_ADVICE_DEGRADE;
        double inj = scenario_inject(o.scenario, (double)(release - t0) / 1e9);
        uint64_t end;
        if (o.sim) {
            /* modelled cycle: same budget split, plus half-normal jitter */
            srng ^= srng << 13; srng ^= srng >> 7; srng ^= srng << 17;
            double u1 = (double)(srng >> 11) / 9007199254740992.0 + 1e-12;
            srng ^= srng << 13; srng ^= srng >> 7; srng ^= srng << 17;
            double u2 = (double)(srng >> 11) / 9007199254740992.0;
            double jit = fabs(sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2)) * 0.015;
            start = release + 8000 + (uint64_t)(jit * 2e5);
            double u = o.base_frac + (degrade ? 0.0 : o.opt_frac) + inj + jit;
            end = release + (uint64_t)(u * (double)D);
            if (end <= start) end = start + 1000;
        } else {
            for (unsigned i = 0; i < n_base; i++) base_step();
            if (!degrade) for (unsigned i = 0; i < n_opt; i++) opt_step();
            if (inj > 0) busy_until(pg_now_ns() + (uint64_t)(inj * (double)D));
            end = pg_now_ns();
        }

        pg_cycle(&task, release, start, end, degrade ? PG_SF_DEGRADED : 0);
        uint64_t r = end - release;
        if (n < cap) { resp[n] = r; rlat[n] = start > release ? start - release : 0; }
        n++;
        if (r > D) misses++;
        if (degrade) degraded++;
        if (r > max_resp) max_resp = r;
        k++;

        if (!o.quiet && end >= next_report) {
            printf("pg_demo: t=%5.1fs cycles=%llu misses=%llu degraded=%llu advice=%s inject=%.2f\n",
                   (double)(end - t0) / 1e9, (unsigned long long)n, (unsigned long long)misses,
                   (unsigned long long)degraded, pg_advice(&task) ? "DEGRADE" : "normal", inj);
            fflush(stdout);
            next_report += 1000000000ull;
        }
    }

    size_t m = n < cap ? n : cap;
    qsort(resp, m, sizeof(uint64_t), cmp_u64);
    double p50 = m ? (double)resp[m / 2] / 1e3 : 0, p99 = m ? (double)resp[(size_t)(m * 0.99)] / 1e3 : 0;
    qsort(rlat, m, sizeof(uint64_t), cmp_u64);
    double l50 = m ? (double)rlat[m / 2] / 1e3 : 0, l99 = m ? (double)rlat[(size_t)(m * 0.99)] / 1e3 : 0;
    char line[640];
    snprintf(line, sizeof(line),
             "{\"task\":\"%s\",\"guard\":%s,\"scenario\":\"%s\",\"period_ms\":%.3f,\"deadline_ms\":%.3f,"
             "\"cycles\":%llu,\"misses\":%llu,\"skipped_releases\":%llu,\"degraded_cycles\":%llu,"
             "\"p50_us\":%.1f,\"p99_us\":%.1f,\"max_us\":%.1f,\"release_lat_p50_us\":%.1f,\"release_lat_p99_us\":%.1f,"
             "\"timing\":\"%s\"}",
             o.name, o.guard ? "true" : "false", o.scenario, o.period_ms, o.deadline_ms, (unsigned long long)n,
             (unsigned long long)misses, (unsigned long long)skipped, (unsigned long long)degraded, p50, p99,
             (double)max_resp / 1e3, l50, l99, o.sim ? "simulated" : "measured");
    printf("%s\n", line);
    if (o.json) {
        FILE *f = fopen(o.json, "w");
        if (f) { fprintf(f, "%s\n", line); fclose(f); }
    }
    pg_detach(&task);
#ifdef __QNXNTO__
    if (use_timer) timer_delete(tid);
    if (cp_changed) ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
#endif
    free(resp);
    free(rlat);
    return 0;
}
