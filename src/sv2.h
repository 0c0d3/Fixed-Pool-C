#ifndef SP_SV2_H
#define SP_SV2_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "crypto.h"
#include "log.h"

/* Stratum V2 wire constants (mirroring the Spiral Go v2 package). */
#define SP_SV2_MAX_MESSAGE (1u << 20)
#define SP_SV2_HEADER_SIZE 6
#define SP_SV2_CHANNEL_BIT 0x8000u
#define SP_SV2_MAX_TARGET [32]

/* Message types. */
#define SP_SV2_MSG_SETUP_CONNECTION 0x00
#define SP_SV2_MSG_SETUP_CONNECTION_SUCCESS 0x01
#define SP_SV2_MSG_SETUP_CONNECTION_ERROR 0x02
#define SP_SV2_MSG_CHANNEL_ENDPOINT_CHANGED 0x03
#define SP_SV2_MSG_RECONNECT 0x04
#define SP_SV2_MSG_OPEN_STANDARD_CHANNEL 0x10
#define SP_SV2_MSG_OPEN_STANDARD_CHANNEL_SUCCESS 0x11
#define SP_SV2_MSG_OPEN_MINING_CHANNEL_ERROR 0x12
#define SP_SV2_MSG_OPEN_EXTENDED_CHANNEL 0x13
#define SP_SV2_MSG_OPEN_EXTENDED_CHANNEL_SUCCESS 0x14
#define SP_SV2_MSG_NEW_MINING_JOB 0x15
#define SP_SV2_MSG_UPDATE_CHANNEL 0x16
#define SP_SV2_MSG_UPDATE_CHANNEL_ERROR 0x17
#define SP_SV2_MSG_CLOSE_CHANNEL 0x18
#define SP_SV2_MSG_SET_EXTRANONCE_PREFIX 0x19
#define SP_SV2_MSG_SUBMIT_SHARES_STANDARD 0x1a
#define SP_SV2_MSG_SUBMIT_SHARES_EXTENDED 0x1b
#define SP_SV2_MSG_SUBMIT_SHARES_SUCCESS 0x1c
#define SP_SV2_MSG_SUBMIT_SHARES_ERROR 0x1d
#define SP_SV2_MSG_SET_CUSTOM_TARGET 0x1e
#define SP_SV2_MSG_NEW_EXTENDED_MINING_JOB 0x1f
#define SP_SV2_MSG_SET_NEW_PREV_HASH 0x20
#define SP_SV2_MSG_SET_TARGET 0x21

/* Protocol identifiers / versions. */
#define SP_SV2_PROTOCOL_MINING 0
#define SP_SV2_PROTOCOL_VERSION 2
#define SP_SV2_FLAG_REQUIRES_STANDARD_JOBS (1u << 0)
#define SP_SV2_FLAG_REQUIRES_WORK_SELECTION (1u << 1)
#define SP_SV2_FLAG_REQUIRES_VERSION_ROLLING (1u << 2)

/* Error code strings. */
#define SP_SV2_ERR_UNSUPPORTED_FEATURE_FLAGS "unsupported-feature-flags"
#define SP_SV2_ERR_UNSUPPORTED_PROTOCOL "unsupported-protocol"
#define SP_SV2_ERR_PROTOCOL_VERSION_MISMATCH "protocol-version-mismatch"
#define SP_SV2_ERR_UNKNOWN_USER "unknown-user"
#define SP_SV2_ERR_MAX_TARGET_OUT_OF_RANGE "max-target-out-of-range"
#define SP_SV2_ERR_UNSUPPORTED_MIN_EXTRANONCE "unsupported-min-extranonce-size"
#define SP_SV2_ERR_INVALID_CHANNEL_ID "invalid-channel-id"
#define SP_SV2_ERR_STALE_SHARE "stale-share"
#define SP_SV2_ERR_DIFFICULTY_TOO_LOW "difficulty-too-low"
#define SP_SV2_ERR_INVALID_JOB_ID "invalid-job-id"
#define SP_SV2_ERR_RATE_LIMITED "rate-limited"
#define SP_SV2_ERR_INVALID_EXTRANONCE "invalid-extranonce-size"

#define SP_SV2_MAX_MERKLE 32

/* ------------------------------------------------------------------ */
/* Decoded message structs                                             */
/* ------------------------------------------------------------------ */

struct sp_sv2_setup_connection {
    uint8_t protocol;
    uint16_t min_version;
    uint16_t max_version;
    uint32_t flags;
    char endpoint[256];
    uint16_t endpoint_port;
    char vendor[256];
    char hardware[256];
    char firmware[256];
    char device[256];
};

struct sp_sv2_open_channel {
    uint32_t request_id;
    char user_identity[257];
    float nominal_hash_rate;
    uint8_t max_target[32]; /* U256 little-endian */
};

struct sp_sv2_open_extended_channel {
    struct sp_sv2_open_channel base;
    uint16_t min_extranonce_size;
};

struct sp_sv2_new_job {
    uint32_t channel_id;
    uint32_t job_id;
    int has_min_ntime;
    uint32_t min_ntime;
    uint32_t version;
    uint8_t merkle_root[32];
};

struct sp_sv2_new_extended_job {
    uint32_t channel_id;
    uint32_t job_id;
    int has_min_ntime;
    uint32_t min_ntime;
    uint32_t version;
    int version_rolling_allowed;
    uint8_t merkle_path[SP_SV2_MAX_MERKLE][32];
    size_t merkle_count;
    uint8_t coinbase_prefix[SP_MAX_COINBASE];
    size_t coinbase_prefix_len;
    uint8_t coinbase_suffix[SP_MAX_CB2];
    size_t coinbase_suffix_len;
};

struct sp_sv2_set_new_prev_hash {
    uint32_t channel_id;
    uint32_t job_id;
    uint8_t prev_hash[32];
    uint32_t min_ntime;
    uint32_t nbits;
};

struct sp_sv2_submit_standard {
    uint32_t channel_id;
    uint32_t sequence_num;
    uint32_t job_id;
    uint32_t nonce;
    uint32_t ntime;
    uint32_t version;
};

struct sp_sv2_submit_extended {
    struct sp_sv2_submit_standard base;
    uint8_t extranonce[32];
    size_t extranonce_len;
};

struct sp_sv2_update_channel {
    uint32_t channel_id;
    float nominal_hash_rate;
    uint8_t maximum_target[32];
};

struct sp_sv2_set_target {
    uint32_t channel_id;
    uint8_t max_target[32];
};

/* ------------------------------------------------------------------ */
/* Encoding (each writes header + payload)                             */
/* ------------------------------------------------------------------ */

int sp_sv2_encode_setup_connection(uint8_t *out, size_t cap, size_t *out_len,
                                  const struct sp_sv2_setup_connection *msg);
int sp_sv2_encode_setup_success(uint8_t *out, size_t cap, size_t *out_len,
                               uint16_t used_version, uint32_t flags);
int sp_sv2_encode_setup_error(uint8_t *out, size_t cap, size_t *out_len,
                             uint32_t flags, const char *code);
int sp_sv2_encode_open_standard_success(uint8_t *out, size_t cap, size_t *out_len,
                                       uint32_t request_id, uint32_t channel_id,
                                       const uint8_t target[32],
                                       const uint8_t *extranonce_prefix,
                                       size_t prefix_len, uint32_t group_id);
int sp_sv2_encode_open_extended_success(uint8_t *out, size_t cap, size_t *out_len,
                                       uint32_t request_id, uint32_t channel_id,
                                       const uint8_t target[32],
                                       uint16_t extranonce_size,
                                       const uint8_t *extranonce_prefix,
                                       size_t prefix_len, uint32_t group_id);
int sp_sv2_encode_open_channel_error(uint8_t *out, size_t cap, size_t *out_len,
                                    uint32_t request_id, const char *code);
int sp_sv2_encode_open_standard(uint8_t *out, size_t cap, size_t *out_len,
                               const struct sp_sv2_open_channel *m);
int sp_sv2_encode_open_extended(uint8_t *out, size_t cap, size_t *out_len,
                               const struct sp_sv2_open_extended_channel *m);
int sp_sv2_encode_new_job(uint8_t *out, size_t cap, size_t *out_len,
                         const struct sp_sv2_new_job *msg);
int sp_sv2_encode_new_extended_job(uint8_t *out, size_t cap, size_t *out_len,
                                  const struct sp_sv2_new_extended_job *msg);
int sp_sv2_encode_set_new_prev_hash(uint8_t *out, size_t cap, size_t *out_len,
                                   const struct sp_sv2_set_new_prev_hash *msg);
int sp_sv2_encode_submit_success(uint8_t *out, size_t cap, size_t *out_len,
                                uint32_t channel_id, uint32_t last_seq,
                                uint32_t count, uint64_t diff_sum);
int sp_sv2_encode_submit_error(uint8_t *out, size_t cap, size_t *out_len,
                              uint32_t channel_id, uint32_t seq, const char *code);
int sp_sv2_encode_set_target(uint8_t *out, size_t cap, size_t *out_len,
                            const struct sp_sv2_set_target *msg);
int sp_sv2_encode_update_channel_error(uint8_t *out, size_t cap, size_t *out_len,
                                      uint32_t channel_id, const char *code);
int sp_sv2_encode_set_extranonce_prefix(uint8_t *out, size_t cap, size_t *out_len,
                                       uint32_t channel_id,
                                       const uint8_t *prefix, size_t prefix_len);

/* ------------------------------------------------------------------ */
/* Decoding (payload only, header already stripped)                    */
/* ------------------------------------------------------------------ */

int sp_sv2_decode_setup_connection(const uint8_t *data, size_t len,
                                  struct sp_sv2_setup_connection *out);
int sp_sv2_decode_setup_success(const uint8_t *data, size_t len,
                               uint16_t *used_version, uint32_t *flags);
int sp_sv2_decode_setup_error(const uint8_t *data, size_t len, uint32_t *flags,
                             char *code, size_t code_cap);
int sp_sv2_decode_open_standard(const uint8_t *data, size_t len,
                               struct sp_sv2_open_channel *out);
int sp_sv2_decode_open_channel_error(const uint8_t *data, size_t len,
                                    uint32_t *request_id, char *code,
                                    size_t code_cap);
int sp_sv2_decode_open_extended(const uint8_t *data, size_t len,
                               struct sp_sv2_open_extended_channel *out);
int sp_sv2_decode_open_standard_success(const uint8_t *data, size_t len,
                                       uint32_t *request_id, uint32_t *channel_id,
                                       uint8_t target[32],
                                       uint8_t *prefix, size_t prefix_cap,
                                       size_t *prefix_len, uint32_t *group_id);
int sp_sv2_decode_open_extended_success(const uint8_t *data, size_t len,
                                       uint32_t *request_id, uint32_t *channel_id,
                                       uint8_t target[32],
                                       uint16_t *extranonce_size,
                                       uint8_t *prefix, size_t prefix_cap,
                                       size_t *prefix_len, uint32_t *group_id);
int sp_sv2_decode_new_job(const uint8_t *data, size_t len, struct sp_sv2_new_job *out);
int sp_sv2_decode_new_extended_job(const uint8_t *data, size_t len,
                                  struct sp_sv2_new_extended_job *out);
int sp_sv2_decode_set_new_prev_hash(const uint8_t *data, size_t len,
                                   struct sp_sv2_set_new_prev_hash *out);
int sp_sv2_decode_submit_standard(const uint8_t *data, size_t len,
                                 struct sp_sv2_submit_standard *out);
int sp_sv2_encode_submit_standard(uint8_t *out, size_t cap, size_t *out_len,
                                 const struct sp_sv2_submit_standard *m);
int sp_sv2_decode_submit_extended(const uint8_t *data, size_t len,
                                 struct sp_sv2_submit_extended *out);
int sp_sv2_encode_submit_extended(uint8_t *out, size_t cap, size_t *out_len,
                                 const struct sp_sv2_submit_extended *m);
int sp_sv2_decode_submit_success(const uint8_t *data, size_t len, uint32_t *channel_id,
                                uint32_t *last_seq, uint32_t *count,
                                uint64_t *diff_sum);
int sp_sv2_decode_submit_error(const uint8_t *data, size_t len, uint32_t *channel_id,
                              uint32_t *seq, char *code, size_t code_cap);
int sp_sv2_decode_update_channel(const uint8_t *data, size_t len,
                                struct sp_sv2_update_channel *out);
int sp_sv2_decode_set_target(const uint8_t *data, size_t len,
                            struct sp_sv2_set_target *out);
int sp_sv2_decode_set_custom_target(const uint8_t *data, size_t len,
                                   struct sp_sv2_set_target *out);
int sp_sv2_decode_close_channel(const uint8_t *data, size_t len, uint32_t *channel_id);
int sp_sv2_decode_update_channel_error(const uint8_t *data, size_t len,
                                      uint32_t *channel_id, char *code,
                                      size_t code_cap);

/* Header helpers. */
void sp_sv2_encode_header(uint8_t out[SP_SV2_HEADER_SIZE], uint16_t extension,
                          uint8_t msg_type, uint32_t length);
int sp_sv2_decode_header(const uint8_t in[SP_SV2_HEADER_SIZE], uint16_t *extension,
                        uint8_t *msg_type, uint32_t *length);
int sp_sv2_is_channel_message(uint8_t msg_type);

/* Wait for socket input or a session wakeup (eventfd written by the job
 * broadcaster). Returns 1 for socket input, 2 for a wakeup (the eventfd is
 * drained), 0 on timeout, -1 on error. wake_fd < 0 polls the socket only. */
int sp_sv2_wait_input(int fd, int wake_fd, int timeout_ms);

/* Fuzz the framing/decoders with pseudo-random data (>= iterations).
 * Returns 0. */
int sp_sv2_fuzz(unsigned iterations, uint64_t seed);

#endif /* SP_SV2_H */
