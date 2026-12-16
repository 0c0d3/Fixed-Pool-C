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
    long double max_target = 65535.0L * powl(2.0L, 208.0L);
    long double v;

    if (out == NULL || !isfinite(difficulty) || difficulty <= 0.0) {
        return -1;
    }
    v = max_target / (long double)difficulty;
    /* clamp: target must fit in 256 bits */
    if (v >= powl(2.0L, 256.0L)) {
        memset(out->be, 0xff, sizeof(out->be));
        return 0;
    }
    for (int i = SP_SHA256_LEN - 1; i >= 0; i--) {
        out->be[i] = (uint8_t)fmodl(v, 256.0L);
        v = floorl(v / 256.0L);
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

int sp_share_validate(const struct sp_job *job, const struct sp_target *share_target,
                      const uint8_t *en1, size_t en1_len, const char *job_id,
                      const char *en2_hex, const char *ntime_hex,
                      const char *nonce_hex, const char *version_bits_hex,
                      size_t en2_size, int version_rolling_allowed,
                      uint32_t version_mask, struct sp_share_result *out)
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
    if (parse_hex_u32(ntime_hex, &ntime) != 0 ||
        ntime > SP_MAX_REASONABLE_NTIME || job->ntime > SP_MAX_REASONABLE_NTIME ||
        (int64_t)ntime - (int64_t)job->ntime < -7200 ||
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

    if (sp_share_merkle_root(job, en1, en1_len, out->en2, out->en2_len,
                             merkle) != 0) {
        out->error_code = 20;
        snprintf(out->reason, sizeof(out->reason), "Invalid solution");
        return out->error_code;
    }
    sp_build_header(version, job->prevhash, merkle, ntime, job->nbits, nonce,
                    out->header);
    if (sp_hash_header(out->header, out->hash) != 0) {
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

void sp_dup_init(struct sp_dup_set *d)
{
    if (d != NULL) {
        memset(d, 0, sizeof(*d));
    }
}

int sp_dup_check_and_add_ex(struct sp_dup_set *d, const uint8_t *prefix,
                            size_t prefix_len, const char *job_id,
                            const struct sp_share_result *r)
{
    uint8_t buf[SP_DUP_PREFIX_MAX + SP_MAX_ID + 32 + 4 + 4 + 4];
    size_t len = 0;
    uint8_t key[SP_SHA256_LEN];

    if (d == NULL || r == NULL || job_id == NULL ||
        prefix_len > SP_DUP_PREFIX_MAX || (prefix == NULL && prefix_len != 0)) {
        return 0;
    }
    if (prefix_len != 0) {
        memcpy(buf, prefix, prefix_len);
        len += prefix_len;
    }
    {
        size_t jl = strlen(job_id);
        if (jl > SP_MAX_ID) {
            jl = SP_MAX_ID;
        }
        memcpy(buf + len, job_id, jl);
        len += jl;
    }
    memcpy(buf + len, r->en2, r->en2_len);
    len += r->en2_len;
    for (int i = 0; i < 4; i++) {
        buf[len++] = (uint8_t)(r->ntime >> (8 * i));
    }
    for (int i = 0; i < 4; i++) {
        buf[len++] = (uint8_t)(r->nonce >> (8 * i));
    }
    for (int i = 0; i < 4; i++) {
        buf[len++] = (uint8_t)(r->version >> (8 * i));
    }
    if (sp_sha256d(buf, len, key) != 0) {
        return 0;
    }
    for (size_t i = 0; i < d->count; i++) {
        if (memcmp(d->keys[i], key, SP_SHA256_LEN) == 0) {
            return 1;
        }
    }
    memcpy(d->keys[d->next], key, SP_SHA256_LEN);
    d->next = (d->next + 1) % SP_DUP_SLOTS;
    if (d->count < SP_DUP_SLOTS) {
        d->count++;
    }
    return 0;
}

int sp_dup_check_and_add(struct sp_dup_set *d, const char *job_id,
                         const struct sp_share_result *r)
{
    return sp_dup_check_and_add_ex(d, NULL, 0, job_id, r);
}
