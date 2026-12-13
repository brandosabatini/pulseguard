/*
 * PulseGuard daemon core. See pgd_core.h.
 * SPDX-License-Identifier: MIT
 */
#include "pgd_core.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t default_clock(void) { return pg_now_ns(); }

const char *pgd_kind_name(pgi_kind_t k)
{
    switch (k) {
    case PGI_MISS:    return "deadline_miss";
    case PGI_PREDICT: return "predicted_miss";
    case PGI_ANOMALY: return "anomaly";
    case PGI_CLEAR:   return "advice_cleared";
    case PGI_ATTACH:  return "task_attached";
    case PGI_DETACH:  return "task_detached";
    }
    return "unknown";
}

int pgd_init(pgd_t *d, const char *shm_name)
{
    memset(d, 0, sizeof(*d));
    snprintf(d->shm_name, sizeof(d->shm_name), "%s", shm_name ? shm_name : PG_SHM_NAME_DEFAULT);
    d->clock_ns = default_clock;
    d->clock_name = "CLOCK_MONOTONIC";
    d->check_pids = 1;
    d->start_ns = pg_now_ns();

    shm_unlink(d->shm_name); /* stale region from a previous run */
    int fd = shm_open(d->shm_name, O_RDWR | O_CREAT | O_EXCL, 0666);
    if (fd < 0) return -1;
    fchmod(fd, 0666);
    if (ftruncate(fd, (off_t)sizeof(pg_region_t)) != 0) { close(fd); shm_unlink(d->shm_name); return -1; }
    void *p = mmap(NULL, sizeof(pg_region_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { shm_unlink(d->shm_name); return -1; }
    d->region = (pg_region_t *)p;
    memset(d->region, 0, sizeof(pg_region_t));
    d->region->nslots = PG_MAX_TASKS;
    d->region->ring_cap = PG_RING_CAP;
    d->region->version = PG_VERSION;
    atomic_store(&d->region->daemon_pid, (uint32_t)getpid());
    atomic_store(&d->region->daemon_heartbeat_ns, pg_now_ns());
    atomic_thread_fence(memory_order_release);
    d->region->magic = PG_MAGIC;   /* publish last */
    d->owns_shm = 1;
    return 0;
}

void pgd_close(pgd_t *d)
{
    if (d->region) {
        d->region->magic = 0;
        munmap(d->region, sizeof(pg_region_t));
        d->region = NULL;
    }
    if (d->owns_shm) shm_unlink(d->shm_name);
}

static void add_incident(pgd_t *d, int task, pgi_kind_t kind, const pg_update_t *u,
                         uint64_t t_ns, uint64_t detect_ns)
{
    pgd_incident_t *in = &d->inc[d->inc_pos];
    memset(in, 0, sizeof(*in));
    in->t_ns = t_ns;
    in->id = ++d->inc_seq;
    in->task = task;
    snprintf(in->name, sizeof(in->name), "%s", d->region->slots[task].name);
    in->kind = kind;
    in->detect_ns = detect_ns;
    if (u) {
        in->u = u->u;
        in->ub = u->ub;
        in->pvalue = u->pvalue;
        in->lead_ns = u->lead_ns;
    }
    d->inc_pos = (d->inc_pos + 1) % PGD_INCIDENTS;
    if (d->inc_n < PGD_INCIDENTS) d->inc_n++;
    if (d->on_incident) d->on_incident(d->cb_ctx, in);
}

static void publish_advice(pg_slot_t *s, uint32_t advice)
{
    if (atomic_load_explicit(&s->advice, memory_order_relaxed) != advice) {
        atomic_store_explicit(&s->advice, advice, memory_order_release);
        atomic_fetch_add_explicit(&s->advice_seq, 1, memory_order_relaxed);
    }
}

uint64_t pgd_tick(pgd_t *d)
{
    uint64_t t0 = d->clock_ns();
    uint64_t processed = 0;
    pg_region_t *R = d->region;
    atomic_store_explicit(&R->daemon_heartbeat_ns, pg_now_ns(), memory_order_relaxed);

    for (int i = 0; i < PG_MAX_TASKS; i++) {
        pg_slot_t *s = &R->slots[i];
        uint32_t st = atomic_load_explicit(&s->state, memory_order_acquire);
        if (st != PG_SLOT_ACTIVE) {
            /* keep a finished task's statistics visible until its slot is reused */
            if (d->live[i] == 1) { d->live[i] = 2; add_incident(d, i, PGI_DETACH, NULL, pg_now_ns(), 0); }
            continue;
        }
        uint32_t gen = atomic_load_explicit(&s->generation, memory_order_acquire);
        if (d->live[i] != 1 || gen != d->gen_seen[i]) {
            pg_model_init(&d->model[i], s->period_ns, s->deadline_ns, 0x5EED0000ull + (uint64_t)i);
            d->gen_seen[i] = gen;
            d->live[i] = 1;
            d->tail[i] = atomic_load_explicit(&s->ring.tail, memory_order_acquire);
            d->last_miss[i] = 0;
            add_incident(d, i, PGI_ATTACH, NULL, pg_now_ns(), 0);
        }
        /* reap slots whose owner died without detaching */
        if (d->check_pids && s->pid && kill((pid_t)s->pid, 0) != 0 && errno == ESRCH) {
            publish_advice(s, PG_ADVICE_NORMAL);
            atomic_store_explicit(&s->state, PG_SLOT_FREE, memory_order_release);
            d->live[i] = 2;
            add_incident(d, i, PGI_DETACH, NULL, pg_now_ns(), 0);
            continue;
        }

        pg_ring_t *r = &s->ring;
        uint64_t head = atomic_load_explicit(&r->head, memory_order_acquire);
        uint64_t tail = d->tail[i];
        if (head - tail > PG_RING_CAP) tail = head - PG_RING_CAP; /* producer lapped us */
        pg_model_t *m = &d->model[i];
        for (; tail != head; tail++) {
            pg_sample_t smp = r->buf[tail & (PG_RING_CAP - 1u)];
            pg_update_t up;
            uint64_t c0 = d->clock_ns();
            pg_model_update(m, smp.release_ns, smp.start_ns, smp.end_ns, smp.flags, &up);
            uint64_t dt = d->clock_ns() - c0;
            pg_hist_add(&d->update_ns_hist, (uint32_t)(dt > 0xffffffffull ? 0xffffffffu : dt));
            if (dt > d->update_ns_max) d->update_ns_max = dt;
            processed++;

            if (up.events & PG_EV_PREDICT) {
                publish_advice(s, PG_ADVICE_DEGRADE);          /* zero-syscall path */
                add_incident(d, i, PGI_PREDICT, &up, smp.end_ns, dt);
            }
            if (up.events & PG_EV_CLEAR) {
                publish_advice(s, PG_ADVICE_NORMAL);
                add_incident(d, i, PGI_CLEAR, &up, smp.end_ns, dt);
            }
            /* one incident per burst of misses (the counter has every miss) */
            if (up.events & PG_EV_MISS) {
                if (m->samples - d->last_miss[i] > 64 || d->last_miss[i] == 0)
                    add_incident(d, i, PGI_MISS, &up, smp.end_ns, dt);
                d->last_miss[i] = m->samples;
            }
            if (up.events & PG_EV_ANOMALY) add_incident(d, i, PGI_ANOMALY, &up, smp.end_ns, dt);
        }
        d->tail[i] = tail;
        atomic_store_explicit(&r->tail, tail, memory_order_release);
    }
    d->ticks++;
    d->samples_total += processed;
    uint64_t tt = d->clock_ns() - t0;
    if (tt > d->tick_ns_max) d->tick_ns_max = tt;
    return processed;
}

/* ------------------------------ rendering ------------------------------ */

typedef struct { char *b; size_t cap, len; } sb_t;

static void sb_printf(sb_t *s, const char *fmt, ...)
{
    if (s->len + 1 >= s->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s->b + s->len, s->cap - s->len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    s->len += (size_t)n;
    if (s->len >= s->cap) s->len = s->cap - 1;
}

static void sb_jstr(sb_t *s, const char *str)
{
    sb_printf(s, "\"");
    for (; *str; str++) {
        unsigned char c = (unsigned char)*str;
        if (c == '"' || c == '\\') sb_printf(s, "\\%c", c);
        else if (c < 0x20) sb_printf(s, "\\u%04x", c);
        else sb_printf(s, "%c", c);
    }
    sb_printf(s, "\"");
}

static double us_to_s(uint32_t us) { return (double)us / 1e6; }

static void render_metrics(pgd_t *d, sb_t *s)
{
    pg_region_t *R = d->region;
    sb_printf(s, "# HELP pulseguard_up 1 while the daemon is running.\n# TYPE pulseguard_up gauge\npulseguard_up 1\n");
    sb_printf(s, "# HELP pulseguard_info Build and clock information.\n# TYPE pulseguard_info gauge\n");
    sb_printf(s, "pulseguard_info{version=\"%u\",clock=\"%s\"} 1\n", PG_VERSION, d->clock_name);

    static const struct { const char *n, *h, *t; } fams[] = {
        {"pulseguard_samples_total", "Cycles observed.", "counter"},
        {"pulseguard_deadline_misses_total", "Cycles whose response time exceeded the deadline.", "counter"},
        {"pulseguard_predicted_misses_total", "Forecasts that crossed the deadline and triggered degrade advice.", "counter"},
        {"pulseguard_anomalies_total", "Conformal anomaly episodes (p < alpha in 3 of 5 cycles).", "counter"},
        {"pulseguard_degraded_cycles_total", "Cycles the task ran in degraded mode.", "counter"},
        {"pulseguard_dropped_samples_total", "Samples lost because the ring was full.", "counter"},
        {"pulseguard_advice", "Current advice: 0 normal, 1 degrade.", "gauge"},
        {"pulseguard_response_seconds", "Response time (release to completion) quantiles.", "summary"},
        {"pulseguard_forecast_upper_ratio", "Conformal upper bound of peak response/deadline per horizon window.", "gauge"},
        {"pulseguard_anomaly_pvalue", "Latest conformal anomaly p-value.", "gauge"},
        {"pulseguard_restore_cost_ratio", "Learned cost of leaving degraded mode, as a fraction of the deadline.", "gauge"},
        {"pulseguard_deadline_seconds", "Configured relative deadline.", "gauge"},
    };
    for (size_t f = 0; f < sizeof(fams) / sizeof(fams[0]); f++) {
        sb_printf(s, "# HELP %s %s\n# TYPE %s %s\n", fams[f].n, fams[f].h, fams[f].n, fams[f].t);
        for (int i = 0; i < PG_MAX_TASKS; i++) {
            if (!d->live[i]) continue;
            pg_slot_t *sl = &R->slots[i];
            pg_model_t *m = &d->model[i];
            const char *nm = sl->name;
            switch (f) {
            case 0: sb_printf(s, "%s{task=\"%s\"} %llu\n", fams[f].n, nm, (unsigned long long)m->samples); break;
            case 1: sb_printf(s, "%s{task=\"%s\"} %llu\n", fams[f].n, nm, (unsigned long long)m->misses); break;
            case 2: sb_printf(s, "%s{task=\"%s\"} %llu\n", fams[f].n, nm, (unsigned long long)m->predicted); break;
            case 3: sb_printf(s, "%s{task=\"%s\"} %llu\n", fams[f].n, nm, (unsigned long long)m->anomalies); break;
            case 4: sb_printf(s, "%s{task=\"%s\"} %llu\n", fams[f].n, nm, (unsigned long long)m->degraded_samples); break;
            case 5: sb_printf(s, "%s{task=\"%s\"} %llu\n", fams[f].n, nm,
                              (unsigned long long)atomic_load(&sl->dropped)); break;
            case 6: sb_printf(s, "%s{task=\"%s\"} %u\n", fams[f].n, nm, m->advice); break;
            case 7: {
                static const double qs[] = {0.5, 0.9, 0.99, 0.999};
                for (int k = 0; k < 4; k++)
                    sb_printf(s, "%s{task=\"%s\",quantile=\"%g\"} %.6f\n", fams[f].n, nm, qs[k],
                              us_to_s(pg_hist_quantile(&m->hist, qs[k])));
                sb_printf(s, "%s_sum{task=\"%s\"} %.6f\n%s_count{task=\"%s\"} %llu\n", fams[f].n, nm,
                          (double)m->hist.sum_us / 1e6, fams[f].n, nm, (unsigned long long)m->hist.count);
                break;
            }
            case 8:
                for (int h = 1; h <= PG_HORIZON; h *= 2)
                    sb_printf(s, "%s{task=\"%s\",horizon_ms=\"%.0f\"} %.4f\n", fams[f].n, nm,
                              (double)h * PG_WIN_CYCLES * (double)m->period_ns / 1e6, m->last_ub[h - 1]);
                break;
            case 9:  sb_printf(s, "%s{task=\"%s\"} %.5f\n", fams[f].n, nm, m->last_p); break;
            case 10: sb_printf(s, "%s{task=\"%s\"} %.4f\n", fams[f].n, nm, pg_model_restore_cost(m)); break;
            case 11: sb_printf(s, "%s{task=\"%s\"} %.6f\n", fams[f].n, nm, (double)m->deadline_ns / 1e9); break;
            }
        }
    }
    sb_printf(s, "# HELP pulseguard_model_update_seconds Cost of one model update inside the daemon (self-measured).\n");
    sb_printf(s, "# TYPE pulseguard_model_update_seconds summary\n");
    static const double qs2[] = {0.5, 0.99, 0.999};
    for (int k = 0; k < 3; k++)
        sb_printf(s, "pulseguard_model_update_seconds{quantile=\"%g\"} %.9f\n", qs2[k],
                  (double)pg_hist_quantile(&d->update_ns_hist, qs2[k]) / 1e9);
    sb_printf(s, "pulseguard_model_update_seconds_max %.9f\n", (double)d->update_ns_max / 1e9);
    sb_printf(s, "pulseguard_model_update_seconds_count %llu\n", (unsigned long long)d->update_ns_hist.count);
    sb_printf(s, "# HELP pulseguard_daemon_ticks_total Daemon scheduling ticks.\n# TYPE pulseguard_daemon_ticks_total counter\n");
    sb_printf(s, "pulseguard_daemon_ticks_total %llu\n", (unsigned long long)d->ticks);
    sb_printf(s, "# HELP pulseguard_incidents_total Incidents recorded.\n# TYPE pulseguard_incidents_total counter\n");
    sb_printf(s, "pulseguard_incidents_total %llu\n", (unsigned long long)d->inc_seq);
}

static void render_status(pgd_t *d, sb_t *s)
{
    uint64_t now = pg_now_ns();
    sb_printf(s, "PulseGuard v%u  uptime %.1fs  ticks %llu  samples %llu  model update p99 %u ns (max %llu ns, %s)\n",
              PG_VERSION, (double)(now - d->start_ns) / 1e9, (unsigned long long)d->ticks,
              (unsigned long long)d->samples_total, pg_hist_quantile(&d->update_ns_hist, 0.99),
              (unsigned long long)d->update_ns_max, d->clock_name);
    sb_printf(s, "%-3s %-16s %8s %8s %9s %9s %9s %7s %7s %6s %7s %-8s\n", "id", "task", "period", "deadline",
              "p50", "p99", "max", "misses", "predict", "anom", "pvalue", "advice");
    for (int i = 0; i < PG_MAX_TASKS; i++) {
        if (!d->live[i]) continue;
        pg_slot_t *sl = &d->region->slots[i];
        pg_model_t *m = &d->model[i];
        sb_printf(s, "%-3d %-16.16s %6.2fms %6.2fms %7.1fus %7.1fus %7.1fus %7llu %7llu %6llu %7.4f %-8s\n", i,
                  sl->name, (double)m->period_ns / 1e6, (double)m->deadline_ns / 1e6,
                  (double)pg_hist_quantile(&m->hist, 0.5), (double)pg_hist_quantile(&m->hist, 0.99),
                  (double)m->hist.max_us, (unsigned long long)m->misses, (unsigned long long)m->predicted,
                  (unsigned long long)m->anomalies, m->last_p, m->advice ? "DEGRADE" : "normal");
        sb_printf(s, "    forecast ub (next %d windows of %d cycles):", PG_HORIZON, PG_WIN_CYCLES);
        for (int h = 0; h < PG_HORIZON; h++) sb_printf(s, " %.2f", m->last_ub[h]);
        sb_printf(s, "  restore cost %.2f\n", pg_model_restore_cost(m));
    }
}

static void render_incident_json(sb_t *s, const pgd_incident_t *in, uint64_t base)
{
    sb_printf(s, "{\"id\":%llu,\"t_ms\":%.3f,\"task\":", (unsigned long long)in->id,
              (double)(in->t_ns > base ? in->t_ns - base : 0) / 1e6);
    sb_jstr(s, in->name);
    sb_printf(s, ",\"kind\":\"%s\",\"u\":%.4f,\"ub\":%.4f,\"pvalue\":%.5f,\"lead_ms\":%.2f,\"detect_ns\":%llu,"
              "\"mono_ns\":%llu}",
              pgd_kind_name(in->kind), in->u, in->ub, in->pvalue, (double)in->lead_ns / 1e6,
              (unsigned long long)in->detect_ns, (unsigned long long)in->t_ns);
}

static void render_incidents(pgd_t *d, sb_t *s)
{
    uint32_t n = d->inc_n;
    uint32_t start = (d->inc_pos + PGD_INCIDENTS - n) % PGD_INCIDENTS;
    for (uint32_t k = 0; k < n; k++) {
        render_incident_json(s, &d->inc[(start + k) % PGD_INCIDENTS], d->start_ns);
        sb_printf(s, "\n");
    }
}

static void render_trace(pgd_t *d, sb_t *s)
{
    uint64_t now = pg_now_ns();
    sb_printf(s, "{\"version\":%u,\"now_ms\":%.3f,\"win_cycles\":%d,\"horizon\":%d,", PG_VERSION,
              (double)(now - d->start_ns) / 1e6, PG_WIN_CYCLES, PG_HORIZON);
    sb_printf(s, "\"self\":{\"update_ns_p50\":%u,\"update_ns_p99\":%u,\"update_ns_max\":%llu,\"tick_ns_max\":%llu,"
              "\"samples\":%llu,\"clock\":\"%s\"},\"tasks\":[",
              pg_hist_quantile(&d->update_ns_hist, 0.5), pg_hist_quantile(&d->update_ns_hist, 0.99),
              (unsigned long long)d->update_ns_max, (unsigned long long)d->tick_ns_max,
              (unsigned long long)d->samples_total, d->clock_name);
    int first = 1;
    for (int i = 0; i < PG_MAX_TASKS; i++) {
        if (!d->live[i]) continue;
        pg_slot_t *sl = &d->region->slots[i];
        pg_model_t *m = &d->model[i];
        sb_printf(s, "%s{\"id\":%d,\"name\":", first ? "" : ",", i);
        first = 0;
        sb_jstr(s, sl->name);
        sb_printf(s, ",\"state\":\"%s\"", d->live[i] == 1 ? "running" : "finished");
        sb_printf(s, ",\"period_ms\":%.4f,\"deadline_ms\":%.4f,\"advice\":%u,\"samples\":%llu,\"misses\":%llu,"
                  "\"predicted\":%llu,\"anomalies\":%llu,\"degraded\":%llu,\"p50_us\":%u,\"p99_us\":%u,"
                  "\"p999_us\":%u,\"max_us\":%u,\"pvalue\":%.5f,\"restore_cost\":%.4f,\"forecast\":[",
                  (double)m->period_ns / 1e6, (double)m->deadline_ns / 1e6, m->advice,
                  (unsigned long long)m->samples, (unsigned long long)m->misses,
                  (unsigned long long)m->predicted, (unsigned long long)m->anomalies,
                  (unsigned long long)m->degraded_samples, pg_hist_quantile(&m->hist, 0.5),
                  pg_hist_quantile(&m->hist, 0.99), pg_hist_quantile(&m->hist, 0.999), m->hist.max_us,
                  m->last_p, pg_model_restore_cost(m));
        for (int h = 0; h < PG_HORIZON; h++)
            sb_printf(s, "%s[%.4f,%.4f]", h ? "," : "", m->last_fc[h], m->last_ub[h]);
        sb_printf(s, "],\"trace\":[");
        uint32_t n = m->trace_n < PGD_TRACE_OUT ? m->trace_n : PGD_TRACE_OUT;
        uint32_t start = (m->trace_pos + PG_TRACE_N - n) % PG_TRACE_N;
        for (uint32_t k = 0; k < n; k++) {
            const pg_trace_pt_t *p = &m->trace[(start + k) % PG_TRACE_N];
            sb_printf(s, "%s[%.2f,%.4f,%.4f,%.4f,%.4f,%.4f,%u,%u,%u,%u]", k ? "," : "",
                      (double)(p->t_end_ns > d->start_ns ? p->t_end_ns - d->start_ns : 0) / 1e6, p->peak_u,
                      p->mean_u, p->forecast_u, p->ub_max, p->pvalue_min, p->advice, p->misses, p->degraded, p->anom);
        }
        sb_printf(s, "]}");
    }
    sb_printf(s, "],\"incidents\":[");
    uint32_t n = d->inc_n < 60 ? d->inc_n : 60;
    uint32_t start = (d->inc_pos + PGD_INCIDENTS - n) % PGD_INCIDENTS;
    for (uint32_t k = 0; k < n; k++) {
        if (k) sb_printf(s, ",");
        render_incident_json(s, &d->inc[(start + k) % PGD_INCIDENTS], d->start_ns);
    }
    sb_printf(s, "]}\n");
}

size_t pgd_render(pgd_t *d, int view, char *buf, size_t cap)
{
    if (!buf || cap == 0) return 0;
    sb_t s = { buf, cap, 0 };
    buf[0] = '\0';
    switch (view) {
    case PGD_VIEW_METRICS:   render_metrics(d, &s); break;
    case PGD_VIEW_STATUS:    render_status(d, &s); break;
    case PGD_VIEW_INCIDENTS: render_incidents(d, &s); break;
    case PGD_VIEW_TRACE:     render_trace(d, &s); break;
    default: break;
    }
    return s.len;
}
