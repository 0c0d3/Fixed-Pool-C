#ifndef SP_SV2_NOISE_H
#define SP_SV2_NOISE_H

#include <stddef.h>
#include <stdint.h>

#include "log.h"

#define SP_SV2_NOISE_PUBKEY 64
#define SP_SV2_NOISE_CERT_SIZE 74
#define SP_SV2_NOISE_MAX_PLAINTEXT (65535 - 16)
#define SP_SV2_NOISE_TAG 16

/* Long-lived server keys (32-byte secp256k1 secret keys in hex files). */
struct sp_sv2_keys {
    uint8_t static_priv[32];
    uint8_t static_pub_x[32];
    uint8_t authority_priv[32];
    uint8_t authority_pub_x[32];
};

struct sp_sv2_noise {
    int fd;
    uint8_t send_key[32];
    uint8_t recv_key[32];
    uint64_t send_nonce;
    uint64_t recv_nonce;
    /* Diagnostics of the optional NX act3 probe. */
    size_t act3_avail;
    int act3;      /* 1 when act3 was detected and consumed */
    int act3_len;  /* 80 = ellswift static, 48 = x-only static, 0 = none */
    int act3_trial80;
    int act3_trial48;
};

/* Load (or create, mode 0600) authority.key/static.key under dir. */
int sp_sv2_keys_load(const char *dir, struct sp_sv2_keys *keys,
                     struct sp_logger *log, char *err, size_t errcap);
void sp_sv2_keys_wipe(struct sp_sv2_keys *keys);

/* Noise NX responder (pool side). */
int sp_sv2_noise_server(int fd, const struct sp_sv2_keys *keys,
                        struct sp_sv2_noise *out, char *err, size_t errcap);

/* Noise NX initiator (test client). authority_pub_x may be NULL to accept any
 * server; the received certificate is copied to cert_out when non-NULL. */
int sp_sv2_noise_client(int fd, const uint8_t *authority_pub_x,
                        struct sp_sv2_noise *out,
                        uint8_t cert_out[SP_SV2_NOISE_CERT_SIZE], char *err,
                        size_t errcap);

/* Same, but send_act3=1 performs the standard NX third act (initiator static
 * key + se) that SRI/Braiins-style miners use. The pool server auto-detects it. */
/* act3_mode: 0 = none (Spiral Go variant), 1 = standard act3 with a 64-byte
 * ElligatorSwift static key, 2 = act3 with a 32-byte x-only static key. */
int sp_sv2_noise_client_ex(int fd, const uint8_t *authority_pub_x,
                           int act3_mode, struct sp_sv2_noise *out,
                           uint8_t cert_out[SP_SV2_NOISE_CERT_SIZE], char *err,
                           size_t errcap);

/* Encrypted SV2 framing (one complete frame: 6-byte header + payload). */
int sp_sv2_noise_read_frame(struct sp_sv2_noise *n, uint8_t *out, size_t cap,
                           size_t *out_len, char *err, size_t errcap);
int sp_sv2_noise_write_frame(struct sp_sv2_noise *n, const uint8_t *frame,
                            size_t len);

/* Test-only ElligatorSwift helpers (public BIP324 behaviour). */
int sp_sv2_ellswift_test_decode(const uint8_t enc[64], uint8_t x_out[32]);
int sp_sv2_ellswift_test_encode(const uint8_t x[32], uint8_t enc[64]);
int sp_sv2_ellswift_test_ecdh(const uint8_t priv[32], const uint8_t ours[64],
                             const uint8_t theirs[64], int initiating,
                             uint8_t out[32]);
int sp_sv2_ellswift_available(void);

/* SV2 authority token used in miner URLs: base58check(0x0100 || x-only key),
 * the format the Stratum Reference Implementation expects. */
int sp_sv2_authority_token(const uint8_t pub_x[32], char *out, size_t cap);
int sp_sv2_authority_from_token(const char *token, uint8_t pub_x[32]);

/* x-only public key (32 bytes) for a secret key, used by the test harness to
 * print the authority pubkey for stratum2+tcp URLs. */
int sp_sv2_xonly_pubkey(const uint8_t seckey[32], uint8_t pub_x[32]);

#endif /* SP_SV2_NOISE_H */
