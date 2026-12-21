#ifndef SP_BLOCKSUBMIT_H
#define SP_BLOCKSUBMIT_H

#include <stddef.h>
#include <stdint.h>

#include "job.h"

struct sp_pool;
struct sp_blocksubmit;

struct sp_blocksubmit_metrics {
    uint64_t enqueued;
    uint64_t submitted;
    uint64_t duplicates;
    uint64_t inconclusive;
    uint64_t rejected;
    uint64_t retries;
    uint64_t pending;
    uint64_t spooled;
};

/* Reliable block submission pipeline (PR-01/QW-01).
 *
 * A found block is assembled against the template it was validated on (job
 * history), persisted to spool_dir when set, and submitted by a dedicated
 * thread. Transport failures are retried with exponential backoff (5 s to
 * 5 min) so a node outage does not lose the block; the thread also keeps
 * submitblock out of the share-validation loops.
 *
 * spool_dir may be NULL/empty (memory-only retry). Files are named
 * <height>-<hash>.blk and removed once the node gave a final answer. */
int sp_blocksubmit_start(struct sp_blocksubmit **out, struct sp_pool *pool,
                         const char *spool_dir, char *err, size_t errcap);

/* Takes ownership of cand->block_hex (consumed either way). */
void sp_blocksubmit_enqueue(struct sp_blocksubmit *bs,
                            struct sp_block_candidate *cand, const char *worker);

/* Stops the thread. Unfinished submissions stay in the spool (if enabled). */
void sp_blocksubmit_stop(struct sp_blocksubmit *bs);

void sp_blocksubmit_metrics_get(struct sp_blocksubmit *bs,
                                struct sp_blocksubmit_metrics *out);

#endif /* SP_BLOCKSUBMIT_H */
