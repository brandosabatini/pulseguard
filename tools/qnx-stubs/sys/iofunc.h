/* Minimal stand-in for QNX <sys/iofunc.h> + <sys/resmgr.h> (make qnx-check only). */
#ifndef PG_STUB_IOFUNC_H
#define PG_STUB_IOFUNC_H
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#ifndef EOK
#define EOK 0
#endif
#define S_IFNAM 0x5000
#define IOFUNC_ATTR_ATIME 0x0002
typedef struct _iofunc_attr { uint32_t flags; off_t nbytes; uid_t uid; gid_t gid; mode_t mode; } iofunc_attr_t;
typedef struct _iofunc_ocb { iofunc_attr_t *attr; int32_t ioflag; off_t offset; } iofunc_ocb_t;
struct _msg_info { int scoid; int coid; };
typedef struct _resmgr_context { int rcvid; struct _msg_info info; size_t offset; size_t size; struct iovec iov[1]; } resmgr_context_t;
typedef struct { unsigned nfuncs; void *open; } resmgr_connect_funcs_t;
typedef struct {
    unsigned nfuncs;
    int (*read)(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb);
    int (*msg)(resmgr_context_t *ctp, io_msg_t *msg, iofunc_ocb_t *ocb);
    int (*close_ocb)(resmgr_context_t *ctp, void *reserved, iofunc_ocb_t *ocb);
} resmgr_io_funcs_t;
#define _RESMGR_CONNECT_NFUNCS 8
#define _RESMGR_IO_NFUNCS 30
#define _RESMGR_NPARTS(n) (-(n))
#define SETIOV(iov, a, n) ((iov)->iov_base = (void *)(a), (iov)->iov_len = (n))
#define _RESMGR_PTR(ctp, a, n) (SETIOV((ctp)->iov, (a), (n)), _RESMGR_NPARTS(1))
#define _IO_READ_GET_NBYTES(m) ((m)->i.nbytes)
#define _IO_SET_READ_NBYTES(ctp, n) ((void)(ctp), (void)(n))
void iofunc_func_init(unsigned nconnect, resmgr_connect_funcs_t *connect, unsigned nio, resmgr_io_funcs_t *io);
void iofunc_attr_init(iofunc_attr_t *attr, mode_t mode, iofunc_attr_t *dattr, void *info);
int  iofunc_read_verify(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb, int *nonblock);
int  iofunc_close_ocb_default(resmgr_context_t *ctp, void *reserved, iofunc_ocb_t *ocb);
#endif
