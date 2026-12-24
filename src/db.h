#ifndef SP_DB_H
#define SP_DB_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "log.h"

struct sp_db;

/* Async write-path counters. All writes of a pool go through one bounded
 * queue drained by one writer thread; `dropped` counts operations refused
 * because the queue was full (they are logged, never silently lost) and
 * `failed` counts operations the writer could not persist. */
struct sp_db_metrics {
    uint64_t enqueued;      /* operations accepted by the queue */
    uint64_t written;       /* operations committed to PostgreSQL */
    uint64_t dropped;       /* operations refused (queue full) */
    uint64_t failed;        /* operations lost to a database error/abandon */
    uint64_t batches;       /* transactions executed by the writer */
    uint64_t shares_written;
    uint64_t max_batch;     /* largest batch observed */
    uint64_t last_batch;    /* operations in the last batch */
    uint64_t pending;       /* queued + currently being written */
    size_t queue_depth;
    size_t queue_capacity;
    double last_batch_ms;   /* duration of the last batch transaction */
    double last_drain_ms;   /* duration of the last sp_db_flush */
};

int sp_db_open(struct sp_db **out, const struct sp_db_config *cfg,
               struct sp_logger *log, char *err, size_t errcap);
void sp_db_close(struct sp_db *db);

/* Wait until every operation enqueued before the call is persisted (or the
 * drain deadline expires). Returns 0 when drained, -1 on timeout. Safe to
 * call when the async writer is disabled (returns 0 immediately). */
int sp_db_flush(struct sp_db *db);
void sp_db_metrics_get(struct sp_db *db, struct sp_db_metrics *out);

/* All functions are best effort: they log and return -1 on failure, they
 * never abort the pool. pool_id is validated as an SQL identifier.
 *
 * With the async writer enabled (database.async, the default), share,
 * miner and poolstats writes are copied into a bounded queue and persisted
 * in batches by a dedicated thread; sp_db_record_block always executes
 * synchronously because a found block is critical. */
int sp_db_record_share(struct sp_db *db, const char *pool_id, const char *coin,
                       uint64_t height, double difficulty, double actual_difficulty,
                       double network_difficulty, const char *miner,
                       const char *worker, const char *useragent, const char *ip,
                       const char *source, const char *hash);
int sp_db_record_block(struct sp_db *db, const char *pool_id, const char *coin,
                       uint64_t height, double network_difficulty, const char *miner,
                       const char *status, double reward, const char *hash);
int sp_db_upsert_miner(struct sp_db *db, const char *pool_id, const char *address);
struct sp_db_block {
    uint64_t height;
    char hash[129];
    char miner[257];
    char status[33];
    double reward;
    int64_t created; /* unix epoch */
};

/* Read the most recent blocks of a pool (newest first). *total_out receives
 * COUNT(*) OVER () when rows are returned. Returns the row count or -1. */
int sp_db_recent_blocks(struct sp_db *db, const char *pool_id, int limit,
                        struct sp_db_block *out, size_t cap, uint64_t *total_out);

/* Sum of accepted-share difficulty over trailing windows, straight from the
 * shares_<pool_id> history. sums_out[i] covers the last window_s[i] seconds;
 * *available_out receives the age in seconds of the oldest recorded share
 * (0 when the table has no rows) so callers can clamp a window that is
 * younger than the history it would divide by. Returns 0 on success, -1 on
 * error (no handle, invalid pool_id, query failure such as a missing table). */
int sp_db_shares_diff_windows(struct sp_db *db, const char *pool_id,
                              const double *window_s, size_t n,
                              double *sums_out, double *available_out);

int sp_db_record_poolstats(struct sp_db *db, const char *pool_id,
                           int connected_miners, int connected_peers,
                           double pool_hashrate, double shares_per_second,
                           double network_difficulty, uint64_t block_height);

/* Update the status of a block row already recorded (matched by poolid and
 * hash). Returns the number of updated rows, or -1 on error. */
int sp_db_update_block_status(struct sp_db *db, const char *pool_id,
                              const char *hash, const char *status);

/* Forensic context of a found block, persisted on the block row. Every field
 * is optional: NULL strings and 0 times/counters leave the stored value
 * untouched. Times are unix epochs (seconds).
 *
 * The columns are C-owned additions (spc_* in deploy/sql/block-forensics.sql)
 * on top of the Go schema; they are additive and nullable, so a pool running
 * against an un-migrated database keeps working (the update fails once with a
 * warning and is then skipped). */
struct sp_db_block_forensics {
    const char *prevhash;
    long long ntime;
    const char *template_id;
    long long found_at;
    long long submit_started;
    long long submit_finished;
    const char *submit_result; /* exact BIP22 result; "" = node returned null */
    const char *submit_error;  /* RPC/transport error text */
    int submit_attempts;
    const char *submitted_node;
};

int sp_db_update_block_forensics(struct sp_db *db, const char *pool_id,
                                 const char *hash,
                                 const struct sp_db_block_forensics *fx);

#endif /* SP_DB_H */
