/* Minimal stand-in for QNX <sys/dispatch.h> (make qnx-check only). */
#ifndef PG_STUB_DISPATCH_H
#define PG_STUB_DISPATCH_H
#include <sys/iofunc.h>
#define DISPATCH_FLAG_NOLOCK    0x1
#define MSG_FLAG_ALLOC_PULSE    0x2
#define MSG_FLAG_SIDE_CHANNEL   0x4
typedef struct _dispatch dispatch_t;
typedef struct _dispatch_context { int rcvid; } dispatch_context_t;
typedef struct _resmgr_context message_context_t;
typedef struct { unsigned flags; unsigned nparts_max; size_t msg_max_size; } resmgr_attr_t;
dispatch_t *dispatch_create_channel(int chid, unsigned flags);
dispatch_context_t *dispatch_context_alloc(dispatch_t *dpp);
dispatch_context_t *dispatch_block(dispatch_context_t *ctp);
int dispatch_handler(dispatch_context_t *ctp);
int resmgr_attach(dispatch_t *dpp, resmgr_attr_t *attr, const char *path, int file_type, unsigned flags,
                  const resmgr_connect_funcs_t *connect_funcs, const resmgr_io_funcs_t *io_funcs, void *handle);
int pulse_attach(dispatch_t *dpp, int flags, int code,
                 int (*func)(message_context_t *ctp, int code, unsigned flags, void *handle), void *handle);
int message_connect(dispatch_t *dpp, int flags);
#define _FTYPE_ANY 0
#endif
