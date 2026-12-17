#ifndef SP_DBQ_H
#define SP_DBQ_H

#include <stddef.h>
#include <stdint.h>

/* Bounded multi-producer/single-consumer queue of database write operations,
 * used by the asynchronous writer in db.c. It has no libpq dependency so the
 * queue policy (batching, drop-on-full, drain-on-stop) can be unit tested
 * without a database. */

enum sp_dbq_kind {
    SP_DBQ_SHARE = 1, /* one accepted share row */
    SP_DBQ_MINER,     /* miners upsert */
    SP_DBQ_POOLSTATS  /* one poolstats sample */
};

/* Field sizes mirror the Spiral PostgreSQL schema, so an operation can be
 * persisted later without keeping any pointer into caller memory. */
struct sp_dbq_op {
    int kind;
    char pool_id[64];
    char coin[16];
    char miner[256];
    char worker[256];
    char useragent[256];
    char ip[64];
    char source[64];
    uint64_t height;
    double difficulty;
    double actual_difficulty;
    double network_difficulty;
    int connected_miners;
    int connected_peers;
    double pool_hashrate;
    double shares_per_second;
    uint64_t block_height;
};

struct sp_dbq;

/* batch_ms is the maximum time the consumer waits to fill a batch once the
 * first operation is available. Returns 0 on success, -1 on invalid arguments
 * or allocation failure. */
int sp_dbq_init(struct sp_dbq **out, size_t capacity, size_t batch_max,
                int batch_ms);
void sp_dbq_destroy(struct sp_dbq *q);

/* Never blocks. Returns 0 when the operation was queued, 1 when it was
 * dropped because the queue is full or stopped (the caller must report it). */
int sp_dbq_push(struct sp_dbq *q, const struct sp_dbq_op *op);

/* Waits up to idle_timeout_ms for the first operation, then up to batch_ms
 * more to fill the batch. Operations already queued are always returned,
 * even after stop, so a consumer drains the queue before seeing 0. */
size_t sp_dbq_pop_batch(struct sp_dbq *q, struct sp_dbq_op *out, size_t max,
                        int idle_timeout_ms);

/* Wake blocked consumers; they drain what is left and then pop returns 0. */
void sp_dbq_stop(struct sp_dbq *q);
int sp_dbq_stopped(struct sp_dbq *q);

size_t sp_dbq_depth(struct sp_dbq *q);
size_t sp_dbq_capacity(struct sp_dbq *q);
uint64_t sp_dbq_dropped(struct sp_dbq *q);

#endif /* SP_DBQ_H */
