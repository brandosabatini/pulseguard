/*
 * Unit and property tests for the PulseGuard models and daemon core.
 * Runs on any POSIX host (and on QNX). No framework: a failing CHECK exits 1.
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pulseguard.h"
#include "core/pg_model.h"
#include "pgd_core.h"

static int g_checks, g_fail;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s  ", __FILE__, __LINE__, #cond); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* deterministic RNG for tests */
static uint64_t rs = 88172645463325252ull;
static double urand(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (double)(rs >> 11) / 9007199254740992.0; }
static double nrand(void) { double u = urand() + 1e-12, v = urand(); return sqrt(-2 * log(u)) * cos(2 * M_PI * v); }

static void test_hist(void)
{
    for (uint32_t v = 0; v < 2000000; v += 7) {
        int i = pg_hist_index(v);
        CHECK(i >= 0 && i < PG_HIST_N, "v=%u", v);
        CHECK(pg_hist_upper(i) >= v, "upper(%d)=%u < v=%u", i, pg_hist_upper(i), v);
        if (v >= 8) CHECK((double)(pg_hist_upper(i) - v) <= 0.125 * v + 1, "bucket too wide at %u", v);
        if (v > 8) CHECK(pg_hist_index(v) >= pg_hist_index(v - 7), "not monotonic at %u", v);
    }
    static pg_hist_t h;
    pg_hist_reset(&h);
    for (int i = 1; i <= 10000; i++) pg_hist_add(&h, (uint32_t)i);
    uint32_t p50 = pg_hist_quantile(&h, 0.5), p99 = pg_hist_quantile(&h, 0.99);
    CHECK(fabs(p50 - 5000.0) / 5000.0 < 0.13, "p50=%u", p50);
    CHECK(fabs(p99 - 9900.0) / 9900.0 < 0.13, "p99=%u", p99);
    CHECK(pg_hist_quantile(&h, 1.0) == 10000, "max");
}

static void test_conformal_quantile(void)
{
    /* coverage: the (1-alpha) conformal quantile of n exchangeable samples must
     * cover a fresh sample with probability >= 1-alpha */
    const double alpha = 0.1;
    int covered = 0, trials = 4000;
    for (int t = 0; t < trials; t++) {
        float v[64];
        for (int i = 0; i < 64; i++) v[i] = (float)nrand();
        double q = pg_conformal_quantile(v, 64, alpha, 99);
        covered += nrand() <= q;
    }
    double cov = (double)covered / trials;
    CHECK(cov >= 1 - alpha - 0.02, "coverage %.3f", cov);
    CHECK(cov <= 1 - alpha + 0.06, "too conservative %.3f", cov);
    float few[3] = {1, 2, 3};
    CHECK(pg_conformal_quantile(few, 3, 0.1, 7.0) == 7.0, "fallback for tiny n");
}

static void test_rls_holt(void)
{
    pg_rls_t r;
    pg_rls_init(&r, 0.99, 100);
    double y = 0.2;
    for (int i = 0; i < 4000; i++) { y = 0.1 + 0.8 * y + 0.05 * nrand(); pg_rls_update(&r, y); }
    double sum = r.theta[1] + r.theta[2] + r.theta[3] + r.theta[4];
    CHECK(fabs(sum - 0.8) < 0.1, "AR persistence %.3f", sum);
    CHECK(fabs(r.theta[0] / (1 - sum) - 0.5) < 0.05, "implied mean %.3f", r.theta[0] / (1 - sum));
    double f[5];
    pg_rls_forecast(&r, 5, f);
    double expect = 0.5 + pow(0.8, 5) * (y - 0.5);   /* true 5-step conditional mean */
    CHECK(fabs(f[4] - expect) < 0.05, "5-step forecast %.3f vs %.3f", f[4], expect);

    pg_holt_t h;
    pg_holt_init(&h, 0.35, 0.15);
    for (int i = 0; i < 100; i++) pg_holt_update(&h, 0.01 * i);
    CHECK(fabs(pg_holt_forecast(&h, 10) - 1.09) < 0.02, "holt %.3f", pg_holt_forecast(&h, 10));
}

static void test_hst_pvalues(void)
{
    static pg_model_t m;
    const uint64_t T = 1000000, D = 1000000;
    pg_model_init(&m, T, D, 42);
    uint64_t t = 0;
    int low_p = 0, n_scored = 0;
    pg_update_t up;
    for (int i = 0; i < 20000; i++) {
        double u = 0.5 + 0.02 * nrand();
        uint64_t resp = (uint64_t)(u * D);
        pg_model_update(&m, t, t + 5000, t + resp, 0, &up);
        if (i > 3000) { n_scored++; low_p += up.pvalue < 0.01; }
        t += T;
    }
    double fpr = (double)low_p / n_scored;
    printf("  anomaly p<0.01 rate on stationary data: %.4f\n", fpr);
    CHECK(fpr < 0.02, "false positive rate %.4f (alpha 0.01)", fpr);
    CHECK(m.predicted == 0, "no predicted misses on stationary data (%llu)", (unsigned long long)m.predicted);
    /* a burst of outliers must be flagged */
    uint64_t before = m.anomalies;
    for (int i = 0; i < 6; i++) {
        pg_model_update(&m, t, t + 300000, t + 950000, 0, &up);
        t += T;
    }
    CHECK(m.anomalies > before, "outlier burst flagged as anomaly");
}

typedef struct { uint64_t misses, degraded, predicted, first_predict, first_miss; } sim_res_t;

/* closed-loop simulation of the pg_demo ramp scenario (no wall clock) */
static sim_res_t simulate(int guard, double plateau, int seed)
{
    static pg_model_t m;
    const uint64_t T = 1000000, D = 1000000;
    rs = 0x1234567ull + (uint64_t)seed * 7919;
    pg_model_init(&m, T, D, 7 + (uint64_t)seed);
    sim_res_t r = {0, 0, 0, 0, 0};
    pg_update_t up;
    for (uint64_t k = 0; k < 18000; k++) {
        double t = (double)k / 1000.0, inj = 0;
        if (t >= 3 && t < 8) inj = plateau * (t - 3) / 5;
        else if (t >= 8 && t < 11) inj = plateau;
        else if (t >= 11 && t < 13) inj = plateau * (13 - t) / 2;
        int deg = guard && m.advice;
        double u = 0.35 + (deg ? 0.0 : 0.30) + inj + 0.015 * fabs(nrand());
        uint64_t rel = k * T, start = rel + 20000;
        uint64_t end = rel + (uint64_t)(u * D);
        if (end < start) end = start + 1;
        pg_model_update(&m, rel, start, end, deg ? 1u : 0u, &up);
        if (up.events & PG_EV_MISS) { r.misses++; if (!r.first_miss) r.first_miss = k; }
        if ((up.events & PG_EV_PREDICT) && !r.first_predict) r.first_predict = k;
        if (deg) r.degraded++;
    }
    r.predicted = m.predicted;
    return r;
}

static void test_closed_loop(void)
{
    for (int seed = 0; seed < 5; seed++) {
        sim_res_t base = simulate(0, 0.45, seed);
        sim_res_t guard = simulate(1, 0.45, seed);
        CHECK(base.misses > 1000, "baseline should miss a lot (%llu)", (unsigned long long)base.misses);
        CHECK(guard.misses == 0, "guarded run should not miss (seed %d: %llu)", seed, (unsigned long long)guard.misses);
        CHECK(base.first_predict > 0 && base.first_predict < base.first_miss,
              "prediction precedes first miss (predict %llu, miss %llu)",
              (unsigned long long)base.first_predict, (unsigned long long)base.first_miss);
        CHECK(guard.degraded > 4000 && guard.degraded < 8000, "degraded only while in danger (%llu)",
              (unsigned long long)guard.degraded);
        CHECK(guard.predicted == 1, "one trip, no flapping (%llu)", (unsigned long long)guard.predicted);
        if (seed == 0)
            printf("  closed loop: baseline %llu misses, guarded %llu misses, %llu degraded cycles, "
                   "first warning %.0f ms before first baseline miss\n",
                   (unsigned long long)base.misses, (unsigned long long)guard.misses,
                   (unsigned long long)guard.degraded, (double)(base.first_miss - base.first_predict));
    }
    /* a load that never threatens the deadline must not trigger degrade */
    sim_res_t mild = simulate(1, 0.15, 99);
    CHECK(mild.predicted == 0, "no false trip for mild load (%llu)", (unsigned long long)mild.predicted);
}

static void test_bounded_time(void)
{
    static pg_model_t m;
    pg_model_init(&m, 1000000, 1000000, 3);
    pg_update_t up;
    uint64_t worst = 0, t = 0;
    for (int i = 0; i < 100000; i++) {
        uint64_t resp = (uint64_t)((0.5 + 0.1 * nrand()) * 1e6);
        uint64_t c0 = pg_now_ns();
        pg_model_update(&m, t, t + 1000, t + resp, 0, &up);
        uint64_t dt = pg_now_ns() - c0;
        if (i > 1000 && dt > worst) worst = dt;
        t += 1000000;
    }
    printf("  model update worst case on this host: %.1f us (sizeof(pg_model_t) = %zu bytes)\n",
           worst / 1e3, sizeof(pg_model_t));
    CHECK(worst < 2000000, "worst-case update %llu ns", (unsigned long long)worst);
}

static void test_daemon_roundtrip(void)
{
    static pgd_t d;
    char shm[64];
    snprintf(shm, sizeof(shm), "/pg_test_%d", (int)getpid());
    CHECK(pgd_init(&d, shm) == 0, "pgd_init");
    pg_task_t a, b;
    CHECK(pg_attach(&a, shm, "alpha", 1000000, 800000) == 0, "attach a");
    CHECK(pg_attach(&b, shm, "beta\"quote", 2000000, 0) == 0, "attach b");
    CHECK(a.index != b.index, "distinct slots");
    uint64_t t = 0;
    for (int i = 0; i < 600; i++) {
        pg_cycle(&a, t, t + 1000, t + 400000, 0);
        if (i % 2 == 0) pg_cycle(&b, t, t + 1000, t + 2500000, 0);
        t += 1000000;
        if (i % 100 == 99) pgd_tick(&d);
    }
    /* overflow: more than the ring holds between ticks */
    for (unsigned i = 0; i < PG_RING_CAP + 10; i++) pg_cycle(&a, t, t, t + 1000, 0);
    CHECK(atomic_load(&a.slot->dropped) == 10, "dropped=%llu", (unsigned long long)atomic_load(&a.slot->dropped));
    uint64_t n = pgd_tick(&d);
    CHECK(n == PG_RING_CAP, "drained %llu", (unsigned long long)n);
    CHECK(d.model[a.index].samples == 600 + PG_RING_CAP, "samples a=%llu", (unsigned long long)d.model[a.index].samples);
    CHECK(d.model[b.index].misses == 300, "b misses (deadline defaults to period 2ms, resp 2.5ms) -> %llu",
          (unsigned long long)d.model[b.index].misses);

    static char buf[512 * 1024];
    size_t len = pgd_render(&d, PGD_VIEW_METRICS, buf, sizeof(buf));
    CHECK(len > 500 && strstr(buf, "pulseguard_samples_total{task=\"alpha\"}") != NULL, "metrics render");
    len = pgd_render(&d, PGD_VIEW_TRACE, buf, sizeof(buf));
    CHECK(len > 100 && buf[0] == '{' && strstr(buf, "beta\\\"quote") != NULL, "trace json escapes quotes");
    len = pgd_render(&d, PGD_VIEW_STATUS, buf, sizeof(buf));
    CHECK(strstr(buf, "alpha") != NULL, "status");
    /* truncation is safe */
    char small[64];
    len = pgd_render(&d, PGD_VIEW_METRICS, small, sizeof(small));
    CHECK(len < sizeof(small) && small[len] == '\0', "truncated safely");

    /* advice path */
    d.model[a.index].advice = 0;
    atomic_store(&a.slot->advice, PG_ADVICE_DEGRADE);
    CHECK(pg_advice(&a) == PG_ADVICE_DEGRADE, "advice read");

    int bi = b.index;
    pg_detach(&b);
    pgd_tick(&d);
    CHECK(d.region->slots[bi].state == PG_SLOT_FREE && d.live[bi] == 2, "detached slot freed, stats kept");
    pg_task_t c;
    CHECK(pg_attach(&c, shm, "gamma", 1000000, 0) == 0, "reattach into freed slot");
    pgd_tick(&d);
    CHECK(d.model[c.index].samples == 0, "fresh model for new generation");
    pg_detach(&a);
    pg_detach(&c);
    pgd_close(&d);
    pg_task_t z;
    CHECK(pg_attach(&z, shm, "late", 1000000, 0) != 0, "attach fails once daemon is gone");
}

int main(void)
{
    printf("pulseguard core tests\n");
    test_hist();            printf("  histogram ok\n");
    test_conformal_quantile(); printf("  conformal quantile ok\n");
    test_rls_holt();        printf("  rls/holt ok\n");
    test_hst_pvalues();     printf("  half-space trees + p-values ok\n");
    test_closed_loop();
    test_bounded_time();
    test_daemon_roundtrip(); printf("  daemon round trip ok\n");
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
