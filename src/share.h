#ifndef SP_SHARE_H
#define SP_SHARE_H

#include <stddef.h>
#include <stdint.h>

#include "crypto.h"
#include "job.h"

#define SP_DUP_SLOTS 4096
#define SP_DUP_BUCKETS 8192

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

/* Duplicate detector: fixed ring of 64-bit share fingerprints plus a chained
 * hash index, so a lookup is O(1) instead of a linear scan over 4096 keys.
 * Eviction keeps the ring semantics (oldest entry leaves when full). A 64-bit
 * fingerprint collision would only acknowledge a share as duplicate without
 * crediting it (probability ~2^-64 per pair, never a double credit). */
struct sp_dup_set {
    uint64_t keys[SP_DUP_SLOTS];
    int16_t next[SP_DUP_SLOTS];
    int16_t bucket[SP_DUP_BUCKETS];
    uint16_t count;
    uint16_t next_slot;
};

/* Per-session validation cache: coinbase+merkle root for an unchanged
 * (job, extranonce2), and the SHA256 midstate for an unchanged
 * (version, merkle root). The session's extranonce1 is stable by contract
 * (it is fixed for the life of a V1 session / SV2 channel). */
struct sp_share_cache {
    int merkle_valid;
    char job_id[SP_MAX_ID];
    uint64_t job_seq;
    uint8_t en2[32];
    size_t en2_len;
    uint8_t merkle[SP_SHA256_LEN];
    int mid_valid;
    uint32_t version;
    uint8_t mid_merkle[SP_SHA256_LEN];
    uint8_t mid_prevhash[SP_SHA256_LEN];
    struct sp_sha256_midstate mid;
};

void sp_share_cache_init(struct sp_share_cache *cache);
void sp_dup_init(struct sp_dup_set *d);

/* Validate a mining.submit against a job snapshot. share_target is the
 * session target (from set_difficulty); the network target comes from the
 * job nBits and a hash meeting it is always accepted and flagged as a block.
 * Returns out->error_code (0 accepted) and fills out on every path.
 * cache may be NULL (no reuse); a non-NULL cache must belong to one session. */
int sp_share_validate(const struct sp_job *job, const struct sp_target *share_target,
                      const uint8_t *en1, size_t en1_len, const char *job_id,
                      const char *en2_hex, const char *ntime_hex,
                      const char *nonce_hex, const char *version_bits_hex,
                      size_t en2_size, int version_rolling_allowed,
                      uint32_t version_mask, struct sp_share_result *out);
int sp_share_validate_cached(const struct sp_job *job,
                             const struct sp_target *share_target,
                             const uint8_t *en1, size_t en1_len,
                             const char *job_id, const char *en2_hex,
                             const char *ntime_hex, const char *nonce_hex,
                             const char *version_bits_hex, size_t en2_size,
                             int version_rolling_allowed, uint32_t version_mask,
                             struct sp_share_cache *cache,
                             struct sp_share_result *out);

/* Coinbase + merkle root for a channel prefix/extranonce. Used by SV2 job
 * delivery and by the share validator itself. */
int sp_share_merkle_root(const struct sp_job *job, const uint8_t *en1,
                         size_t en1_len, const uint8_t *en2, size_t en2_len,
                         uint8_t out[SP_SHA256_LEN]);

/* Difficulty -> 256-bit target: target = maxTarget / difficulty. */
int sp_difficulty_to_target(double difficulty, struct sp_target *out);

/* Whether a rejected share with this Stratum code should count towards the
 * IP ban. Low-difficulty (23) and stale/job-not-found (21) shares are honest
 * miner behaviour around a retarget or a job switch, not abuse. */
int sp_share_error_counts_for_ban(int rc);

/* Record an accepted share; returns 1 if it was already seen (duplicate).
 * The _ex variant prefixes extra bytes (e.g. extranonce1) to the key; the
 * caller must serialise access to the set (pool-level dedup is shared). */
int sp_dup_check_and_add(struct sp_dup_set *d, const char *job_id,
                         const struct sp_share_result *r);
int sp_dup_check_and_add_ex(struct sp_dup_set *d, const uint8_t *prefix,
                            size_t prefix_len, const char *job_id,
                            const struct sp_share_result *r);

#endif /* SP_SHARE_H */
