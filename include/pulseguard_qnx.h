/*
 * PulseGuard QNX message-passing interface (/dev/pulseguard/ctl).
 *
 * A supervisor opens /dev/pulseguard/ctl, registers a pulse sigevent with
 * MsgRegisterEvent() and sends a pg_subscribe_msg_t with MsgSend(). The daemon
 * then delivers that pulse with MsgDeliverEvent() the moment an incident
 * fires. Pulse value: (kind << 8) | task_id.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PULSEGUARD_QNX_H
#define PULSEGUARD_QNX_H

#include <stdint.h>
#include <sys/iomsg.h>
#include <signal.h>

#define PG_IOMGR            (_IOMGR_PRIVATE_BASE + 0x50)
#define PG_MSG_SUBSCRIBE    1
#define PG_MSG_UNSUBSCRIBE  2

/* incident kinds, same numbering as pgi_kind_t */
#define PG_KIND_MISS        1
#define PG_KIND_PREDICT     2
#define PG_KIND_ANOMALY     3
#define PG_KIND_CLEAR       4
#define PG_KMASK(k)         (1u << (k))

typedef struct {
    struct _io_msg  hdr;        /* type=_IO_MSG, mgrid=PG_IOMGR, subtype=PG_MSG_* */
    uint32_t        kinds;      /* bitmask of PG_KMASK(kind)                     */
    int32_t         task;       /* slot id, or -1 for every task                 */
    struct sigevent event;      /* registered pulse, SIGEV_MAKE_UPDATEABLE       */
} pg_subscribe_msg_t;

#define PG_PULSE_KIND(v)    (((unsigned)(v) >> 8) & 0xffu)
#define PG_PULSE_TASK(v)    ((unsigned)(v) & 0xffu)

#endif
