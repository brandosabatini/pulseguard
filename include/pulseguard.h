/*
 * PulseGuard - predictive deadline guard for real-time loops on QNX 8.0
 *
 * Client API. An instrumented real-time task attaches once, then reports one
 * sample per cycle. The hot path (pg_cycle, pg_advice) performs no system
 * calls, no locks and no allocation: it writes into a single-producer /
 * single-consumer ring in shared memory and reads one atomic word.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PULSEGUARD_H
#define PULSEGUARD_H

#include <stdint.h>
#include <stdatomic.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PG_SHM_NAME_DEFAULT "/pulseguard"
#define PG_MAGIC            0x50475244u /* "PGRD" */
#define PG_VERSION          1u
#define PG_MAX_TASKS        16
#define PG_NAME_LEN         32
#define PG_RING_CAP         1024u       /* power of two */

/* sample flags */
#define PG_SF_DEGRADED      0x1u        /* task ran in degraded (safe) mode */

/* advice values published by the daemon */
#define PG_ADVICE_NORMAL    0u
#define PG_ADVICE_DEGRADE   1u

/* slot states */
#define PG_SLOT_FREE        0u
#define PG_SLOT_CLAIMED     1u
#define PG_SLOT_ACTIVE      2u

typedef struct {
    uint64_t release_ns;   /* when the cycle was supposed to start      */
    uint64_t start_ns;     /* when the task actually started the cycle  */
    uint64_t end_ns;       /* when the task finished the cycle          */
    uint32_t seq;          /* cycle counter                             */
    uint32_t flags;        /* PG_SF_*                                   */
} pg_sample_t;

typedef struct {
    _Atomic uint64_t head;                 /* producer index */
    char             pad0[56];
    _Atomic uint64_t tail;                 /* consumer index */
    char             pad1[56];
    pg_sample_t      buf[PG_RING_CAP];
} pg_ring_t;

typedef struct {
    _Atomic uint32_t state;                /* PG_SLOT_*                   */
    uint32_t         pid;
    char             name[PG_NAME_LEN];
    uint64_t         period_ns;
    uint64_t         deadline_ns;          /* relative to release        */
    _Atomic uint32_t advice;               /* PG_ADVICE_*, set by daemon  */
    _Atomic uint32_t advice_seq;           /* bumps on every change      */
    _Atomic uint64_t dropped;              /* samples lost (ring full)   */
    _Atomic uint32_t generation;           /* bumps on every attach      */
    char             pad[60];
    pg_ring_t        ring;
} pg_slot_t;

typedef struct {
    uint32_t         magic;
    uint32_t         version;
    uint32_t         nslots;
    uint32_t         ring_cap;
    _Atomic uint64_t daemon_heartbeat_ns;  /* last daemon tick            */
    _Atomic uint32_t daemon_pid;
    char             pad[36];
    pg_slot_t        slots[PG_MAX_TASKS];
} pg_region_t;

typedef struct pg_task {
    pg_region_t *region;
    pg_slot_t   *slot;
    int          index;
    uint32_t     seq;
} pg_task_t;

/* Monotonic clock in nanoseconds (CLOCK_MONOTONIC on both QNX and POSIX). */
static inline uint64_t pg_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/*
 * Attach to the PulseGuard daemon's shared region and claim a slot.
 * shm_name may be NULL for the default. Returns 0 on success, -1 on error
 * (errno set: ENOENT daemon not running, ENOSPC no free slot).
 */
int  pg_attach(pg_task_t *t, const char *shm_name, const char *task_name,
               uint64_t period_ns, uint64_t deadline_ns);

/* Report one completed cycle. Never blocks; drops the sample if the ring is full. */
static inline void pg_cycle(pg_task_t *t, uint64_t release_ns, uint64_t start_ns,
                            uint64_t end_ns, uint32_t flags)
{
    pg_ring_t *r   = &t->slot->ring;
    uint64_t  head = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint64_t  tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (head - tail >= PG_RING_CAP) {
        atomic_fetch_add_explicit(&t->slot->dropped, 1, memory_order_relaxed);
        return;
    }
    pg_sample_t *s = &r->buf[head & (PG_RING_CAP - 1u)];
    s->release_ns = release_ns;
    s->start_ns   = start_ns;
    s->end_ns     = end_ns;
    s->seq        = t->seq++;
    s->flags      = flags;
    atomic_store_explicit(&r->head, head + 1, memory_order_release);
}

/* Current advice from the daemon (PG_ADVICE_*). One relaxed atomic load. */
static inline uint32_t pg_advice(const pg_task_t *t)
{
    return atomic_load_explicit(&t->slot->advice, memory_order_acquire);
}

/* Release the slot. */
void pg_detach(pg_task_t *t);

#ifdef __cplusplus
}
#endif
#endif /* PULSEGUARD_H */
