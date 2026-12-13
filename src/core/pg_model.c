/*
 * PulseGuard model implementation. See pg_model.h.
 * Every function here runs in bounded time and never allocates.
 *
 * SPDX-License-Identifier: MIT
 */
#include "pg_model.h"
#include <math.h>
#include <string.h>

/* =========================== histogram =========================== */

void pg_hist_reset(pg_hist_t *h) { memset(h, 0, sizeof(*h)); }

int pg_hist_index(uint32_t us)
{
    if (us < PG_HIST_SUB) return (int)us;              /* exact for tiny values */
    int e = 31 - __builtin_clz(us);                    /* floor(log2(us)), >= 3 */
    int sub = (int)((us >> (e - 3)) & (PG_HIST_SUB - 1));
    int idx = (e - 2) * PG_HIST_SUB + sub;
    if (idx >= PG_HIST_N) idx = PG_HIST_N - 1;
    return idx;
}

/* inclusive upper edge of bucket idx (in us) */
uint32_t pg_hist_upper(int idx)
{
    if (idx < PG_HIST_SUB) return (uint32_t)idx;
    int e   = idx / PG_HIST_SUB + 2;
    int sub = idx % PG_HIST_SUB;
    uint64_t lo = ((uint64_t)(PG_HIST_SUB + sub)) << (e - 3);
    uint64_t hi = lo + (1ull << (e - 3)) - 1;
    return hi > 0xffffffffull ? 0xffffffffu : (uint32_t)hi;
}

void pg_hist_add(pg_hist_t *h, uint32_t us)
{
    h->b[pg_hist_index(us)]++;
    h->count++;
    h->sum_us += us;
    if (us > h->max_us) h->max_us = us;
}

uint32_t pg_hist_quantile(const pg_hist_t *h, double q)
{
    if (h->count == 0) return 0;
    if (q >= 1.0) return h->max_us;
    uint64_t rank = (uint64_t)ceil(q * (double)h->count);
    if (rank < 1) rank = 1;
    uint64_t acc = 0;
    for (int i = 0; i < PG_HIST_N; i++) {
        acc += h->b[i];
        if (acc >= rank) {
            uint32_t up = pg_hist_upper(i);
            return up < h->max_us ? up : h->max_us;
        }
    }
    return h->max_us;
}

/* =========================== Half-Space Trees =========================== */
/* Tan, Ting & Liu, "Fast Anomaly Detection for Streaming Data", IJCAI 2011. */

static uint64_t xs_next(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return *s = x;
}
static double xs_unit(uint64_t *s) { return (double)(xs_next(s) >> 11) * (1.0 / 9007199254740992.0); }

static void hst_build(pg_hst_tree_t *t, int node, int depth, float mn[], float mx[], uint64_t *rng)
{
    if (depth >= PG_HST_DEPTH) { t->dim[node] = 0; t->split[node] = 0.f; return; }
    int q = (int)(xs_next(rng) % PG_HST_DIM);
    float mid = 0.5f * (mn[q] + mx[q]);
    t->dim[node] = (uint8_t)q;
    t->split[node] = mid;
    float save = mx[q];
    mx[q] = mid;
    hst_build(t, 2 * node + 1, depth + 1, mn, mx, rng);
    mx[q] = save;
    save = mn[q];
    mn[q] = mid;
    hst_build(t, 2 * node + 2, depth + 1, mn, mx, rng);
    mn[q] = save;
}

void pg_hst_init(pg_hst_t *m, uint64_t seed)
{
    memset(m, 0, sizeof(*m));
    uint64_t rng = seed ? seed : 0x9E3779B97F4A7C15ull;
    for (int t = 0; t < PG_HST_TREES; t++) {
        float mn[PG_HST_DIM], mx[PG_HST_DIM];
        for (int d = 0; d < PG_HST_DIM; d++) {     /* random work space, features in [0,1] */
            double s = xs_unit(&rng);
            double r = 2.0 * (s > 1.0 - s ? s : 1.0 - s);
            mn[d] = (float)(s - r);
            mx[d] = (float)(s + r);
        }
        hst_build(&m->tree[t], 0, 0, mn, mx, &rng);
    }
}

int pg_hst_ready(const pg_hst_t *m) { return m->windows_done > 0; }

static double hst_score_mass(const pg_hst_t *m, const float x[PG_HST_DIM], int prev)
{
    const uint16_t size_limit = (uint16_t)(PG_HST_WINDOW / 10);
    double s = 0.0;
    for (int t = 0; t < PG_HST_TREES; t++) {
        const pg_hst_tree_t *tr = &m->tree[t];
        const uint16_t *mass = prev ? tr->rp : tr->r;
        int node = 0, depth = 0;
        for (;;) {
            if (depth >= PG_HST_DEPTH || mass[node] <= size_limit) {
                s += (double)mass[node] * (double)(1u << depth);
                break;
            }
            node = (x[tr->dim[node]] < tr->split[node]) ? 2 * node + 1 : 2 * node + 2;
            depth++;
        }
    }
    return s / (double)PG_HST_TREES;
}

double pg_hst_score(const pg_hst_t *m, const float x[PG_HST_DIM]) { return hst_score_mass(m, x, 0); }
double pg_hst_score_prev(const pg_hst_t *m, const float x[PG_HST_DIM]) { return hst_score_mass(m, x, 1); }

int pg_hst_update(pg_hst_t *m, const float x[PG_HST_DIM])
{
    for (int t = 0; t < PG_HST_TREES; t++) {
        pg_hst_tree_t *tr = &m->tree[t];
        int node = 0;
        for (int depth = 0; ; depth++) {
            tr->l[node]++;
            if (depth >= PG_HST_DEPTH) break;
            node = (x[tr->dim[node]] < tr->split[node]) ? 2 * node + 1 : 2 * node + 2;
        }
    }
    if (++m->n_in_window >= PG_HST_WINDOW) {
        for (int t = 0; t < PG_HST_TREES; t++) {
            memcpy(m->tree[t].rp, m->tree[t].r, sizeof(m->tree[t].r));
            memcpy(m->tree[t].r, m->tree[t].l, sizeof(m->tree[t].r));
            memset(m->tree[t].l, 0, sizeof(m->tree[t].l));
        }
        m->n_in_window = 0;
        m->windows_done++;
        return 1;
    }
    return 0;
}

/* =========================== conformal =========================== */

void pg_calib_push(pg_calib_t *c, float v)
{
    c->v[c->pos] = v;
    c->pos = (c->pos + 1) % PG_CAL_N;
    if (c->n < PG_CAL_N) c->n++;
}

double pg_calib_pvalue_low(const pg_calib_t *c, float s, double u)
{
    uint32_t lt = 0, eq = 0;
    for (uint32_t i = 0; i < c->n; i++) { lt += (c->v[i] < s); eq += (c->v[i] == s); }
    return ((double)lt + u * ((double)eq + 1.0)) / ((double)c->n + 1.0);
}

/* in-place quickselect on a small scratch copy */
static float select_kth(float *a, int n, int k)
{
    int lo = 0, hi = n - 1;
    while (lo < hi) {
        float pivot = a[(lo + hi) / 2];
        int i = lo, j = hi;
        while (i <= j) {
            while (a[i] < pivot) i++;
            while (a[j] > pivot) j--;
            if (i <= j) { float t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; }
        }
        if (k <= j) hi = j; else if (k >= i) lo = i; else break;
    }
    return a[k];
}

double pg_conformal_quantile(const float *v, uint32_t n, double alpha, double fallback)
{
    if (n < 8) return fallback;
    float tmp[PG_CAL_N > PG_RES_N ? PG_CAL_N : PG_RES_N];
    if (n > sizeof(tmp) / sizeof(tmp[0])) n = sizeof(tmp) / sizeof(tmp[0]);
    memcpy(tmp, v, n * sizeof(float));
    /* rank ceil((n+1)(1-alpha)); if it exceeds n the guarantee needs +inf: use max */
    double r = ceil(((double)n + 1.0) * (1.0 - alpha));
    int k = (int)r - 1;
    if (k >= (int)n) k = (int)n - 1;
    if (k < 0) k = 0;
    return select_kth(tmp, (int)n, k);
}

/* =========================== RLS AR(p) =========================== */

void pg_rls_init(pg_rls_t *r, double lambda, double delta)
{
    memset(r, 0, sizeof(*r));
    r->lambda = lambda;
    for (int i = 0; i < PG_RLS_K; i++) r->P[i][i] = delta;
}

static void rls_phi(const double hist[PG_RLS_P], double phi[PG_RLS_K])
{
    phi[0] = 1.0;
    for (int i = 0; i < PG_RLS_P; i++) phi[i + 1] = hist[i];
}

void pg_rls_update(pg_rls_t *r, double y)
{
    if (r->n >= PG_RLS_P) {
        double phi[PG_RLS_K], Pphi[PG_RLS_K];
        rls_phi(r->hist, phi);
        double denom = r->lambda;
        for (int i = 0; i < PG_RLS_K; i++) {
            Pphi[i] = 0.0;
            for (int j = 0; j < PG_RLS_K; j++) Pphi[i] += r->P[i][j] * phi[j];
            denom += phi[i] * Pphi[i];
        }
        double yhat = 0.0;
        for (int i = 0; i < PG_RLS_K; i++) yhat += r->theta[i] * phi[i];
        double err = y - yhat;
        for (int i = 0; i < PG_RLS_K; i++) r->theta[i] += Pphi[i] / denom * err;
        for (int i = 0; i < PG_RLS_K; i++)
            for (int j = 0; j < PG_RLS_K; j++)
                r->P[i][j] = (r->P[i][j] - Pphi[i] * Pphi[j] / denom) / r->lambda;
        /* keep P symmetric and bounded (numerical hygiene for long runs) */
        for (int i = 0; i < PG_RLS_K; i++) {
            for (int j = i + 1; j < PG_RLS_K; j++) {
                double a = 0.5 * (r->P[i][j] + r->P[j][i]);
                r->P[i][j] = r->P[j][i] = a;
            }
            if (r->P[i][i] > 1e6) {
                for (int j = 0; j < PG_RLS_K; j++) { r->P[i][j] *= 1e-3; r->P[j][i] *= 1e-3; }
            }
        }
    }
    for (int i = PG_RLS_P - 1; i > 0; i--) r->hist[i] = r->hist[i - 1];
    r->hist[0] = y;
    r->n++;
}

void pg_rls_forecast(const pg_rls_t *r, int h, double out[])
{
    double hist[PG_RLS_P];
    memcpy(hist, r->hist, sizeof(hist));
    for (int s = 0; s < h; s++) {
        double phi[PG_RLS_K], y = 0.0;
        rls_phi(hist, phi);
        if (r->n > PG_RLS_P + 2) {
            for (int i = 0; i < PG_RLS_K; i++) y += r->theta[i] * phi[i];
        } else {
            y = hist[0];
        }
        if (!isfinite(y)) y = hist[0];
        if (y < 0.0) y = 0.0;
        if (y > 10.0) y = 10.0;
        out[s] = y;
        for (int i = PG_RLS_P - 1; i > 0; i--) hist[i] = hist[i - 1];
        hist[0] = y;
    }
}

/* =========================== Holt =========================== */

void pg_holt_init(pg_holt_t *h, double alpha, double beta)
{
    memset(h, 0, sizeof(*h));
    h->alpha = alpha; h->beta = beta;
}

void pg_holt_update(pg_holt_t *h, double y)
{
    if (h->n == 0) { h->level = y; h->trend = 0.0; }
    else {
        double prev = h->level;
        h->level = h->alpha * y + (1.0 - h->alpha) * (h->level + h->trend);
        h->trend = h->beta * (h->level - prev) + (1.0 - h->beta) * h->trend;
    }
    h->n++;
}

double pg_holt_forecast(const pg_holt_t *h, int steps)
{
    double y = h->level + (double)steps * h->trend;
    return y < 0.0 ? 0.0 : y;
}

/* =========================== per-task model =========================== */

static float clip01(double v) { return v < 0.0 ? 0.f : (v > 1.0 ? 1.f : (float)v); }

void pg_model_init(pg_model_t *m, uint64_t period_ns, uint64_t deadline_ns, uint64_t seed)
{
    memset(m, 0, sizeof(*m));
    m->period_ns   = period_ns ? period_ns : 1000000ull;
    m->deadline_ns = deadline_ns ? deadline_ns : m->period_ns;
    m->alpha_anom  = 0.01;
    m->alpha_fc    = 0.05;
    m->trip_ratio  = 1.0;
    m->clear_ratio = 0.90;
    m->clear_windows = 12;
    m->last_p = 1.0;
    m->win_pmin = 1.0f;
    m->recal_pos = PG_HST_WINDOW;
    m->rng = (seed ^ 0xA5A5A5A5DEADBEEFull) | 1ull;
    pg_hst_init(&m->hst, seed);
    pg_rls_init(&m->rls, 0.97, 100.0);
    pg_holt_init(&m->holt, 0.35, 0.15);
}

double pg_model_restore_cost(const pg_model_t *m)
{
    return m->restore_locked ? m->restore_cost : 0.0;
}

static void close_window(pg_model_t *m, uint64_t t_end_ns, pg_update_t *out)
{
    /*
     * Counterfactual forecasting: the forecaster always models the load the
     * task WOULD see at full work (degraded samples get the learned restore
     * cost added back). Switching modes is therefore not mistaken for a
     * trend, which removes trip/clear flapping, and the clear decision asks
     * the right question: "would full work be safe now?"
     */
    double y = m->win_peak_cf;
    uint32_t slot = (uint32_t)(m->windows % PG_HORIZON);

    /* 1. score forecasts made h windows ago for "now" -> signed residuals */
    for (int h = 1; h <= PG_HORIZON; h++) {
        if (m->windows < (uint64_t)h) break;
        uint32_t s = (uint32_t)((m->windows - (uint64_t)h) % PG_HORIZON);
        if (!m->fc_slot_valid[s]) continue;
        float r = (float)(y - m->fc_made[s][h - 1]);
        int k = h - 1;
        m->res[k][m->res_pos[k]] = r;
        m->res_pos[k] = (m->res_pos[k] + 1) % PG_RES_N;
        if (m->res_n[k] < PG_RES_N) m->res_n[k]++;
    }

    /* 2. learn */
    pg_rls_update(&m->rls, y);
    pg_holt_update(&m->holt, y);

    /* 3. forecast the next PG_HORIZON windows (pessimistic ensemble) */
    double fr[PG_HORIZON];
    pg_rls_forecast(&m->rls, PG_HORIZON, fr);
    int cross = 0;
    float ub_max = 0.f, ub_cross = 0.f, ub_peak_all = 0.f;
    for (int h = 1; h <= PG_HORIZON; h++) {
        double f = fr[h - 1];
        double fh = pg_holt_forecast(&m->holt, h);
        if (fh > f) f = fh;
        double q = pg_conformal_quantile(m->res[h - 1], m->res_n[h - 1], m->alpha_fc,
                                         0.05 + 0.01 * h);
        if (q < 0.0) q = 0.0;
        double ub = f + q;
        m->last_fc[h - 1] = (float)f;
        m->last_ub[h - 1] = (float)ub;
        m->fc_made[slot][h - 1] = (float)f;
        if (ub > ub_max) ub_max = (float)ub;
        if (!cross && ub >= m->trip_ratio) { cross = h; ub_cross = (float)ub; }
    }
    ub_peak_all = ub_max;
    m->fc_slot_valid[slot] = 1;
    m->last_cross_h = cross;
    m->windows++;

    /* 4. advice state machine (only after a short warm-up) */
    int warm = m->windows > (uint64_t)(PG_RLS_P + 4);
    if (warm && cross && m->advice == 0) {
        m->advice = 1;
        m->calm_windows = 0;
        m->advice_since_ns = t_end_ns;
        m->predicted++;
        out->events |= PG_EV_PREDICT;
        out->cross_h = cross;
        out->lead_ns = (uint64_t)cross * PG_WIN_CYCLES * m->period_ns;
        out->ub = ub_cross;
    } else if (m->advice == 1) {
        /* forecasts are already counterfactual (full work), see top of function */
        if ((double)ub_peak_all < m->clear_ratio) m->calm_windows++;
        else m->calm_windows = 0;
        if (m->calm_windows >= m->clear_windows) {
            m->advice = 0;
            m->calm_windows = 0;
            m->restore_locked = 0;          /* re-measure on the next episode */
            m->restore_acc = 0.0;
            m->restore_n = 0;
            out->events |= PG_EV_CLEAR;
        }
    }

    /* 5. trace point for the dashboard */
    pg_trace_pt_t *tp = &m->trace[m->trace_pos];
    tp->t_end_ns   = t_end_ns;
    tp->peak_u     = m->win_peak;
    tp->mean_u     = m->win_n ? m->win_sum / (float)m->win_n : 0.f;
    tp->forecast_u = m->last_fc[0];
    tp->ub_max     = ub_max;
    tp->pvalue_min = m->win_pmin;
    tp->advice     = (uint8_t)m->advice;
    tp->misses     = (uint8_t)(m->win_miss > 255 ? 255 : m->win_miss);
    tp->degraded   = (uint8_t)(m->win_degr > 255 ? 255 : m->win_degr);
    tp->anom       = (uint8_t)(m->win_anom > 255 ? 255 : m->win_anom);
    m->trace_pos = (m->trace_pos + 1) % PG_TRACE_N;
    if (m->trace_n < PG_TRACE_N) m->trace_n++;

    m->win_n = m->win_miss = m->win_degr = m->win_anom = 0;
    m->win_peak = m->win_sum = m->win_peak_cf = 0.f;
    m->win_pmin = 1.0f;
    out->events |= PG_EV_WINDOW;
}

void pg_model_update(pg_model_t *m, uint64_t release_ns, uint64_t start_ns,
                     uint64_t end_ns, uint32_t flags, pg_update_t *out)
{
    memset(out, 0, sizeof(*out));
    const double D = (double)m->deadline_ns, T = (double)m->period_ns;
    uint64_t resp = end_ns > release_ns ? end_ns - release_ns : 0;
    uint64_t exec = end_ns > start_ns ? end_ns - start_ns : 0;
    uint64_t lat  = start_ns > release_ns ? start_ns - release_ns : 0;
    double u = (double)resp / D;
    double e = (double)exec / D;
    double j = (double)lat / T;
    int degraded = (flags & 0x1u) != 0;

    m->samples++;
    pg_hist_add(&m->hist, (uint32_t)(resp / 1000ull > 0xffffffffull ? 0xffffffffu : resp / 1000ull));
    out->u = (float)u;

    if (resp > m->deadline_ns) { m->misses++; m->win_miss++; out->events |= PG_EV_MISS; }
    if (degraded) { m->degraded_samples++; m->win_degr++; }

    /* learn what leaving degraded mode would cost (see restore_* fields) */
    if (!degraded) {
        m->ewma_exec_normal = m->have_normal ? 0.9 * m->ewma_exec_normal + 0.1 * e : e;
        m->have_normal = 1;
    } else if (!m->restore_locked && m->have_normal) {
        m->restore_acc += e;
        if (++m->restore_n >= PG_WIN_CYCLES) {
            double d = m->ewma_exec_normal - m->restore_acc / (double)m->restore_n;
            m->restore_cost = d > 0.0 ? d : 0.0;
            m->restore_locked = 1;
        }
    }

    /* ---- anomaly detection: HST score -> conformal p-value ---- */
    float x[PG_HST_DIM];
    x[0] = clip01(u / 2.0);
    x[1] = clip01(e / 2.0);
    x[2] = clip01(j * 4.0);
    x[3] = clip01(0.5 + ((double)u - (double)m->prev_u));
    m->prev_u = (float)u;

    /*
     * Split-conformal calibration. The test point is scored against the
     * reference mass of window k. Calibration scores come from the vectors
     * of window k-1, which did not build that reference (out-of-sample), and
     * are re-scored incrementally (8 per sample) right after each rotation,
     * so the work per sample stays bounded.
     */
    double p = 1.0;
    if (m->hst.windows_done >= 2 && m->calib.n >= 64) {
        /* until the new calibration is ready, score against the reference it belongs to */
        double s = m->recal_pos < PG_HST_WINDOW ? pg_hst_score_prev(&m->hst, x) : pg_hst_score(&m->hst, x);
        m->last_score = s;
        p = pg_calib_pvalue_low(&m->calib, (float)s, xs_unit(&m->rng));
    }
    m->last_p = p;
    out->pvalue = p;
    m->anom_bits = (uint8_t)(((m->anom_bits << 1) | (p < m->alpha_anom)) & 0x1f);
    int votes = __builtin_popcount(m->anom_bits);
    if (!m->anom_active && votes >= 3) {          /* 3 of the last 5 samples */
        m->anom_active = 1;
        m->anomalies++;
        out->events |= PG_EV_ANOMALY;
    } else if (m->anom_active) {
        /* an episode ends after 64 consecutive calm samples (refractory period) */
        m->anom_calm = votes ? 0 : m->anom_calm + 1;
        if (m->anom_calm >= 64) { m->anom_active = 0; m->anom_calm = 0; }
    }

    uint32_t slot = m->hst.n_in_window;
    memcpy(m->xbuf[m->xcur][slot], x, sizeof(x));
    m->xbad[m->xcur][slot] = (uint8_t)m->anom_active;   /* drop anomaly episodes only */
    if (pg_hst_update(&m->hst, x)) {
        m->xcur ^= 1u;                  /* xbuf[xcur^1] now holds window k-1 */
        m->recal_pos = m->hst.windows_done >= 2 ? 0 : PG_HST_WINDOW;
        memset(&m->calib_next, 0, sizeof(m->calib_next));
    }
    /* incremental recalibration: bounded 8 re-scores per sample */
    if (m->recal_pos < PG_HST_WINDOW) {
        uint32_t prev = m->xcur ^ 1u;
        for (int k = 0; k < 8 && m->recal_pos < PG_HST_WINDOW; k++, m->recal_pos++) {
            if (m->xbad[prev][m->recal_pos]) continue;
            pg_calib_push(&m->calib_next, (float)pg_hst_score(&m->hst, m->xbuf[prev][m->recal_pos]));
        }
        if (m->recal_pos >= PG_HST_WINDOW && m->calib_next.n >= 64) m->calib = m->calib_next;
    }

    /* ---- window aggregation + forecasting ---- */
    double u_cf = u;
    if (degraded) {
        double rc = m->restore_locked ? m->restore_cost
                  : (m->have_normal && m->ewma_exec_normal > e ? m->ewma_exec_normal - e : 0.0);
        u_cf += rc;
    }
    if ((float)u > m->win_peak) m->win_peak = (float)u;
    if ((float)u_cf > m->win_peak_cf) m->win_peak_cf = (float)u_cf;
    m->win_sum += (float)u;
    if ((float)p < m->win_pmin) m->win_pmin = (float)p;
    if (p < m->alpha_anom) m->win_anom++;
    if (++m->win_n >= PG_WIN_CYCLES) close_window(m, end_ns, out);

    m->prev_end_ns = end_ns;
}
