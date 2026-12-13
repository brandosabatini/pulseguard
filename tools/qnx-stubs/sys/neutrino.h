/* Minimal stand-in for QNX <sys/neutrino.h>, used ONLY by `make qnx-check` to
 * type-check QNX-specific sources on a non-QNX host. Signatures follow the
 * QNX 8.0 C Library Reference. The real build uses the SDP headers. */
#ifndef PG_STUB_NEUTRINO_H
#define PG_STUB_NEUTRINO_H
#include <stdint.h>
#include <stddef.h>
#include <signal.h>
#include <sys/types.h>
#define _NTO_CHF_PRIVATE        0x0400
#define _NTO_SIDE_CHANNEL       0x40000000
#define _PULSE_CODE_MINAVAIL    0
#define SIGEV_PULSE             4
#define SIGEV_PULSE_PRIO_INHERIT (-1)
struct _pulse { uint16_t type; uint16_t subtype; int8_t code; uint8_t zero[3]; union sigval value; int32_t scoid; };
#define SIGEV_PULSE_INIT(e, c, p, cd, v) do { (e)->sigev_notify = SIGEV_PULSE; (void)(c); (void)(p); (void)(cd); \
    (e)->sigev_value.sival_int = (v); } while (0)
#define SIGEV_MAKE_UPDATEABLE(e) ((void)(e))
int      ChannelCreate(unsigned flags);
int      ConnectAttach(uint32_t nd, pid_t pid, int chid, unsigned index, int flags);
int      MsgReceivePulse(int chid, void *pulse, size_t bytes, void *info);
long     MsgSend(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes);
int      MsgDeliverEvent(int rcvid, const struct sigevent *event);
int      MsgRegisterEvent(struct sigevent *event, int coid);
uint64_t ClockCycles(void);
#define _NTO_TCTL_RUNMASK 4
int      ThreadCtl(int cmd, void *data);
struct _clockperiod { uint32_t nsec; int32_t fract; };
int ClockPeriod(clockid_t id, const struct _clockperiod *newval, struct _clockperiod *old, int reserved);
#endif
