#ifndef SP_TIMING_H
#define SP_TIMING_H

#include <stdint.h>

/* Compile-time gated latency probes.
 *
 * The release build defines nothing: every probe below expands to a no-op,
 * so the hot path is byte-for-byte what it was. Configure with -DSP_TIMING
 * (see docs/TIMING-AUDIT.md) to accumulate per-hop nanosecond samples that
 * are dumped at exit. clock_gettime(CLOCK_MONOTONIC) itself costs ~20 ns, so
 * numbers measured this way are an upper bound on the real hop cost. */

#ifdef SP_TIMING
enum sp_tm_slot {
    SP_TM_SHARE_LOCK = 0, /* sessions_lock copy of worker/diff/en1 etc. */
    SP_TM_SHARE_JOB,      /* job manager snapshot (struct copy) */
    SP_TM_SHARE_TARGET,   /* difficulty -> target conversion */
    SP_TM_SHARE_VALIDATE, /* coinbase/merkle/header hash + target checks */
    SP_TM_SHARE_DUP,      /* duplicate check under the global lock */
    SP_TM_SHARE_ACK,      /* response JSON + write */
    SP_TM_SHARE_STATS,    /* counters, best share, samples, vardiff */
    SP_TM_SHARE_DB,       /* DB enqueue (or synchronous insert) */
    SP_TM_SHARE_TOTAL,    /* whole handle_submit */
    SP_TM_NOTIFY_BUILD,   /* mining.notify JSON construction */
    SP_TM_NOTIFY_WRITE,   /* per-session write of the notify */
    SP_TM_BROADCAST,      /* whole sp_pool_broadcast_job */
    SP_TM_RESP_BUILD,     /* response JSON construction */
    SP_TM_RESP_WRITE,     /* response serialization + write */
    SP_TM_SLOTS
};

void sp_tm_init(void);
void sp_tm_add(int slot, uint64_t ns);
uint64_t sp_tm_now_ns(void);
#else
#define sp_tm_init() ((void)0)
#define sp_tm_add(slot, ns) ((void)0)
#endif

#endif
