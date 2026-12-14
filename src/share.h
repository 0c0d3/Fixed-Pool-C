#ifndef SP_SHARE_H
#define SP_SHARE_H

#include <stddef.h>
#include <stdint.h>

#include "crypto.h"
#include "job.h"

#define SP_DUP_SLOTS 4096

struct sp_share_result {
    int error_code; /* 0 = accepted; else Stratum error code */
    char reason[96];
    uint8_t hash[SP_SHA256_LEN];
    uint8_t header[SP_HEADER_LEN];
    uint8_t en2[32];
    size_t en2_len;
    uint32_t ntime;
    uint32_t nonce;
    uint32_t version;
    double actual_difficulty;
    int is_block;
};

struct sp_dup_set {
    uint8_t keys[SP_DUP_SLOTS][SP_SHA256_LEN];
    size_t count;
    size_t next;
};

void sp_dup_init(struct sp_dup_set *d);

/* Validate a mining.submit against a job snapshot. share_target is the
 * session target (from set_difficulty); the network target comes from the
 * job nBits and a hash meeting it is always accepted and flagged as a block.
 * Returns out->error_code (0 accepted) and fills out on every path. */
int sp_share_validate(const struct sp_job *job, const struct sp_target *share_target,
                      const uint8_t *en1, size_t en1_len, const char *job_id,
                      const char *en2_hex, const char *ntime_hex,
                      const char *nonce_hex, const char *version_bits_hex,
                      size_t en2_size, int version_rolling_allowed,
                      uint32_t version_mask, struct sp_share_result *out);

/* Coinbase + merkle root for a channel prefix/extranonce. Used by SV2 job
 * delivery and by the share validator itself. */
int sp_share_merkle_root(const struct sp_job *job, const uint8_t *en1,
                         size_t en1_len, const uint8_t *en2, size_t en2_len,
                         uint8_t out[SP_SHA256_LEN]);

/* Difficulty -> 256-bit target: target = maxTarget / difficulty. */
int sp_difficulty_to_target(double difficulty, struct sp_target *out);

/* Record an accepted share; returns 1 if it was already seen (duplicate).
 * The _ex variant prefixes extra bytes (e.g. extranonce1) to the key; the
 * caller must serialise access to the set (pool-level dedup is shared). */
int sp_dup_check_and_add(struct sp_dup_set *d, const char *job_id,
                         const struct sp_share_result *r);
int sp_dup_check_and_add_ex(struct sp_dup_set *d, const uint8_t *prefix,
                            size_t prefix_len, const char *job_id,
                            const struct sp_share_result *r);

#endif /* SP_SHARE_H */
