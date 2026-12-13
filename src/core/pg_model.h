/*
 * PulseGuard model: bounded-time, allocation-free online learning for timing
 * streams. Pure C11 with no OS dependencies, so the same code runs inside the
 * QNX daemon and in the host-side unit tests.
 *
 *   - pg_hist_t      log-linear latency histogram (HDR style)      O(1)
 *   - pg_hst_t       streaming Half-Space Trees anomaly detector   O(T*D)
 *   - pg_rls_t       recursive least squares AR(p) forecaster      O(p^2)
 *   - pg_holt_t      Holt linear-trend smoother                    O(1)
 *   - pg_conformal   split-conformal p-values / quantiles          O(n)
 *   - pg_model_t     per-task composition + alert state machine
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PG_MODEL_H
#define PG_MODEL_H

#include <stdint.h>
#include <stddef.h>

/* ---------------- tunables (compile-time so memory is static) ---------------- */
#define PG_HIST_SUB       8          /* sub-buckets per power of two          */
#define PG_HIST_EXP       26         /* covers 1 us .. ~67 s                  */
#define PG_HIST_N         (PG_HIST_SUB * PG_HIST_EXP)

#define PG_HST_DIM        4          /* features per sample                   */
#define PG_HST_TREES      20
#define PG_HST_DEPTH      8
#define PG_HST_NODES      ((1 << (PG_HST_DEPTH + 1)) - 1)
#define PG_HST_WINDOW     256        /* reference window (samples)            */

#define PG_CAL_N          256        /* conformal calibration scores          */
#define PG_RLS_P          4          /* AR order (+1 intercept)               */
#define PG_RLS_K          (PG_RLS_P + 1)
#define PG_WIN_CYCLES     16         /* cycles aggregated per forecast window */
#define PG_HORIZON        12         /* forecast horizon (windows)            */
#define PG_RES_N          64         /* residuals kept per horizon            */
#define PG_TRACE_N        512        /* windows kept for the dashboard        */

/* ---------------- histogram ---------------- */
typedef struct {
    uint64_t count;
    uint64_t sum_us;
    uint32_t max_us;
    uint32_t b[PG_HIST_N];
} pg_hist_t;

void     pg_hist_reset(pg_hist_t *h);
void     pg_hist_add(pg_hist_t *h, uint32_t us);
uint32_t pg_hist_quantile(const pg_hist_t *h, double q);   /* returns us */
int      pg_hist_index(uint32_t us);
uint32_t pg_hist_upper(int idx);

/* ---------------- Half-Space Trees ---------------- */
typedef struct {
    uint8_t  dim[PG_HST_NODES];
    float    split[PG_HST_NODES];
    uint16_t r[PG_HST_NODES];   /* reference-window mass */
    uint16_t rp[PG_HST_NODES];  /* previous reference (kept while recalibrating) */
    uint16_t l[PG_HST_NODES];   /* latest-window mass    */
} pg_hst_tree_t;

typedef struct {
    pg_hst_tree_t tree[PG_HST_TREES];
    uint32_t      n_in_window;
    uint32_t      windows_done;
} pg_hst_t;

void   pg_hst_init(pg_hst_t *m, uint64_t seed);
double pg_hst_score(const pg_hst_t *m, const float x[PG_HST_DIM]);  /* higher = more normal */
double pg_hst_score_prev(const pg_hst_t *m, const float x[PG_HST_DIM]); /* against previous reference */
int    pg_hst_update(pg_hst_t *m, const float x[PG_HST_DIM]);    /* 1 when the reference window rotated */
int    pg_hst_ready(const pg_hst_t *m);

/* ---------------- conformal helpers ---------------- */
typedef struct {
    float    v[PG_CAL_N];
    uint32_t n, pos;
} pg_calib_t;

void   pg_calib_push(pg_calib_t *c, float v);
/* smoothed conformal p-value that a "normality" score s is this low:
 * (#{v<s} + u*(#{v==s}+1)) / (n+1), u ~ U(0,1) breaks ties exactly */
double pg_calib_pvalue_low(const pg_calib_t *c, float s, double u);
/* finite-sample conformal upper quantile of values: ceil((n+1)(1-alpha))-th */
double pg_conformal_quantile(const float *v, uint32_t n, double alpha, double fallback);

/* ---------------- RLS AR(p) ---------------- */
typedef struct {
    double theta[PG_RLS_K];
    double P[PG_RLS_K][PG_RLS_K];
    double hist[PG_RLS_P];      /* hist[0] = most recent */
    uint32_t n;
    double lambda;
} pg_rls_t;

void   pg_rls_init(pg_rls_t *r, double lambda, double delta);
void   pg_rls_update(pg_rls_t *r, double y);         /* learn y from history, then shift */
void   pg_rls_forecast(const pg_rls_t *r, int h, double out[]); /* out[0..h-1] */

/* ---------------- Holt ---------------- */
typedef struct { double level, trend, alpha, beta; uint32_t n; } pg_holt_t;
void   pg_holt_init(pg_holt_t *h, double alpha, double beta);
void   pg_holt_update(pg_holt_t *h, double y);
double pg_holt_forecast(const pg_holt_t *h, int steps);

/* ---------------- per-task model ---------------- */
enum {
    PG_EV_MISS        = 1u << 0,   /* actual deadline miss                    */
    PG_EV_PREDICT     = 1u << 1,   /* forecast crosses the deadline -> degrade */
    PG_EV_ANOMALY     = 1u << 2,   /* conformal anomaly (p < alpha, 3 of 5)    */
    PG_EV_CLEAR       = 1u << 3,   /* advice returned to normal               */
    PG_EV_WINDOW      = 1u << 4,   /* a forecast window closed                */
};

typedef struct {
    uint64_t t_end_ns;
    float    peak_u, mean_u;
    float    forecast_u;      /* point forecast at horizon 1           */
    float    ub_max;          /* max conformal upper bound over horizon */
    float    pvalue_min;      /* min anomaly p-value in the window      */
    uint8_t  advice;
    uint8_t  misses;
    uint8_t  degraded;        /* samples that ran degraded              */
    uint8_t  anom;            /* samples with p < alpha in the window   */
} pg_trace_pt_t;

typedef struct {
    /* config */
    uint64_t period_ns, deadline_ns;
    double   alpha_anom;        /* anomaly false-alarm budget        */
    double   alpha_fc;          /* forecast miscoverage budget       */
    double   trip_ratio;        /* u at which a predicted miss trips */
    double   clear_ratio;       /* u + restore cost below which we clear */
    uint32_t clear_windows;

    /* streaming state */
    uint64_t samples, misses, predicted, anomalies, degraded_samples;
    uint64_t prev_end_ns;
    float    prev_u;
    pg_hist_t hist;             /* response time, cumulative           */
    pg_hst_t  hst;
    pg_calib_t calib;           /* active calibration scores              */
    pg_calib_t calib_next;      /* being rebuilt after a window rotation  */
    float     xbuf[2][PG_HST_WINDOW][PG_HST_DIM]; /* feature vectors per window */
    uint8_t   xbad[2][PG_HST_WINDOW];             /* 1 = flagged, excluded    */
    uint32_t  xcur;             /* buffer being filled                    */
    uint32_t  recal_pos;        /* progress of incremental recalibration  */
    uint64_t  rng;
    uint8_t   anom_bits;        /* last 5 anomaly decisions             */
    uint8_t   anom_active;
    uint32_t  anom_calm;
    double    last_p, last_score;

    /* window aggregation */
    uint32_t win_n, win_miss, win_degr, win_anom;
    float    win_peak, win_sum, win_pmin;
    float    win_peak_cf;        /* counterfactual: as if running full work */

    /* forecasting */
    pg_rls_t  rls;
    pg_holt_t holt;
    float     fc_made[PG_HORIZON][PG_HORIZON]; /* fc_made[slot][h-1]       */
    uint32_t  fc_slot_valid[PG_HORIZON];
    float     res[PG_HORIZON][PG_RES_N];         /* signed residuals per h  */
    uint32_t  res_n[PG_HORIZON], res_pos[PG_HORIZON];
    uint64_t  windows;
    float     last_fc[PG_HORIZON], last_ub[PG_HORIZON];
    int       last_cross_h;     /* 0 = no crossing                     */

    /* counterfactual restore cost: optional work measured at the switch,
     * (recent normal exec) - (first degraded window exec), so interference
     * present on both sides of the switch cancels out */
    double    ewma_exec_normal;
    int       have_normal;
    double    restore_acc, restore_cost;
    uint32_t  restore_n;
    int       restore_locked;

    /* advice state machine */
    uint32_t  advice;
    uint32_t  calm_windows;
    uint64_t  advice_since_ns;

    /* dashboard trace */
    pg_trace_pt_t trace[PG_TRACE_N];
    uint32_t  trace_n, trace_pos;
} pg_model_t;

typedef struct {
    uint32_t events;          /* PG_EV_* bitmask                      */
    float    u;               /* response / deadline of this sample    */
    double   pvalue;
    int      cross_h;         /* windows until predicted crossing      */
    uint64_t lead_ns;         /* cross_h converted to time             */
    float    ub;              /* upper bound at the crossing horizon   */
} pg_update_t;

void pg_model_init(pg_model_t *m, uint64_t period_ns, uint64_t deadline_ns, uint64_t seed);
/* One sample in; bounded work out. */
void pg_model_update(pg_model_t *m, uint64_t release_ns, uint64_t start_ns,
                     uint64_t end_ns, uint32_t flags, pg_update_t *out);
double pg_model_restore_cost(const pg_model_t *m);

#endif
