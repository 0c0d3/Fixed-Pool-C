#ifndef SP_STRATUM_H
#define SP_STRATUM_H

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "config.h"
#include "job.h"
#include "log.h"
#include "rpc.h"
#include "share.h"
#include "sv2_noise.h"

struct sp_db;
struct sp_session;
struct sp_tls_ctx;
struct sp_blocksubmit;

#define SP_EN1_SIZE 4
#define SP_MAX_LINE 16384
#define SP_BLOCK_HISTORY 64
#define SP_MAX_BANS 256
#define SP_SHARE_SAMPLES 8192

struct sp_ban_entry {
    char ip[64];
    time_t until;
};

struct sp_node_info {
    int valid;
    time_t fetched;
    double networkhashps;
    double difficulty;
    char subversion[128];
    int connections;
    uint64_t blocks;
};

struct sp_share_sample {
    time_t when;
    double difficulty;
    double actual_difficulty;
    char worker[SP_MAX_WORKER];
};

struct sp_pool_stats {
    uint64_t accepted;
    uint64_t rejected;
    uint64_t stale;
    uint64_t low_difficulty;
    uint64_t invalid;
    uint64_t duplicates;
    uint64_t blocks_found;
    double best_difficulty;
    size_t connections;
    size_t workers; /* authorized sessions */
    time_t started;
    uint64_t height;
    double network_difficulty;
    char last_job_id[SP_MAX_ID];
    /* Rolling share windows (same fields the Python panel reads from the DB). */
    double d1, d5, d15;
    uint64_t n1, n5, n15;
    time_t last_share;
    double best_share;
    double pool_diff;
};

struct sp_worker_stat {
    uint64_t session_id;
    char worker[SP_MAX_WORKER];
    char useragent[256];
    char ip[64];
    double difficulty;
    uint64_t accepted;
    uint64_t rejected;
    uint64_t shares_15m;
    double best_share;
    time_t connected_at;
    time_t last_activity;
};

struct sp_block_record {
    uint64_t height;
    char hash[65];
    char miner[SP_MAX_WORKER];
    double difficulty;
    time_t found;
    int submitted;
};

/* Per-node failover state, indexed like coin->nodes[]. */
struct sp_node_state {
    int failures;
    time_t last_error;
    time_t last_ok;
};

/* One-second accumulator for the rolling share windows. The old ring of
 * SP_SHARE_SAMPLES truncated d15 when shares arrived faster than 8192/900 per
 * second; buckets keep the exact integral regardless of the share rate. */
struct sp_share_bucket {
    time_t when;
    double difficulty;
    uint64_t count;
};

#define SP_SHARE_WINDOW_SEC 900

/* Bounded "fresh work" nudge sent after a duplicate share ack. Repeating a
 * clean job for the same search space makes a deterministic ASIC scan
 * re-find the same share forever, so a nudge is sent at most once per
 * (job id, nonce) fingerprint and at most once per cooldown. */
#define SP_DUP_NOTIFY_RING 16
#define SP_DUP_NOTIFY_COOLDOWN 60

struct sp_dup_notify_state {
    uint64_t keys[SP_DUP_NOTIFY_RING];
    size_t next;
    size_t count;
    time_t last_sent;
    int sent;
};

/* Cached node classification of a block row (QW-12): the API used to call
 * getblockhash once per pending row and per request. */
struct sp_block_class {
    char hash[65];
    char status[16];
    time_t expires;
};

struct sp_pool {
    struct sp_config *cfg;
    struct sp_coin *coin;
    struct sp_logger *log;
    struct sp_job_manager job;
    struct sp_rpc_client rpc; /* primary node (compatibility alias) */
    _Atomic int rpc_ok;
    int test_mode;
    struct sp_db *db;

    /* Node failover: the configured order is (priority asc, weight desc),
     * active_node is an index into coin->nodes[]. */
    struct sp_rpc_client rpc_nodes[SP_MAX_NODES];
    struct sp_node_state node_state[SP_MAX_NODES];
    int node_order[SP_MAX_NODES];
    size_t node_count;
    int active_node;
    int node_switches;
    pthread_mutex_t rpc_lock;

    /* Observability: GBT failures and job age for the watchdog. */
    _Atomic int job_stale;
    _Atomic int gbt_failures;

    struct sp_blocksubmit *block_submit;

    int tls_listen_fd;
    struct sp_tls_ctx *tls_ctx;
    pthread_t tls_thread;
    int threads_started;
    int shutdown;
    pthread_mutex_t shutdown_lock;
    pthread_cond_t shutdown_cond;

    pthread_mutex_t sessions_lock;
    struct sp_session *sessions;
    size_t session_count;
    size_t live_sessions;

    pthread_mutex_t stats_lock;
    _Atomic uint64_t accepted;
    _Atomic uint64_t rejected;
    _Atomic uint64_t stale;
    _Atomic uint64_t low_difficulty;
    _Atomic uint64_t invalid;
    _Atomic uint64_t duplicates;
    _Atomic uint64_t blocks_found;
    _Atomic uint64_t slow_peer_drops; /* output cap hit: peer disconnected */
    double best_difficulty;
    uint8_t best_hash[SP_SHA256_LEN];
    time_t started;

    struct sp_block_record blocks[SP_BLOCK_HISTORY];
    size_t block_count;
    size_t block_next;

    struct sp_ban_entry bans[SP_MAX_BANS];
    size_t ban_count;

    struct sp_share_sample share_samples[SP_SHARE_SAMPLES];
    size_t share_sample_count;
    size_t share_sample_next;

    struct sp_share_bucket share_buckets[SP_SHARE_WINDOW_SEC];
    struct sp_block_class block_cache[64];
    size_t block_cache_next;
    long long block_cache_last_rpc_ms;
    pthread_mutex_t block_cache_lock;

    struct sp_dup_set dups; /* pool-wide duplicate detection */
    pthread_mutex_t dups_lock;

    struct sp_node_info node_info; /* short-lived RPC cache */
    pthread_mutex_t node_info_lock;

    struct sp_sv2_keys sv2_keys;
    int sv2_keys_ok;
    int sv2_listen_fd;
    pthread_t sv2_thread;

    /* Edge-triggered epoll loops for plain Stratum V1 (ioThreads of them). */
    struct sp_v1_loop *v1_loops;
    size_t v1_loop_count;
};

int sp_pool_init(struct sp_pool *pool, struct sp_config *cfg, struct sp_coin *coin,
                 struct sp_logger *log, struct sp_db *db, char *err, size_t errcap);
int sp_pool_start(struct sp_pool *pool, char *err, size_t errcap);
int sp_pool_stop(struct sp_pool *pool); /* returns 1 if all sessions drained */
void sp_pool_destroy(struct sp_pool *pool);

/* Fetch a new job (unless test mode) and broadcast mining.notify. */
int sp_pool_refresh_job(struct sp_pool *pool);

/* Shared accounting used by the V1 and V2 session handlers. */
void sp_pool_stat_inc(struct sp_pool *pool, int which);
void sp_pool_note_best(struct sp_pool *pool, double difficulty,
                      const uint8_t hash[SP_SHA256_LEN]);
void sp_pool_note_block(struct sp_pool *pool, uint64_t height, const char *hash_hex,
                       const char *miner, double difficulty, int submitted);
void sp_pool_block_mark(struct sp_pool *pool, const char *hash_hex, int submitted);
void sp_pool_note_share_sample(struct sp_pool *pool, const char *worker,
                               double difficulty, double actual_difficulty);
void sp_pool_node_info(struct sp_pool *pool, struct sp_node_info *out);

/* Hashrate from a window: sum(share difficulty) * 2^32 / window seconds.
 * The only correct estimator for a mix of per-session difficulties. */
double sp_hashrate_from_window(double difficulty_sum, double window_seconds);

/* Fill *hashrate and *sps from the rolling windows (1m preferred, then 5m,
 * then 15m when the shorter window is empty). */
void sp_pool_stats_hashrate(const struct sp_pool_stats *st, double *hashrate,
                            double *sps);

/* Decide whether a duplicate share should be followed by one clean job.
 * Records the fingerprint when it returns 1; a suppressed fingerprint is not
 * recorded, so it can still be nudged after the cooldown. Also unit tested. */
int sp_dup_notify_should_send(struct sp_dup_notify_state *st, const char *job_id,
                             const char *nonce, time_t now);

/* One-second bucket helpers for the rolling windows (also unit tested). */
void sp_share_buckets_add(struct sp_share_bucket *buckets, size_t count,
                          time_t now, double difficulty);
void sp_share_buckets_sum(const struct sp_share_bucket *buckets, size_t count,
                          time_t now, double window, double *diff_out,
                          uint64_t *n_out);

/* confirmed / orphaned / NULL (node has not reached that height). */
const char *sp_block_status_from_node(const char *node_hash,
                                      const char *recorded_hash, uint64_t tip,
                                      uint64_t height);

/* Block submission pipeline: assemble + enqueue (never blocks on RPC). */
void sp_pool_submit_block(struct sp_pool *pool, struct sp_block_candidate *cand,
                          const char *worker);

/* Active-node RPC helpers (failover). sp_pool_rpc_copy returns a private copy
 * that is safe to use without holding rpc_lock. */
void sp_pool_rpc_copy(struct sp_pool *pool, struct sp_rpc_client *out);
int sp_pool_node_failed(struct sp_pool *pool, int node_index, const char *reason);
void sp_pool_node_ok(struct sp_pool *pool, int node_index);
void sp_pool_node_rebalance(struct sp_pool *pool);

/* Run one accepted Stratum V2 connection (handshake + protocol). */
int sp_sv2_session_run(int fd, struct sp_pool *pool, int wake_fd);
/* Broadcast the current job without hitting the node. */
void sp_pool_broadcast_job(struct sp_pool *pool, int clean);

void sp_pool_stats_get(struct sp_pool *pool, struct sp_pool_stats *out);
size_t sp_pool_workers_get(struct sp_pool *pool, struct sp_worker_stat *out, size_t cap);
size_t sp_pool_blocks_get(struct sp_pool *pool, struct sp_block_record *out, size_t cap);

/* Fuzz entry point: feed pseudo-random/malformed lines through the same
 * session parser used on the wire. iterations are executed; returns 0. */
int sp_stratum_fuzz(struct sp_pool *pool, unsigned iterations, uint64_t seed);

#endif /* SP_STRATUM_H */
