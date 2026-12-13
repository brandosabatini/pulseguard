/*
 * PulseGuard client library: attach/detach. The per-cycle hot path lives in
 * pulseguard.h as static inline functions (no syscalls, no locks).
 * SPDX-License-Identifier: MIT
 */
#include "pulseguard.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int pg_attach(pg_task_t *t, const char *shm_name, const char *task_name,
              uint64_t period_ns, uint64_t deadline_ns)
{
    memset(t, 0, sizeof(*t));
    int fd = shm_open(shm_name ? shm_name : PG_SHM_NAME_DEFAULT, O_RDWR, 0);
    if (fd < 0) return -1;
    void *p = mmap(NULL, sizeof(pg_region_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;
    pg_region_t *R = (pg_region_t *)p;
    if (R->magic != PG_MAGIC || R->version != PG_VERSION) {
        munmap(p, sizeof(pg_region_t));
        errno = EPROTO;
        return -1;
    }
    for (int i = 0; i < PG_MAX_TASKS; i++) {
        pg_slot_t *s = &R->slots[i];
        uint32_t expect = PG_SLOT_FREE;
        if (!atomic_compare_exchange_strong(&s->state, &expect, PG_SLOT_CLAIMED)) continue;
        s->pid = (uint32_t)getpid();
        memset(s->name, 0, sizeof(s->name));
        strncpy(s->name, task_name ? task_name : "task", sizeof(s->name) - 1);
        s->period_ns = period_ns;
        s->deadline_ns = deadline_ns ? deadline_ns : period_ns;
        atomic_store(&s->advice, PG_ADVICE_NORMAL);
        atomic_store(&s->dropped, 0);
        atomic_store(&s->ring.head, 0);
        atomic_store(&s->ring.tail, 0);
        atomic_fetch_add(&s->generation, 1);
        atomic_store_explicit(&s->state, PG_SLOT_ACTIVE, memory_order_release);
        t->region = R;
        t->slot = s;
        t->index = i;
        return 0;
    }
    munmap(p, sizeof(pg_region_t));
    errno = ENOSPC;
    return -1;
}

void pg_detach(pg_task_t *t)
{
    if (!t || !t->slot) return;
    atomic_store(&t->slot->advice, PG_ADVICE_NORMAL);
    atomic_store_explicit(&t->slot->state, PG_SLOT_FREE, memory_order_release);
    munmap(t->region, sizeof(pg_region_t));
    memset(t, 0, sizeof(*t));
}
