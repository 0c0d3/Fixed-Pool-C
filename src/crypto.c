#include "crypto.h"

#include <math.h>
#include <openssl/crypto.h>
#include <openssl/sha.h>
#include <string.h>

int sp_sha256d(const void *data, size_t len, uint8_t out[SP_SHA256_LEN])
{
    uint8_t tmp[SP_SHA256_LEN];

    if (out == NULL || (data == NULL && len != 0)) {
        return -1;
    }
    /* One-shot OpenSSL SHA256: same primitive as EVP without allocating a
     * digest context per call (the pool hashes several times per share). */
    if (SHA256((const unsigned char *)data, len, tmp) == NULL ||
        SHA256(tmp, SP_SHA256_LEN, out) == NULL) {
        OPENSSL_cleanse(tmp, sizeof(tmp));
        return -1;
    }
    OPENSSL_cleanse(tmp, sizeof(tmp));
    return 0;
}

/* The midstate needs the low-level SHA256_CTX (the one-shot SHA256() used by
 * sp_sha256d cannot stop after a block). OpenSSL 3 marks Init/Update/Final
 * deprecated in favour of EVP; they are still shipped and functional, and the
 * alternative (copying an EVP context per share) allocates in the hot path.
 * The deprecation is confined to this block. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
_Static_assert(sizeof(SHA256_CTX) <=
                   sizeof(((struct sp_sha256_midstate *)0)->opaque),
               "sp_sha256_midstate opaque buffer too small");

int sp_sha256_midstate_init(const uint8_t first_block[64],
                           struct sp_sha256_midstate *ms)
{
    SHA256_CTX *ctx;

    if (first_block == NULL || ms == NULL) {
        return -1;
    }
    ctx = (SHA256_CTX *)(void *)ms->opaque;
    if (SHA256_Init(ctx) != 1 || SHA256_Update(ctx, first_block, 64) != 1) {
        return -1;
    }
    return 0;
}

int sp_sha256d_from_midstate(const struct sp_sha256_midstate *ms,
                            const void *rest, size_t rest_len,
                            uint8_t out[SP_SHA256_LEN])
{
    SHA256_CTX ctx;
    uint8_t tmp[SP_SHA256_LEN];

    if (ms == NULL || out == NULL || (rest == NULL && rest_len != 0)) {
        return -1;
    }
    memcpy(&ctx, ms->opaque, sizeof(ctx));
    if (SHA256_Update(&ctx, rest, rest_len) != 1 ||
        SHA256_Final(tmp, &ctx) != 1 ||
        SHA256(tmp, SP_SHA256_LEN, out) == NULL) {
        OPENSSL_cleanse(tmp, sizeof(tmp));
        return -1;
    }
    OPENSSL_cleanse(tmp, sizeof(tmp));
    return 0;
}
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

int sp_hex_decode(const char *hex, size_t hex_len, uint8_t *out, size_t out_cap,
                  size_t *out_len)
{
    size_t n;

    if (hex == NULL || (out == NULL && out_cap != 0)) {
        return -1;
    }
    if (hex_len % 2 != 0) {
        return -1;
    }
    n = hex_len / 2;
    if (n > out_cap) {
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    if (out_len != NULL) {
        *out_len = n;
    }
    return 0;
}

void sp_hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char digits[] = "0123456789abcdef";

    if (out == NULL) {
        return;
    }
    if (in == NULL) {
        out[0] = '\0';
        return;
    }
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

int sp_target_from_bits(uint32_t bits, struct sp_target *t)
{
    uint32_t exp = bits >> 24;
    uint32_t mant = bits & 0x007fffffu;
    uint8_t tmp[36] = {0};

    if (t == NULL) {
        return -1;
    }
    memset(t->be, 0, sizeof(t->be));
    if ((bits & 0x00800000u) != 0 || mant == 0) {
        return -1;
    }

    if (exp <= 3) {
        uint32_t shift = 8u * (3u - exp);
        uint32_t v = shift >= 32 ? 0 : mant >> shift;
        if (v == 0) {
            return -1;
        }
        tmp[32] = (uint8_t)(v >> 24);
        tmp[33] = (uint8_t)(v >> 16);
        tmp[34] = (uint8_t)(v >> 8);
        tmp[35] = (uint8_t)v;
    } else {
        uint32_t shift = exp - 3u;
        if (shift > 33u) {
            return -1;
        }
        tmp[36 - 3 - shift] = (uint8_t)(mant >> 16);
        tmp[36 - 2 - shift] = (uint8_t)(mant >> 8);
        tmp[36 - 1 - shift] = (uint8_t)mant;
        if (tmp[0] != 0 || tmp[1] != 0 || tmp[2] != 0 || tmp[3] != 0) {
            return -1; /* does not fit in 256 bits */
        }
    }
    memcpy(t->be, tmp + 4, sizeof(t->be));
    return 0;
}

int sp_target_meets(const uint8_t hash[SP_SHA256_LEN], const struct sp_target *t)
{
    if (hash == NULL || t == NULL) {
        return 0;
    }
    for (size_t i = 0; i < SP_SHA256_LEN; i++) {
        uint8_t h = hash[SP_SHA256_LEN - 1 - i];
        if (h < t->be[i]) {
            return 1;
        }
        if (h > t->be[i]) {
            return 0;
        }
    }
    return 1; /* equal */
}

double sp_target_difficulty(const struct sp_target *t)
{
    long double value = 0.0L;
    /* 65535 * 2^208, exact: see sp_difficulty_to_target. Avoids a powl()
     * call on every share. */
    const long double max_target = 0xffffp208L;

    if (t == NULL) {
        return 0.0;
    }
    for (size_t i = 0; i < SP_SHA256_LEN; i++) {
        value = value * 256.0L + (long double)t->be[i];
    }
    if (value <= 0.0L) {
        return 0.0;
    }
    return (double)(max_target / value);
}

void sp_hash_to_target(const uint8_t hash[SP_SHA256_LEN], struct sp_target *t)
{
    if (hash == NULL || t == NULL) {
        return;
    }
    for (size_t i = 0; i < SP_SHA256_LEN; i++) {
        t->be[i] = hash[SP_SHA256_LEN - 1 - i];
    }
}

int sp_merkle_root(const uint8_t coinbase_hash[SP_SHA256_LEN],
                   const uint8_t (*branches)[SP_SHA256_LEN], size_t n,
                   uint8_t out[SP_SHA256_LEN])
{
    uint8_t buf[SP_SHA256_LEN * 2];
    uint8_t cur[SP_SHA256_LEN];

    if (coinbase_hash == NULL || out == NULL || n > SP_MAX_MERKLE ||
        (n != 0 && branches == NULL)) {
        return -1;
    }
    memcpy(cur, coinbase_hash, SP_SHA256_LEN);
    for (size_t i = 0; i < n; i++) {
        memcpy(buf, cur, SP_SHA256_LEN);
        memcpy(buf + SP_SHA256_LEN, branches[i], SP_SHA256_LEN);
        if (sp_sha256d(buf, sizeof(buf), cur) != 0) {
            return -1;
        }
    }
    memcpy(out, cur, SP_SHA256_LEN);
    return 0;
}

int sp_build_coinbase(const uint8_t *cb1, size_t cb1_len, const uint8_t *en1,
                      size_t en1_len, const uint8_t *en2, size_t en2_len,
                      const uint8_t *cb2, size_t cb2_len, uint8_t *out,
                      size_t out_cap, size_t *out_len)
{
    size_t need;

    if ((cb1 == NULL && cb1_len != 0) || (en1 == NULL && en1_len != 0) ||
        (en2 == NULL && en2_len != 0) || (cb2 == NULL && cb2_len != 0) ||
        out == NULL) {
        return -1;
    }
    if (cb1_len > out_cap || en1_len > out_cap - cb1_len) {
        return -1;
    }
    need = cb1_len + en1_len;
    if (en2_len > out_cap - need) {
        return -1;
    }
    need += en2_len;
    if (cb2_len > out_cap - need) {
        return -1;
    }
    need += cb2_len;

    /* memcpy(dst, NULL, 0) is undefined behaviour: only copy when non-empty. */
    if (cb1_len != 0) {
        memcpy(out, cb1, cb1_len);
    }
    if (en1_len != 0) {
        memcpy(out + cb1_len, en1, en1_len);
    }
    if (en2_len != 0) {
        memcpy(out + cb1_len + en1_len, en2, en2_len);
    }
    if (cb2_len != 0) {
        memcpy(out + cb1_len + en1_len + en2_len, cb2, cb2_len);
    }
    if (out_len != NULL) {
        *out_len = need;
    }
    return 0;
}

void sp_prevhash_stratum_to_header(const uint8_t in[SP_SHA256_LEN],
                                   uint8_t out[SP_SHA256_LEN])
{
    for (size_t g = 0; g < 8; g++) {
        out[g * 4 + 0] = in[g * 4 + 3];
        out[g * 4 + 1] = in[g * 4 + 2];
        out[g * 4 + 2] = in[g * 4 + 1];
        out[g * 4 + 3] = in[g * 4 + 0];
    }
}

void sp_prevhash_display_to_stratum(const uint8_t in[SP_SHA256_LEN],
                                    uint8_t out[SP_SHA256_LEN])
{
    for (size_t g = 0; g < 8; g++) {
        memcpy(out + g * 4, in + (7 - g) * 4, 4);
    }
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

void sp_build_header(uint32_t version, const uint8_t prevhash[SP_SHA256_LEN],
                     const uint8_t merkle[SP_SHA256_LEN], uint32_t ntime,
                     uint32_t nbits, uint32_t nonce, uint8_t out[SP_HEADER_LEN])
{
    uint8_t prev[SP_SHA256_LEN];

    sp_prevhash_stratum_to_header(prevhash, prev);
    put_le32(out + 0, version);
    memcpy(out + 4, prev, SP_SHA256_LEN);
    memcpy(out + 36, merkle, SP_SHA256_LEN);
    put_le32(out + 68, ntime);
    put_le32(out + 72, nbits);
    put_le32(out + 76, nonce);
}

int sp_hash_header(const uint8_t header[SP_HEADER_LEN], uint8_t out[SP_SHA256_LEN])
{
    if (header == NULL) {
        return -1;
    }
    return sp_sha256d(header, SP_HEADER_LEN, out);
}

int sp_coinbase_to_witness(const uint8_t *tx, size_t tx_len, uint8_t *out,
                           size_t cap, size_t *out_len)
{
    size_t need;
    size_t o = 0;

    if (tx == NULL || out == NULL || out_len == NULL || tx_len < 10) {
        return -1;
    }
    need = tx_len + 36;
    if (cap < need) {
        return -1;
    }
    memcpy(out, tx, 4); /* version */
    o = 4;
    out[o++] = 0x00; /* marker */
    out[o++] = 0x01; /* flag */
    memcpy(out + o, tx + 4, tx_len - 8); /* inputs + outputs */
    o += tx_len - 8;
    out[o++] = 0x01; /* one witness stack item */
    out[o++] = 0x20; /* 32 bytes */
    memset(out + o, 0, 32); /* witness reserved value */
    o += 32;
    memcpy(out + o, tx + tx_len - 4, 4); /* locktime */
    o += 4;
    *out_len = o;
    return 0;
}

size_t sp_script_num_push(uint8_t *out, size_t cap, uint32_t value)
{
    uint8_t num[5];
    size_t n = 0;
    uint32_t v = value;
    size_t need;

    if (out == NULL) {
        return (size_t)-1;
    }
    /* BIP34 uses the CScript << int encoding: OP_0 and OP_1..OP_16 for small
     * values, a minimal data push otherwise. Bitcoin Core rebuilds the expected
     * prefix with CScript() << nHeight and compares it byte for byte, so a
     * data push [0x01 0x01] for height 1 would be rejected as a bad coinbase. */
    if (value <= 16) {
        if (cap < 1) {
            return (size_t)-1;
        }
        out[0] = value == 0 ? 0x00 : (uint8_t)(0x50 + value);
        return 1;
    }
    while (v != 0) {
        num[n++] = (uint8_t)(v & 0xff);
        v >>= 8;
    }
    if ((num[n - 1] & 0x80) != 0) {
        num[n++] = 0; /* keep the number positive */
    }
    need = 1 + n;
    if (need > cap) {
        return (size_t)-1;
    }
    out[0] = (uint8_t)n;
    memcpy(out + 1, num, n);
    return need;
}
