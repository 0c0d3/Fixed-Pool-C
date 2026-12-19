#include "share.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define SP_DUP_PREFIX_MAX 64

/* Timestamps near the uint32 wrap (year 2106+) are never legitimate work.
 * Same cutoff as the Go reference's validateNTime. */
#define SP_MAX_REASONABLE_NTIME 0xF0000000u

static int parse_hex_u32(const char *hex, uint32_t *out)
{
    uint8_t b[4];
    size_t n = 0;

    if (hex == NULL || strlen(hex) != 8) {
        return -1;
    }
    if (sp_hex_decode(hex, 8, b, sizeof(b), &n) != 0 || n != 4) {
        return -1;
    }
    *out = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | (uint32_t)b[3];
    return 0;
}

int sp_difficulty_to_target(double difficulty, struct sp_target *out)
{
    /* target = maxTarget / difficulty, maxTarget = 65535 * 2^208.
     * The long double has a 64-bit significand, so extracting it with
     * frexpl and placing those 64 bits at the right offset is exact and
     * avoids 32 iterations of fmodl/floorl (measured at ~4.8 us/share).
     * The hex float literal is the exact value: powl(2, 208) on every share
     * was pure overhead. */
    const long double max_target = 0xffffp208L;
    long double v;
    long double m;
    uint64_t hi;
    uint64_t le[4] = {0, 0, 0, 0}; /* little-endian 64-bit limbs */
    int e;
    int shift;

    if (out == NULL || !isfinite(difficulty) || difficulty <= 0.0) {
        return -1;
    }
    v = max_target / (long double)difficulty;
    m = frexpl(v, &e); /* v = m * 2^e, 0.5 <= m < 1 */
    if (e > 256) {
        /* does not fit in 256 bits: clamp to all-ones */
        memset(out->be, 0xff, sizeof(out->be));
        return 0;
    }
    hi = (uint64_t)ldexpl(m, 64); /* exact: 64-bit significand */
    shift = e - 64;              /* bit position of hi's LSB */
    if (shift >= 0) {
        int limb = shift / 64;
        int off = shift % 64;

        if (limb < 4) {
            le[limb] |= hi << off;
        }
        if (off != 0 && limb + 1 < 4) {
            le[limb + 1] |= hi >> (64 - off);
        }
    } else {
        int r = -shift;

        if (r < 64) {
            le[0] = hi >> r;
        }
    }
    for (int i = 0; i < 4; i++) {
        uint64_t w = le[3 - i];

        for (int b = 0; b < 8; b++) {
            out->be[i * 8 + b] = (uint8_t)(w >> (56 - 8 * b));
        }
    }
    return 0;
}

int sp_share_merkle_root(const struct sp_job *job, const uint8_t *en1,
                         size_t en1_len, const uint8_t *en2, size_t en2_len,
                         uint8_t out[SP_SHA256_LEN])
{
    uint8_t coinbase[SP_MAX_COINBASE];
    size_t cb_len = 0;
    uint8_t cb_hash[SP_SHA256_LEN];

    if (job == NULL || out == NULL ||
        sp_build_coinbase(job->coinb1, job->coinb1_len, en1, en1_len, en2, en2_len,
                          job->coinb2, job->coinb2_len, coinbase, sizeof(coinbase),
                          &cb_len) != 0 ||
        sp_sha256d(coinbase, cb_len, cb_hash) != 0) {
        return -1;
    }
    return sp_merkle_root(cb_hash, job->merkle, job->merkle_count, out);
}

void sp_share_cache_init(struct sp_share_cache *cache)
{
    if (cache != NULL) {
        memset(cache, 0, sizeof(*cache));
    }
}

/* Merkle root, reusing the previous one when the job and extranonce2 did not
 * change (miners roll the nonce, not extranonce2, so this is the common case).
 * Saves the coinbase SHA256d plus every merkle branch of the share. */
static int share_merkle_root(const struct sp_job *job, const uint8_t *en1,
                             size_t en1_len, const uint8_t *en2, size_t en2_len,
                             struct sp_share_cache *cache,
                             uint8_t out[SP_SHA256_LEN])
{
    if (cache != NULL && cache->merkle_valid && cache->job_seq == job->seq &&
        strcmp(cache->job_id, job->id) == 0 && cache->en2_len == en2_len &&
        memcmp(cache->en2, en2, en2_len) == 0) {
        memcpy(out, cache->merkle, SP_SHA256_LEN);
        return 0;
    }
    if (sp_share_merkle_root(job, en1, en1_len, en2, en2_len, out) != 0) {
        return -1;
    }
    if (cache != NULL) {
        cache->merkle_valid = 1;
        snprintf(cache->job_id, sizeof(cache->job_id), "%s", job->id);
        cache->job_seq = job->seq;
        memcpy(cache->en2, en2, en2_len);
        cache->en2_len = en2_len;
        memcpy(cache->merkle, out, SP_SHA256_LEN);
    }
    return 0;
}

/* SHA256d of the 80-byte header, reusing the midstate after the first 64
 * bytes when (version, merkle root) did not change: only ntime/nonce live in
 * the last 16 bytes. */
static int share_header_hash(uint32_t version, const uint8_t merkle[SP_SHA256_LEN],
                             const uint8_t header[SP_HEADER_LEN],
                             struct sp_share_cache *cache,
                             uint8_t out[SP_SHA256_LEN])
{
    struct sp_sha256_midstate mid;

    /* The midstate covers the whole first 64-byte block: version, prevhash
     * and the first 28 merkle bytes. Keying only on (version, merkle) would
     * reuse it across two jobs that share a merkle root but not the prevhash
     * (e.g. a same-height reorg with an identical transaction set) and hash a
     * different header than the miner did. */
    if (cache != NULL && cache->mid_valid && cache->version == version &&
        memcmp(cache->mid_merkle, merkle, SP_SHA256_LEN) == 0 &&
        memcmp(cache->mid_prevhash, header + 4, SP_SHA256_LEN) == 0) {
        return sp_sha256d_from_midstate(&cache->mid, header + 64, 16, out);
    }
    if (cache == NULL) {
        return sp_hash_header(header, out);
    }
    if (sp_sha256_midstate_init(header, &mid) != 0) {
        return sp_hash_header(header, out);
    }
    cache->mid = mid;
    cache->version = version;
    memcpy(cache->mid_merkle, merkle, SP_SHA256_LEN);
    memcpy(cache->mid_prevhash, header + 4, SP_SHA256_LEN);
    cache->mid_valid = 1;
    return sp_sha256d_from_midstate(&mid, header + 64, 16, out);
}

int sp_share_validate(const struct sp_job *job, const struct sp_target *share_target,
                      const uint8_t *en1, size_t en1_len, const char *job_id,
                      const char *en2_hex, const char *ntime_hex,
                      const char *nonce_hex, const char *version_bits_hex,
                      size_t en2_size, int version_rolling_allowed,
                      uint32_t version_mask, struct sp_share_result *out)
{
    return sp_share_validate_cached(job, share_target, en1, en1_len, job_id,
                                    en2_hex, ntime_hex, nonce_hex,
                                    version_bits_hex, en2_size,
                                    version_rolling_allowed, version_mask, NULL,
                                    out);
}

int sp_share_validate_cached(const struct sp_job *job,
                             const struct sp_target *share_target,
                             const uint8_t *en1, size_t en1_len,
                             const char *job_id, const char *en2_hex,
                             const char *ntime_hex, const char *nonce_hex,
                             const char *version_bits_hex, size_t en2_size,
                             int version_rolling_allowed, uint32_t version_mask,
                             struct sp_share_cache *cache,
                             struct sp_share_result *out)
{
    uint8_t merkle[SP_SHA256_LEN];
    struct sp_target net_target;
    uint32_t ntime = 0;
    uint32_t nonce = 0;
    uint32_t version = 0;
    uint32_t version_bits = 0;

    if (job == NULL || share_target == NULL || out == NULL || en1 == NULL ||
        en2_hex == NULL || ntime_hex == NULL || nonce_hex == NULL) {
        return 20;
    }
    memset(out, 0, sizeof(*out));

    if (job_id == NULL || strcmp(job_id, job->id) != 0) {
        out->error_code = 21;
        snprintf(out->reason, sizeof(out->reason), "Job not found");
        return out->error_code;
    }
    if (strlen(en2_hex) != en2_size * 2 ||
        sp_hex_decode(en2_hex, strlen(en2_hex), out->en2, sizeof(out->en2),
                      &out->en2_len) != 0 ||
        out->en2_len != en2_size) {
        out->error_code = 20;
        snprintf(out->reason, sizeof(out->reason), "Invalid extranonce2");
        return out->error_code;
    }
    /* ntime may roll forward (ASIC rolling) but never backwards: a block
     * mined below the job's ntime can fall under the node's median-time-past
     * and be rejected by submitblock even though the share validated here.
     * Window: [job.ntime, job.ntime + 7200], matching docs/DESIGN.md. */
    if (parse_hex_u32(ntime_hex, &ntime) != 0 ||
        ntime > SP_MAX_REASONABLE_NTIME || job->ntime > SP_MAX_REASONABLE_NTIME ||
        (int64_t)ntime - (int64_t)job->ntime < 0 ||
        (int64_t)ntime - (int64_t)job->ntime > 7200) {
        out->error_code = 20;
        snprintf(out->reason, sizeof(out->reason), "Invalid ntime");
        return out->error_code;
    }
    out->ntime = ntime;
    if (parse_hex_u32(nonce_hex, &nonce) != 0) {
        out->error_code = 20;
        snprintf(out->reason, sizeof(out->reason), "Invalid nonce");
        return out->error_code;
    }
    out->nonce = nonce;

    if (version_bits_hex != NULL && version_bits_hex[0] != '\0') {
        if (parse_hex_u32(version_bits_hex, &version_bits) != 0) {
            out->error_code = 20;
            snprintf(out->reason, sizeof(out->reason), "Invalid version bits");
            return out->error_code;
        }
        if (version_bits != 0) {
            if (!version_rolling_allowed) {
                out->error_code = 20;
                snprintf(out->reason, sizeof(out->reason), "Version rolling not allowed");
                return out->error_code;
            }
            if ((version_bits & ~version_mask) != 0) {
                out->error_code = 20;
                snprintf(out->reason, sizeof(out->reason), "Invalid version bits");
                return out->error_code;
            }
        }
    }
    /* BIP310/BIP320: OR the miner's rolled bits onto the template version.
     * Do NOT clear the masked region first: miners (ESP-Miner/NerdQAxe,
     * cgminer) only ever OR their bits onto the base version, and some coins
     * (DigiByte v9.26.3 sets 0x00800000 for DigiDollar) set bits INSIDE the
     * BIP320 mask. A clear-then-set formula strips those daemon bits, so the
     * header the pool hashes differs from the miner's (every rolled share
     * rejected) and a found block would carry an invalid version. The Go
     * reference uses the same OR semantics after that exact incident; with
     * mask 0 or no bits this is exactly the template version. */
    version = job->version | (version_bits & version_mask);
    out->version = version;

    if (share_merkle_root(job, en1, en1_len, out->en2, out->en2_len, cache,
                          merkle) != 0) {
        out->error_code = 20;
        snprintf(out->reason, sizeof(out->reason), "Invalid solution");
        return out->error_code;
    }
    sp_build_header(version, job->prevhash, merkle, ntime, job->nbits, nonce,
                    out->header);
    if (share_header_hash(version, merkle, out->header, cache, out->hash) != 0) {
        out->error_code = 20;
        snprintf(out->reason, sizeof(out->reason), "Hash failure");
        return out->error_code;
    }

    {
        struct sp_target ht;
        sp_hash_to_target(out->hash, &ht);
        out->actual_difficulty = sp_target_difficulty(&ht);
    }

    if (sp_target_from_bits(job->nbits, &net_target) != 0) {
        out->error_code = 20;
        snprintf(out->reason, sizeof(out->reason), "Invalid job target");
        return out->error_code;
    }
    out->is_block = sp_target_meets(out->hash, &net_target);
    if (sp_target_meets(out->hash, share_target) || out->is_block) {
        out->error_code = 0;
        snprintf(out->reason, sizeof(out->reason), "OK");
        return 0;
    }
    out->error_code = 23;
    snprintf(out->reason, sizeof(out->reason), "Low difficulty share");
    return out->error_code;
}

int sp_share_error_counts_for_ban(int rc)
{
    return rc != 21 && rc != 23;
}

void sp_dup_init(struct sp_dup_set *d)
{
    if (d != NULL) {
        memset(d->keys, 0, sizeof(d->keys));
        memset(d->next, 0xff, sizeof(d->next));
        memset(d->bucket, 0xff, sizeof(d->bucket));
        d->count = 0;
        d->next_slot = 0;
    }
}

static uint64_t fnv1a(uint64_t h, const void *data, size_t len)
{
    const uint8_t *p = data;

    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

int sp_dup_check_and_add_ex(struct sp_dup_set *d, const uint8_t *prefix,
                            size_t prefix_len, const char *job_id,
                            const struct sp_share_result *r)
{
    uint64_t key = 1469598103934665603ULL;
    uint8_t tail[12];
    uint16_t b;
    int16_t i;
    uint16_t slot;

    if (d == NULL || r == NULL || job_id == NULL ||
        prefix_len > SP_DUP_PREFIX_MAX || (prefix == NULL && prefix_len != 0)) {
        return 0;
    }
    key = fnv1a(key, prefix, prefix_len);
    key = fnv1a(key, job_id, strlen(job_id));
    key = fnv1a(key, r->en2, r->en2_len);
    for (int k = 0; k < 4; k++) {
        tail[k] = (uint8_t)(r->ntime >> (8 * k));
        tail[4 + k] = (uint8_t)(r->nonce >> (8 * k));
        tail[8 + k] = (uint8_t)(r->version >> (8 * k));
    }
    key = fnv1a(key, tail, sizeof(tail));

    b = (uint16_t)(key % SP_DUP_BUCKETS);
    for (i = d->bucket[b]; i >= 0; i = d->next[i]) {
        if (d->keys[i] == key) {
            return 1;
        }
    }

    slot = d->next_slot;
    if (d->count == SP_DUP_SLOTS) {
        /* Evict the oldest entry: unlink it from its chain first. */
        uint16_t ob = (uint16_t)(d->keys[slot] % SP_DUP_BUCKETS);
        int16_t *pp = &d->bucket[ob];

        while (*pp >= 0 && *pp != (int16_t)slot) {
            pp = &d->next[*pp];
        }
        if (*pp == (int16_t)slot) {
            *pp = d->next[slot];
        }
    } else {
        d->count++;
    }
    d->keys[slot] = key;
    d->next[slot] = d->bucket[b];
    d->bucket[b] = (int16_t)slot;
    d->next_slot = (uint16_t)((slot + 1) % SP_DUP_SLOTS);
    return 0;
}

int sp_dup_check_and_add(struct sp_dup_set *d, const char *job_id,
                         const struct sp_share_result *r)
{
    return sp_dup_check_and_add_ex(d, NULL, 0, job_id, r);
}
