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
    time_t created;
    uint64_t seq;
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

/* Rebuild the full block for an accepted share and submit it via submitblock.
 * validated must be the exact job snapshot used to validate the share and
 * version the final header version (version rolling). Returns an
 * sp_submit_result (SP_SUBMIT_ERROR on a stale job or a real rejection). */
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
