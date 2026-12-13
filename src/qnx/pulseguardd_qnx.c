/*
 * pulseguardd for QNX 8.0: a resource manager.
 *
 *   /dev/pulseguard/metrics    Prometheus text exposition (cat it, or scrape via pg_exporter)
 *   /dev/pulseguard/status     human-readable table
 *   /dev/pulseguard/incidents  JSON lines
 *   /dev/pulseguard/trace      JSON for the dashboard
 *   /dev/pulseguard/ctl        _IO_MSG interface: subscribe to incident pulses
 *
 * One single-threaded dispatch loop handles everything, so the analysis tick
 * (a timer pulse attached with pulse_attach) and client reads never race.
 * Incidents are pushed to subscribers with MsgDeliverEvent() as pulses.
 * The model's own cost is measured with ClockCycles().
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/syspage.h>

#include "pgd_core.h"
#include "daemon_opts.h"
#include "pulseguard_qnx.h"

#define VIEW_CTL     PGD_VIEW_COUNT
#define NODE_COUNT   (PGD_VIEW_COUNT + 1)
#define SNAP_MAX     64
#define SUB_MAX      32
#define RENDER_CAP   (512 * 1024)

typedef struct {
    iofunc_attr_t attr;          /* must be first: ocb->attr points here */
    int           view;
    const char   *name;
} pg_node_t;

typedef struct { iofunc_ocb_t *ocb; char *buf; size_t len; } snap_t;

typedef struct {
    int             used;
    iofunc_ocb_t   *ocb;
    int             rcvid;
    uint32_t        kinds;
    int32_t         task;
    struct sigevent event;
} sub_t;

static pgd_t      g_d;
static pgd_opts_t g_o;
static pg_node_t  g_nodes[NODE_COUNT];
static snap_t     g_snaps[SNAP_MAX];
static sub_t      g_subs[SUB_MAX];
static char       g_render[RENDER_CAP];
static double     g_ns_per_cycle;
static uint64_t   g_deadline_ns;

static resmgr_connect_funcs_t g_cfuncs;
static resmgr_io_funcs_t      g_iofuncs;

static const char *const g_help =
    "PulseGuard control node.\n"
    "Send a pg_subscribe_msg_t (see include/pulseguard_qnx.h) with MsgSend()\n"
    "to receive incident pulses via MsgDeliverEvent().\n";

/* ---------- ClockCycles-based self-timing ---------- */
static uint64_t qnx_clock_ns(void)
{
    return (uint64_t)((double)ClockCycles() * g_ns_per_cycle);
}

/* ---------- snapshots: a reader always sees one consistent rendering ---------- */
static snap_t *snap_find(iofunc_ocb_t *ocb, int create)
{
    for (int i = 0; i < SNAP_MAX; i++)
        if (g_snaps[i].ocb == ocb) return &g_snaps[i];
    if (!create) return NULL;
    for (int i = 0; i < SNAP_MAX; i++)
        if (g_snaps[i].ocb == NULL) { g_snaps[i].ocb = ocb; return &g_snaps[i]; }
    return NULL;
}

static void snap_drop(iofunc_ocb_t *ocb)
{
    snap_t *s = snap_find(ocb, 0);
    if (s) { free(s->buf); memset(s, 0, sizeof(*s)); }
}

static int pg_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int rc = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (rc != EOK) return rc;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    pg_node_t *node = (pg_node_t *)ocb->attr;
    size_t want = _IO_READ_GET_NBYTES(msg);

    snap_t *s = snap_find(ocb, 1);
    if (s == NULL) return EAGAIN;
    if (ocb->offset == 0 || s->buf == NULL) {
        size_t n;
        if (node->view == VIEW_CTL) {
            n = strlen(g_help);
            memcpy(g_render, g_help, n);
        } else {
            n = pgd_render(&g_d, node->view, g_render, sizeof(g_render));
        }
        char *b = realloc(s->buf, n ? n : 1);
        if (b == NULL) return ENOMEM;
        memcpy(b, g_render, n);
        s->buf = b;
        s->len = n;
        ocb->offset = 0;
    }
    size_t off = (size_t)ocb->offset;
    size_t left = off < s->len ? s->len - off : 0;
    size_t n = left < want ? left : want;
    if (n == 0) { _IO_SET_READ_NBYTES(ctp, 0); return EOK; }
    ocb->offset += (off_t)n;
    ocb->attr->flags |= IOFUNC_ATTR_ATIME;
    _IO_SET_READ_NBYTES(ctp, n);
    return _RESMGR_PTR(ctp, s->buf + off, n);
}

/* ---------- _IO_MSG: subscribe to incident pulses ---------- */
static int pg_msg(resmgr_context_t *ctp, io_msg_t *msg, iofunc_ocb_t *ocb)
{
    if (msg->i.mgrid != PG_IOMGR) return ENOSYS;
    if (ctp->offset != 0) return EBADMSG;
    pg_node_t *node = (pg_node_t *)ocb->attr;
    if (node->view != VIEW_CTL) return ENXIO;
    if (ctp->size < sizeof(pg_subscribe_msg_t)) return EBADMSG;
    pg_subscribe_msg_t *sm = (pg_subscribe_msg_t *)(void *)msg;

    if (sm->hdr.subtype == PG_MSG_UNSUBSCRIBE) {
        for (int i = 0; i < SUB_MAX; i++)
            if (g_subs[i].used && g_subs[i].ocb == ocb) memset(&g_subs[i], 0, sizeof(g_subs[i]));
        return EOK;
    }
    if (sm->hdr.subtype != PG_MSG_SUBSCRIBE) return EINVAL;
    for (int i = 0; i < SUB_MAX; i++) {
        if (g_subs[i].used) continue;
        g_subs[i].used = 1;
        g_subs[i].ocb = ocb;
        g_subs[i].rcvid = ctp->rcvid;
        g_subs[i].kinds = sm->kinds ? sm->kinds : 0xffffffffu;
        g_subs[i].task = sm->task;
        g_subs[i].event = sm->event;
        if (g_o.verbose) printf("pulseguardd: subscriber rcvid=%ld kinds=0x%x task=%d\n",
                                (long)ctp->rcvid, g_subs[i].kinds, sm->task);
        return EOK;
    }
    return ENOSPC;
}

static int pg_close_ocb(resmgr_context_t *ctp, void *reserved, iofunc_ocb_t *ocb)
{
    snap_drop(ocb);
    for (int i = 0; i < SUB_MAX; i++)
        if (g_subs[i].used && g_subs[i].ocb == ocb) memset(&g_subs[i], 0, sizeof(g_subs[i]));
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

/* ---------- incidents -> pulses ---------- */
static void on_incident(void *ctx, const pgd_incident_t *in)
{
    (void)ctx;
    for (int i = 0; i < SUB_MAX; i++) {
        sub_t *s = &g_subs[i];
        if (!s->used) continue;
        if (!(s->kinds & (1u << in->kind))) continue;
        if (s->task >= 0 && s->task != in->task) continue;
        s->event.sigev_value.sival_int = (int)(((unsigned)in->kind << 8) | ((unsigned)in->task & 0xffu));
        if (MsgDeliverEvent(s->rcvid, &s->event) == -1) {
            if (g_o.verbose) perror("MsgDeliverEvent");
            if (errno == ESRCH || errno == EBADF) memset(s, 0, sizeof(*s));
        }
    }
    if (g_o.verbose && in->kind != PGI_ATTACH && in->kind != PGI_DETACH)
        printf("pulseguardd: %-15s task=%-12s u=%.3f ub=%.3f lead=%.1fms p=%.4f\n",
               pgd_kind_name(in->kind), in->name, in->u, in->ub, (double)in->lead_ns / 1e6, in->pvalue);
    else if (g_o.verbose)
        printf("pulseguardd: %s %s\n", pgd_kind_name(in->kind), in->name);
}

/* ---------- analysis tick, driven by a timer pulse ---------- */
static int tick_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    pgd_tick(&g_d);
    if (g_deadline_ns && pg_now_ns() >= g_deadline_ns) {
        pgd_close(&g_d);
        exit(EXIT_SUCCESS);
    }
    return 0;
}

static void on_signal(int sig)
{
    (void)sig;
    pgd_close(&g_d);
    _exit(EXIT_SUCCESS);
}

int main(int argc, char **argv)
{
    if (pgd_parse(&g_o, argc, argv, "/dev/pulseguard") != 0) return EXIT_FAILURE;

    g_ns_per_cycle = 1e9 / (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;

    if (pgd_init(&g_d, g_o.shm) != 0) { perror("pulseguardd: shm"); return EXIT_FAILURE; }
    g_d.clock_ns = qnx_clock_ns;
    g_d.clock_name = "ClockCycles";
    g_d.on_incident = on_incident;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    dispatch_t *dpp = dispatch_create_channel(-1, DISPATCH_FLAG_NOLOCK);
    if (dpp == NULL) { perror("dispatch_create_channel"); return EXIT_FAILURE; }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_cfuncs, _RESMGR_IO_NFUNCS, &g_iofuncs);
    g_iofuncs.read = pg_read;
    g_iofuncs.msg = pg_msg;
    g_iofuncs.close_ocb = pg_close_ocb;

    static const char *const names[NODE_COUNT] = { "metrics", "status", "incidents", "trace", "ctl" };
    for (int v = 0; v < NODE_COUNT; v++) {
        char path[256];
        snprintf(path, sizeof(path), "%s/%s", g_o.mount, names[v]);
        iofunc_attr_init(&g_nodes[v].attr, S_IFREG | (v == VIEW_CTL ? 0666 : 0444), NULL, NULL);
        g_nodes[v].attr.nbytes = 0;
        g_nodes[v].view = v;
        g_nodes[v].name = names[v];
        if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &g_cfuncs, &g_iofuncs, &g_nodes[v].attr) == -1) {
            fprintf(stderr, "pulseguardd: resmgr_attach(%s): %s\n", path, strerror(errno));
            return EXIT_FAILURE;
        }
    }

    /* periodic analysis tick: timer -> pulse -> dispatch loop */
    int code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, tick_pulse, NULL);
    if (code == -1) { perror("pulse_attach"); return EXIT_FAILURE; }
    int coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (coid == -1) { perror("message_connect"); return EXIT_FAILURE; }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, code, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) { perror("timer_create"); return EXIT_FAILURE; }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = (long)g_o.tick_us * 1000L;
    its.it_interval.tv_sec = (time_t)(g_o.tick_us / 1000000u);
    its.it_interval.tv_nsec = (long)(g_o.tick_us % 1000000u) * 1000L;
    its.it_value = its.it_interval;
    if (timer_settime(tid, 0, &its, NULL) == -1) { perror("timer_settime"); return EXIT_FAILURE; }

    if (g_o.prio > 0) {
        struct sched_param sp = { .sched_priority = g_o.prio };
        int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        if (e) fprintf(stderr, "pulseguardd: priority %d: %s\n", g_o.prio, strerror(e));
    }
    if (g_o.run_s > 0) g_deadline_ns = pg_now_ns() + (uint64_t)(g_o.run_s * 1e9);
    if (g_o.daemonize && procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_NOCLOSE | PROCMGR_DAEMON_NODEVNULL) == -1) {
        perror("procmgr_daemon");
        return EXIT_FAILURE;
    }

    printf("pulseguardd: QNX resource manager at %s/{metrics,status,incidents,trace,ctl}, "
           "tick %u us, shm %s, %.3f ns/cycle\n", g_o.mount, g_o.tick_us, g_o.shm, g_ns_per_cycle);
    fflush(stdout);

    dispatch_context_t *ctx = dispatch_context_alloc(dpp);
    if (ctx == NULL) { perror("dispatch_context_alloc"); return EXIT_FAILURE; }
    for (;;) {
        if (dispatch_block(ctx) == NULL) {
            if (errno == EINTR) continue;
            perror("dispatch_block");
            break;
        }
        dispatch_handler(ctx);
    }
    pgd_close(&g_d);
    return EXIT_FAILURE;
}
