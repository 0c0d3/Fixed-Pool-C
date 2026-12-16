#ifndef SP_CRYPTO_H
#define SP_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#define SP_SHA256_LEN 32
#define SP_HEADER_LEN 80
#define SP_MAX_COINBASE 4096
#define SP_MAX_MERKLE 32

struct sp_target {
    uint8_t be[32];
};

/* SHA256d via OpenSSL. Returns 0 on success, -1 on failure. */
int sp_sha256d(const void *data, size_t len, uint8_t out[SP_SHA256_LEN]);

/* SHA256 state after the first 64-byte block of a header. The rest of the
 * header (16 bytes) plus the second SHA256 are done per share, saving one
 * block compression when several shares share the same first block
 * (same job, extranonce2 and version: only nonce/ntime change). */
struct sp_sha256_midstate {
    uint64_t opaque[16];
};
int sp_sha256_midstate_init(const uint8_t first_block[64],
                           struct sp_sha256_midstate *ms);
int sp_sha256d_from_midstate(const struct sp_sha256_midstate *ms,
                            const void *rest, size_t rest_len,
                            uint8_t out[SP_SHA256_LEN]);

/* Strict hex helpers. sp_hex_decode rejects odd length, bad chars and
 * overflow of out_cap. out_len may be NULL. Returns 0 on success. */
int sp_hex_decode(const char *hex, size_t hex_len, uint8_t *out, size_t out_cap,
                  size_t *out_len);
void sp_hex_encode(const uint8_t *in, size_t len, char *out);

/* Compact nBits -> 256-bit big-endian target. Returns 0 on success,
 * -1 for invalid (zero mantissa, negative flag, overflow). */
int sp_target_from_bits(uint32_t bits, struct sp_target *t);

/* Compare a SHA256d output (internal little-endian byte order) against a
 * target. Returns 1 when hash <= target (share meets target), else 0. */
int sp_target_meets(const uint8_t hash[SP_SHA256_LEN], const struct sp_target *t);

/* Approximate difficulty = max_target / target, for display/logging. */
double sp_target_difficulty(const struct sp_target *t);

/* Interpret a SHA256d output as a big-endian number for display. */
void sp_hash_to_target(const uint8_t hash[SP_SHA256_LEN], struct sp_target *t);

/* merkle = sha256d(coinbase_txid); for each branch: sha256d(merkle || branch).
 * Branch hashes are in internal byte order (the order used on the wire by
 * Stratum V1). Returns 0 on success. */
int sp_merkle_root(const uint8_t coinbase_hash[SP_SHA256_LEN],
                   const uint8_t (*branches)[SP_SHA256_LEN], size_t n,
                   uint8_t out[SP_SHA256_LEN]);

/* coinbase = cb1 || en1 || en2 || cb2 with strict bounds checking. */
int sp_build_coinbase(const uint8_t *cb1, size_t cb1_len, const uint8_t *en1,
                      size_t en1_len, const uint8_t *en2, size_t en2_len,
                      const uint8_t *cb2, size_t cb2_len, uint8_t *out,
                      size_t out_cap, size_t *out_len);

/* Stratum prevhash (8 groups, group order reversed vs display) -> header
 * field (bswap32 each group == full byte reversal of the display hash). */
void sp_prevhash_stratum_to_header(const uint8_t in[SP_SHA256_LEN],
                                  uint8_t out[SP_SHA256_LEN]);

/* Display (big-endian) block hash -> Stratum prevhash (group order reversed). */
void sp_prevhash_display_to_stratum(const uint8_t in[SP_SHA256_LEN],
                                   uint8_t out[SP_SHA256_LEN]);

/* Serialize the 80-byte header. version/ntime/nbits/nonce are numeric
 * values written little-endian; prevhash is in Stratum format. */
void sp_build_header(uint32_t version, const uint8_t prevhash[SP_SHA256_LEN],
                     const uint8_t merkle[SP_SHA256_LEN], uint32_t ntime,
                     uint32_t nbits, uint32_t nonce, uint8_t out[SP_HEADER_LEN]);

/* SHA256d(header) == SHA256d of the 80-byte header. */
int sp_hash_header(const uint8_t header[SP_HEADER_LEN], uint8_t out[SP_SHA256_LEN]);

/* Push an unsigned script number the way Bitcoin's `CScript << n` does
 * (BIP34): OP_0/OP_1..OP_16 for 0..16, a minimal positive data push otherwise.
 * Returns bytes written or (size_t)-1 when it does not fit. */
size_t sp_script_num_push(uint8_t *out, size_t cap, uint32_t value);

/* Convert a legacy coinbase to SegWit serialization with the 32-byte zero
 * witness reserved value (BIP141). The txid is still the legacy hash.
 * out must hold at least tx_len + 36 bytes. */
int sp_coinbase_to_witness(const uint8_t *tx, size_t tx_len, uint8_t *out,
                           size_t cap, size_t *out_len);

#endif /* SP_CRYPTO_H */
