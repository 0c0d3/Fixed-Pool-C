#ifndef SP_JOB_H
#define SP_JOB_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "config.h"
#include "crypto.h"
#include "log.h"
#include "rpc.h"

struct json_object;

struct sp_job {
    char id[SP_MAX_ID];
    char prevhash_hex[65];
    uint8_t prevhash[SP_SHA256_LEN]; /* Stratum wire format */
    char coinb1_hex[SP_MAX_CB1 * 2 + 1];
    uint8_t coinb1[SP_MAX_CB1];
    size_t coinb1_len;
    char coinb2_hex[SP_MAX_CB2 * 2 + 1];
    uint8_t coinb2[SP_MAX_CB2];
    size_t coinb2_len;
    char merkle_hex[SP_MAX_MERKLE][65];
    uint8_t merkle[SP_MAX_MERKLE][SP_SHA256_LEN];
    size_t merkle_count;
    uint32_t version;
    uint32_t nbits;
    uint32_t ntime;
    int has_witness;
    uint8_t witness_commitment[100];
    size_t witness_commitment_len;
    uint64_t height;
    double network_difficulty;
    uint64_t coinbase_value; /* GBT coinbasevalue, for block reward accounting */
    time_t created;
    uint64_t seq;
};

/* Recent templates kept so a block found on a job that was just replaced can
 * still be assembled and submitted (the share was validated against that
 * exact template). Each entry holds a json_object reference to its GBT. */
#define SP_JOB_HISTORY 4

struct sp_job_history_entry {
    struct sp_job job;
    struct json_object *gbt;
};

struct sp_job_manager {
    struct sp_coin *coin;
    struct sp_logger *log;
    pthread_rwlock_t lock;
    pthread_mutex_t refresh_lock;
    struct sp_job current;
    int has_job;
    uint64_t seq;
    struct json_object *gbt; /* last template, used to build full blocks */
    struct sp_job_history_entry history[SP_JOB_HISTORY];
    size_t history_next;
    size_t history_count;
};

int sp_job_manager_init(struct sp_job_manager *jm, struct sp_coin *coin,
                        struct sp_logger *log);
void sp_job_manager_destroy(struct sp_job_manager *jm);

/* Use coin->test_template as the current job (test mode, no node needed). */
int sp_job_manager_load_static(struct sp_job_manager *jm);

/* Fetch a fresh template via getblocktemplate and replace the current job.
 * Returns 0 on success, 1 when the template is unchanged, -1 on error. */
int sp_job_manager_refresh(struct sp_job_manager *jm, struct sp_rpc_client *rpc,
                           char *err, size_t errcap);

/* Copy the current job under the read lock. Returns 0 if a job exists. */
int sp_job_manager_snapshot(struct sp_job_manager *jm, struct sp_job *out);

/* Snapshot with a caller-owned cache, for hot per-share callers. The job is
 * copied only when the published one changed: `seq` identifies the job
 * content exactly (every replacement assigns a fresh seq under the write
 * lock), so a matching cache is byte-identical to a fresh copy. `cache` must
 * be private to one thread. Returns 0 if a job exists. */
int sp_job_manager_snapshot_cached(struct sp_job_manager *jm, struct sp_job *cache,
                                   uint64_t *cache_seq, int *cache_valid);

/* submitblock outcome. BIP22 only returns a string when the block did not
 * become the new tip: "inconclusive" means the node could not connect it
 * (typically a competing block won the same height) and "duplicate" means it
 * already had the block. Neither is a transport or validation failure. */
enum sp_submit_result {
    SP_SUBMIT_ERROR = -1,       /* RPC/transport error or permanent rejection */
    SP_SUBMIT_OK = 0,           /* node accepted it as the new tip */
    SP_SUBMIT_INCONCLUSIVE = 1, /* valid block, but not the active chain */
    SP_SUBMIT_DUPLICATE = 2     /* node already knew this block */
};

/* Map the submitblock JSON result (NULL = success/null) to sp_submit_result. */
int sp_submitblock_result(const char *node_result);

/* A fully assembled block candidate for the submission pipeline. block_hex is
 * heap allocated (free with sp_block_candidate_free) so it can outlive the job
 * manager lock and be retried after a transport failure. The fields below
 * block_hex are the forensic context of the template the block was built on:
 * they are persisted on the block row (and in the spool) so a future orphan
 * can be classified without the node's debug.log. */
struct sp_block_candidate {
    uint64_t height;
    char hash[65];
    double network_difficulty;
    uint64_t coinbase_value;
    char *block_hex;
    char prevhash[65];    /* prevhash exactly as hashed in the header (Stratum wire order) */
    uint32_t ntime;       /* header ntime used in the block */
    char template_id[SP_MAX_ID]; /* job id of the GBT template */
    int64_t found_at;     /* unix time the share was found */
};

void sp_block_candidate_free(struct sp_block_candidate *c);

/* Resolve the template a validated job came from: the current one, or one of
 * the recent history entries when the job was replaced meanwhile. Returns 0 on
 * success (j and gbt filled; caller json_object_put(gbt)). */
int sp_job_manager_template_for(struct sp_job_manager *jm,
                                const struct sp_job *validated, struct sp_job *j,
                                struct json_object **gbt);

/* Assemble the full block for an accepted share without submitting it.
 * validated must be the exact job snapshot used to validate the share. */
int sp_job_build_block(struct sp_job_manager *jm, const struct sp_job *validated,
                       const uint8_t *en1, size_t en1_len, const uint8_t *en2,
                       size_t en2_len, uint32_t ntime, uint32_t nonce,
                       uint32_t version, struct sp_block_candidate *out,
                       char *err, size_t errcap);

/* Submit an already assembled block hex via submitblock. Returns an
 * sp_submit_result. When the node answers with a BIP22 result string it is
 * copied verbatim into node_result (empty when the node returned null). */
int sp_submit_block_hex(struct sp_rpc_client *rpc, const char *block_hex,
                        char *node_result, size_t node_result_cap,
                        char *err, size_t errcap);

/* Rebuild the full block for an accepted share and submit it via submitblock.
 * validated must be the exact job snapshot used to validate the share and
 * version the final header version (version rolling). Returns an
 * sp_submit_result (SP_SUBMIT_ERROR on a real rejection or transport error). */
int sp_job_submit_block(struct sp_job_manager *jm, const struct sp_job *validated,
                        struct sp_rpc_client *rpc, const uint8_t *en1, size_t en1_len,
                        const uint8_t *en2, size_t en2_len, uint32_t ntime,
                        uint32_t nonce, uint32_t version, char *err, size_t errcap);

/* Build the getblocktemplate params JSON for a coin, mirroring the Go pool:
 * DGB: [{"rules":["segwit","digidollar-oracle"]},"sha256d"]
 * BCH/XEC (no segwit): [{"rules":[]}]
 * others (BTC...): [{"rules":["segwit"]}]
 * Returns 0 on success. */
int sp_gbt_params_for_symbol(const char *symbol, char *out, size_t cap);

/* Address -> output script (base58check P2PKH/P2SH, bech32/bech32m and
 * cashaddr). symbol selects coin-specific base58 versions and the default
 * cashaddr prefix. Returns 0 on success, -1 if unsupported/invalid. */
int sp_address_to_script(const char *address, const char *symbol, uint8_t *script,
                         size_t cap, size_t *script_len);

#endif /* SP_JOB_H */
