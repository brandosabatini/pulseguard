/* Minimal stand-in for QNX <sys/procmgr.h> (make qnx-check only). */
#ifndef PG_STUB_PROCMGR_H
#define PG_STUB_PROCMGR_H
#define PROCMGR_DAEMON_NOCLOSE   0x1
#define PROCMGR_DAEMON_NODEVNULL 0x2
int procmgr_daemon(int status, unsigned flags);
#endif
