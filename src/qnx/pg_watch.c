/*
 * pg_watch (QNX only): a safety supervisor that subscribes to PulseGuard
 * incidents through /dev/pulseguard/ctl and receives each one as a pulse
 * delivered by MsgDeliverEvent(). It prints the end-to-end alert latency:
 * from the end of the cycle that tripped the model to the pulse arriving here.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>

#include "pulseguard.h"
#include "pulseguard_qnx.h"

static const char *kind_name(unsigned k)
{
    switch (k) {
    case PG_KIND_MISS: return "DEADLINE MISS";
    case PG_KIND_PREDICT: return "PREDICTED MISS -> degrade";
    case PG_KIND_ANOMALY: return "ANOMALY";
    case PG_KIND_CLEAR: return "CLEAR -> normal";
    }
    return "?";
}

/* find the newest incident of this kind/task and return its mono_ns */
static unsigned long long last_mono(const char *mount, unsigned kind, unsigned task, char *line, size_t cap)
{
    static const char *names[] = { "", "deadline_miss", "predicted_miss", "anomaly", "advice_cleared" };
    char path[256];
    snprintf(path, sizeof(path), "%s/incidents", mount);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[512];
    unsigned long long best = 0;
    (void)task;
    while (fgets(buf, sizeof(buf), f)) {
        if (kind < 5 && strstr(buf, names[kind])) {
            const char *p = strstr(buf, "\"mono_ns\":");
            if (p) { best = strtoull(p + 10, NULL, 10); snprintf(line, cap, "%s", buf); }
        }
    }
    fclose(f);
    return best;
}

int main(int argc, char **argv)
{
    const char *mount = argc > 1 ? argv[1] : "/dev/pulseguard";
    char ctl[256];
    snprintf(ctl, sizeof(ctl), "%s/ctl", mount);
    int fd = open(ctl, O_RDWR);
    if (fd == -1) { fprintf(stderr, "pg_watch: open %s: %s\n", ctl, strerror(errno)); return 1; }

    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (chid == -1) { perror("ChannelCreate"); return 1; }
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) { perror("ConnectAttach"); return 1; }

    pg_subscribe_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.hdr.type = _IO_MSG;
    msg.hdr.combine_len = sizeof(msg.hdr);
    msg.hdr.mgrid = PG_IOMGR;
    msg.hdr.subtype = PG_MSG_SUBSCRIBE;
    msg.kinds = PG_KMASK(PG_KIND_MISS) | PG_KMASK(PG_KIND_PREDICT) | PG_KMASK(PG_KIND_ANOMALY) | PG_KMASK(PG_KIND_CLEAR);
    msg.task = -1;
    SIGEV_PULSE_INIT(&msg.event, coid, SIGEV_PULSE_PRIO_INHERIT, _PULSE_CODE_MINAVAIL, 0);
    SIGEV_MAKE_UPDATEABLE(&msg.event);
    if (MsgRegisterEvent(&msg.event, fd) == -1) { perror("MsgRegisterEvent"); return 1; }
    if (MsgSend(fd, &msg, sizeof(msg), NULL, 0) == -1) { perror("MsgSend(subscribe)"); return 1; }
    printf("pg_watch: subscribed to %s, waiting for pulses...\n", ctl);
    fflush(stdout);

    for (;;) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof(p), NULL) == -1) {
            if (errno == EINTR) continue;
            perror("MsgReceivePulse");
            return 1;
        }
        uint64_t now = pg_now_ns();
        unsigned kind = PG_PULSE_KIND(p.value.sival_int), task = PG_PULSE_TASK(p.value.sival_int);
        char line[512] = "";
        unsigned long long mono = last_mono(mount, kind, task, line, sizeof(line));
        if (mono && now >= mono)
            printf("pg_watch: pulse %-26s task %u  alert latency %.1f us\n", kind_name(kind), task,
                   (double)(now - mono) / 1e3);
        else
            printf("pg_watch: pulse %-26s task %u\n", kind_name(kind), task);
        fflush(stdout);
    }
}
