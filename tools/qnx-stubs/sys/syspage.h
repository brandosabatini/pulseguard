/* Minimal stand-in for QNX <sys/syspage.h> (make qnx-check only). */
#ifndef PG_STUB_SYSPAGE_H
#define PG_STUB_SYSPAGE_H
#include <stdint.h>
struct qtime_entry { uint64_t cycles_per_sec; };
extern struct qtime_entry *_pg_stub_qtime;
#define SYSPAGE_ENTRY(name) _pg_stub_##name
#endif
