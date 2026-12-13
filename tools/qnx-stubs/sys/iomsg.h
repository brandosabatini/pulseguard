/* Minimal stand-in for QNX <sys/iomsg.h> (make qnx-check only). */
#ifndef PG_STUB_IOMSG_H
#define PG_STUB_IOMSG_H
#include <stdint.h>
#define _IO_MSG                 0x113
#define _IOMGR_PRIVATE_BASE     0xf000
#define _IO_XTYPE_MASK          0x000000ff
#define _IO_XTYPE_NONE          0x00000000
struct _io_msg { uint16_t type; uint16_t combine_len; uint16_t mgrid; uint16_t subtype; };
typedef union { struct _io_msg i; } io_msg_t;
struct _io_read { uint16_t type; uint16_t combine_len; uint32_t nbytes; uint32_t xtype; uint32_t zero; };
typedef union { struct _io_read i; } io_read_t;
#endif
