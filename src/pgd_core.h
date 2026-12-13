/*
 * PulseGuard daemon core: OS-independent part of pulseguardd.
 * Owns the shared region, drains the per-task rings, runs the models,
 * publishes advice, keeps incidents and renders the exported views.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PGD_CORE_H
#define PGD_CORE_H

#include "pulseguard.h"
#include "core/pg_model.h"

#define PGD_INCIDENTS   256
#define PGD_TRACE_OUT   300

enum { PGD_VIEW_METRICS = 0, PGD_VIEW_STATUS, PGD_VIEW_INCIDENTS, PGD_VIEW_TRACE, PGD_VIEW_COUNT };

/* PGI_MISS is recorded once per burst (first miss after 64 clean cycles) */
typedef enum { PGI_MISS = 1, PGI_PREDICT, PGI_ANOMALY, PGI_CLEAR, PGI_ATTACH, PGI_DETACH } pgi_kind_t;

typedef struct {
    uint64_t   t_ns;
    uint64_t   id;
    int        task;
    char       name[PG_NAME_LEN];
    pgi_kind_t kind;
    float      u;
    float      ub;
    double     pvalue;
    uint64_t   lead_ns;
    uint64_t   detect_ns;   /* time spent inside the model when it fired */
} pgd_incident_t;

typedef void (*pgd_incident_cb)(void *ctx, const pgd_incident_t *inc);

typedef struct {
    pg_region_t *region;
    char         shm_name[64];
    int          owns_shm;
    uint64_t     start_ns;
    pg_model_t   model[PG_MAX_TASKS];
    uint32_t     gen_seen[PG_MAX_TASKS];
    int          live[PG_MAX_TASKS];        /* 0 never, 1 running, 2 finished (kept for display) */
    uint64_t     tail[PG_MAX_TASKS];
    uint64_t     last_miss[PG_MAX_TASKS];   /* sample index of the last miss */

    pgd_incident_t inc[PGD_INCIDENTS];
    uint32_t     inc_n, inc_pos;
    uint64_t     inc_seq;
    pgd_incident_cb on_incident;
    void        *cb_ctx;

    /* self-observation: the watchdog watches itself */
    pg_hist_t    update_ns_hist;   /* per-sample model cost, in ns (stored as "us" units) */
    uint64_t     update_ns_max;
    uint64_t     ticks, samples_total;
    uint64_t     tick_ns_max;
    uint64_t   (*clock_ns)(void);  /* high-resolution clock for self-timing */
    const char  *clock_name;
    int          check_pids;
} pgd_t;

int  pgd_init(pgd_t *d, const char *shm_name);
void pgd_close(pgd_t *d);
/* Drain all rings and run the models. Returns number of samples processed. */
uint64_t pgd_tick(pgd_t *d);
/* Render a view into buf; returns bytes written (truncated safely at cap). */
size_t pgd_render(pgd_t *d, int view, char *buf, size_t cap);
const char *pgd_kind_name(pgi_kind_t k);

#endif
