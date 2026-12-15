#include "sv2.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Writer                                                              */
/* ------------------------------------------------------------------ */

struct w {
    uint8_t *buf;
    size_t cap;
    size_t len;
    int err;
};

static void w_bytes(struct w *w, const void *data, size_t n)
{
    if (w->err || n > w->cap - w->len) {
        w->err = 1;
        return;
    }
    if (n != 0) {
        memcpy(w->buf + w->len, data, n);
    }
    w->len += n;
}

static void w_u8(struct w *w, uint8_t v)
{
    w_bytes(w, &v, 1);
}

static void w_u16(struct w *w, uint16_t v)
{
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    w_bytes(w, b, 2);
}

static void w_u32(struct w *w, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                    (uint8_t)(v >> 24)};
    w_bytes(w, b, 4);
}

static void w_u64(struct w *w, uint64_t v)
{
    uint8_t b[8];
    for (int i = 0; i < 8; i++) {
        b[i] = (uint8_t)(v >> (8 * i));
    }
    w_bytes(w, b, 8);
}

static void w_f32(struct w *w, float f)
{
    uint32_t v;
    memcpy(&v, &f, sizeof(v));
    w_u32(w, v);
}

static void w_bool(struct w *w, int v)
{
    w_u8(w, v ? 1 : 0);
}

static void w_b0_255(struct w *w, const char *s)
{
    size_t n = s != NULL ? strlen(s) : 0;
    if (n > 255) {
        w->err = 1;
        return;
    }
    w_u8(w, (uint8_t)n);
    w_bytes(w, s, n);
}

static void w_b0_32(struct w *w, const uint8_t *data, size_t n)
{
    if (n > 32) {
        w->err = 1;
        return;
    }
    w_u8(w, (uint8_t)n);
    w_bytes(w, data, n);
}

static void w_b0_64k(struct w *w, const uint8_t *data, size_t n)
{
    if (n > 65535) {
        w->err = 1;
        return;
    }
    w_u16(w, (uint16_t)n);
    w_bytes(w, data, n);
}

static void w_fixed(struct w *w, const uint8_t *data, size_t n)
{
    w_bytes(w, data, n);
}

static void w_option_u32(struct w *w, int has, uint32_t v)
{
    if (has) {
        w_u8(w, 1);
        w_u32(w, v);
    } else {
        w_u8(w, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Reader                                                              */
/* ------------------------------------------------------------------ */

struct r {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    int err;
};

static void r_bytes(struct r *r, uint8_t *out, size_t n)
{
    if (r->err || n > r->len - r->pos) {
        r->err = 1;
        if (out != NULL) {
            memset(out, 0, n);
        }
        return;
    }
    if (out != NULL && n != 0) {
        memcpy(out, r->buf + r->pos, n);
    }
    r->pos += n;
}

static uint8_t r_u8(struct r *r)
{
    uint8_t v = 0;
    r_bytes(r, &v, 1);
    return v;
}

static uint16_t r_u16(struct r *r)
{
    uint8_t b[2] = {0, 0};
    r_bytes(r, b, 2);
    return (uint16_t)(b[0] | ((uint16_t)b[1] << 8));
}

static uint32_t r_u32(struct r *r)
{
    uint8_t b[4] = {0, 0, 0, 0};
    r_bytes(r, b, 4);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
           ((uint32_t)b[3] << 24);
}

static uint64_t r_u64(struct r *r)
{
    uint8_t b[8] = {0};
    uint64_t v = 0;
    r_bytes(r, b, 8);
    for (int i = 0; i < 8; i++) {
        v |= (uint64_t)b[i] << (8 * i);
    }
    return v;
}

static float r_f32(struct r *r)
{
    uint32_t v = r_u32(r);
    float f;
    memcpy(&f, &v, sizeof(f));
    return f;
}

static int r_bool(struct r *r)
{
    return r_u8(r) != 0;
}

static int r_str(struct r *r, char *out, size_t cap, int max_len)
{
    uint8_t len = r_u8(r);
    if (r->err || len > max_len || len >= cap || len > r->len - r->pos) {
        if (out != NULL && cap > 0) {
            out[0] = '\0';
        }
        r->err = 1;
        return -1;
    }
    if (len != 0) {
        memcpy(out, r->buf + r->pos, len);
    }
    out[len] = '\0';
    r->pos += len;
    return 0;
}

static int r_b0_32(struct r *r, uint8_t *out, size_t cap, size_t *out_len)
{
    uint8_t len = r_u8(r);
    if (r->err || len > 32 || len > cap || len > r->len - r->pos) {
        r->err = 1;
        *out_len = 0;
        return -1;
    }
    r_bytes(r, out, len);
    *out_len = len;
    return r->err ? -1 : 0;
}

static int r_b0_64k(struct r *r, uint8_t *out, size_t cap, size_t *out_len)
{
    uint16_t len = r_u16(r);
    if (r->err || len > cap || len > r->len - r->pos) {
        r->err = 1;
        *out_len = 0;
        return -1;
    }
    r_bytes(r, out, len);
    *out_len = len;
    return r->err ? -1 : 0;
}

static void r_fixed(struct r *r, uint8_t *out, size_t n)
{
    r_bytes(r, out, n);
}

static int r_option_u32(struct r *r, int *has, uint32_t *v)
{
    uint8_t present = r_u8(r);
    if (r->err) {
        return -1;
    }
    if (present == 0) {
        *has = 0;
        *v = 0;
        return 0;
    }
    *has = 1;
    *v = r_u32(r);
    return r->err ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Header                                                              */
/* ------------------------------------------------------------------ */

void sp_sv2_encode_header(uint8_t out[SP_SV2_HEADER_SIZE], uint16_t extension,
                          uint8_t msg_type, uint32_t length)
{
    out[0] = (uint8_t)extension;
    out[1] = (uint8_t)(extension >> 8);
    out[2] = msg_type;
    out[3] = (uint8_t)length;
    out[4] = (uint8_t)(length >> 8);
    out[5] = (uint8_t)(length >> 16);
}

int sp_sv2_decode_header(const uint8_t in[SP_SV2_HEADER_SIZE], uint16_t *extension,
                        uint8_t *msg_type, uint32_t *length)
{
    *extension = (uint16_t)(in[0] | ((uint16_t)in[1] << 8));
    *msg_type = in[2];
    *length = (uint32_t)in[3] | ((uint32_t)in[4] << 8) | ((uint32_t)in[5] << 16);
    return *length > SP_SV2_MAX_MESSAGE ? -1 : 0;
}

int sp_sv2_is_channel_message(uint8_t msg_type)
{
    switch (msg_type) {
    case SP_SV2_MSG_CHANNEL_ENDPOINT_CHANGED:
    case SP_SV2_MSG_NEW_MINING_JOB:
    case SP_SV2_MSG_UPDATE_CHANNEL:
    case SP_SV2_MSG_UPDATE_CHANNEL_ERROR:
    case SP_SV2_MSG_CLOSE_CHANNEL:
    case SP_SV2_MSG_SET_EXTRANONCE_PREFIX:
    case SP_SV2_MSG_SUBMIT_SHARES_STANDARD:
    case SP_SV2_MSG_SUBMIT_SHARES_EXTENDED:
    case SP_SV2_MSG_SUBMIT_SHARES_SUCCESS:
    case SP_SV2_MSG_SUBMIT_SHARES_ERROR:
    case SP_SV2_MSG_NEW_EXTENDED_MINING_JOB:
    case SP_SV2_MSG_SET_NEW_PREV_HASH:
    case SP_SV2_MSG_SET_TARGET:
        return 1;
    default:
        return 0;
    }
}

static int finish(struct w *w, uint8_t *out, size_t cap, size_t *out_len,
                  uint8_t msg_type)
{
    if (w->err || cap < SP_SV2_HEADER_SIZE) {
        return -1;
    }
    sp_sv2_encode_header(out,
                         sp_sv2_is_channel_message(msg_type) ? SP_SV2_CHANNEL_BIT : 0,
                         msg_type, (uint32_t)w->len);
    *out_len = SP_SV2_HEADER_SIZE + w->len;
    return 0;
}

#define BEGIN(out, cap, type)                                                        \
    struct w w = {(out) + SP_SV2_HEADER_SIZE,                                         \
                  (cap) > SP_SV2_HEADER_SIZE ? (cap) - SP_SV2_HEADER_SIZE : 0, 0, 0}

/* ------------------------------------------------------------------ */
/* SetupConnection                                                     */
/* ------------------------------------------------------------------ */

int sp_sv2_encode_setup_connection(uint8_t *out, size_t cap, size_t *out_len,
                                  const struct sp_sv2_setup_connection *msg)
{
    BEGIN(out, cap, SP_SV2_MSG_SETUP_CONNECTION);
    w_u8(&w, msg->protocol);
    w_u16(&w, msg->min_version);
    w_u16(&w, msg->max_version);
    w_u32(&w, msg->flags);
    w_b0_255(&w, msg->endpoint);
    w_u16(&w, msg->endpoint_port);
    w_b0_255(&w, msg->vendor);
    w_b0_255(&w, msg->hardware);
    w_b0_255(&w, msg->firmware);
    w_b0_255(&w, msg->device);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SETUP_CONNECTION);
}

int sp_sv2_decode_setup_connection(const uint8_t *data, size_t len,
                                  struct sp_sv2_setup_connection *out)
{
    struct r r = {data, len, 0, 0};

    memset(out, 0, sizeof(*out));
    out->protocol = r_u8(&r);
    out->min_version = r_u16(&r);
    out->max_version = r_u16(&r);
    out->flags = r_u32(&r);
    (void)r_str(&r, out->endpoint, sizeof(out->endpoint), 255);
    out->endpoint_port = r_u16(&r);
    (void)r_str(&r, out->vendor, sizeof(out->vendor), 255);
    (void)r_str(&r, out->hardware, sizeof(out->hardware), 255);
    (void)r_str(&r, out->firmware, sizeof(out->firmware), 255);
    if (!r.err && r.pos < r.len) {
        (void)r_str(&r, out->device, sizeof(out->device), 255);
    }
    return r.err ? -1 : 0;
}

int sp_sv2_encode_setup_success(uint8_t *out, size_t cap, size_t *out_len,
                               uint16_t used_version, uint32_t flags)
{
    BEGIN(out, cap, SP_SV2_MSG_SETUP_CONNECTION_SUCCESS);
    w_u16(&w, used_version);
    w_u32(&w, flags);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SETUP_CONNECTION_SUCCESS);
}

int sp_sv2_decode_setup_success(const uint8_t *data, size_t len,
                               uint16_t *used_version, uint32_t *flags)
{
    struct r r = {data, len, 0, 0};
    *used_version = r_u16(&r);
    *flags = r_u32(&r);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_setup_error(uint8_t *out, size_t cap, size_t *out_len,
                             uint32_t flags, const char *code)
{
    BEGIN(out, cap, SP_SV2_MSG_SETUP_CONNECTION_ERROR);
    w_u32(&w, flags);
    w_b0_255(&w, code);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SETUP_CONNECTION_ERROR);
}

int sp_sv2_decode_setup_error(const uint8_t *data, size_t len, uint32_t *flags,
                             char *code, size_t code_cap)
{
    struct r r = {data, len, 0, 0};
    *flags = r_u32(&r);
    (void)r_str(&r, code, code_cap, 255);
    return r.err ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Channel open                                                        */
/* ------------------------------------------------------------------ */

static void w_open_channel(struct w *w, const struct sp_sv2_open_channel *m)
{
    w_u32(w, m->request_id);
    w_b0_255(w, m->user_identity);
    w_f32(w, m->nominal_hash_rate);
    w_fixed(w, m->max_target, 32);
}

int sp_sv2_decode_open_standard(const uint8_t *data, size_t len,
                               struct sp_sv2_open_channel *out)
{
    struct r r = {data, len, 0, 0};

    memset(out, 0, sizeof(*out));
    out->request_id = r_u32(&r);
    (void)r_str(&r, out->user_identity, sizeof(out->user_identity), 255);
    out->nominal_hash_rate = r_f32(&r);
    r_fixed(&r, out->max_target, 32);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_open_standard(uint8_t *out, size_t cap, size_t *out_len,
                               const struct sp_sv2_open_channel *m)
{
    BEGIN(out, cap, SP_SV2_MSG_OPEN_STANDARD_CHANNEL);
    w_open_channel(&w, m);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_OPEN_STANDARD_CHANNEL);
}

int sp_sv2_decode_open_extended(const uint8_t *data, size_t len,
                               struct sp_sv2_open_extended_channel *out)
{
    struct r r = {data, len, 0, 0};

    memset(out, 0, sizeof(*out));
    out->base.request_id = r_u32(&r);
    (void)r_str(&r, out->base.user_identity, sizeof(out->base.user_identity), 255);
    out->base.nominal_hash_rate = r_f32(&r);
    r_fixed(&r, out->base.max_target, 32);
    out->min_extranonce_size = r_u16(&r);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_open_extended(uint8_t *out, size_t cap, size_t *out_len,
                               const struct sp_sv2_open_extended_channel *m)
{
    BEGIN(out, cap, SP_SV2_MSG_OPEN_EXTENDED_CHANNEL);
    w_open_channel(&w, &m->base);
    w_u16(&w, m->min_extranonce_size);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_OPEN_EXTENDED_CHANNEL);
}

int sp_sv2_encode_open_standard_success(uint8_t *out, size_t cap, size_t *out_len,
                                       uint32_t request_id, uint32_t channel_id,
                                       const uint8_t target[32],
                                       const uint8_t *extranonce_prefix,
                                       size_t prefix_len, uint32_t group_id)
{
    BEGIN(out, cap, SP_SV2_MSG_OPEN_STANDARD_CHANNEL_SUCCESS);
    w_u32(&w, request_id);
    w_u32(&w, channel_id);
    w_fixed(&w, target, 32);
    w_b0_32(&w, extranonce_prefix, prefix_len);
    w_u32(&w, group_id);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_OPEN_STANDARD_CHANNEL_SUCCESS);
}

int sp_sv2_decode_open_standard_success(const uint8_t *data, size_t len,
                                       uint32_t *request_id, uint32_t *channel_id,
                                       uint8_t target[32],
                                       uint8_t *prefix, size_t prefix_cap,
                                       size_t *prefix_len, uint32_t *group_id)
{
    struct r r = {data, len, 0, 0};
    *request_id = r_u32(&r);
    *channel_id = r_u32(&r);
    r_fixed(&r, target, 32);
    (void)r_b0_32(&r, prefix, prefix_cap, prefix_len);
    *group_id = r_u32(&r);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_open_extended_success(uint8_t *out, size_t cap, size_t *out_len,
                                       uint32_t request_id, uint32_t channel_id,
                                       const uint8_t target[32],
                                       uint16_t extranonce_size,
                                       const uint8_t *extranonce_prefix,
                                       size_t prefix_len, uint32_t group_id)
{
    BEGIN(out, cap, SP_SV2_MSG_OPEN_EXTENDED_CHANNEL_SUCCESS);
    w_u32(&w, request_id);
    w_u32(&w, channel_id);
    w_fixed(&w, target, 32);
    w_u16(&w, extranonce_size);
    w_b0_32(&w, extranonce_prefix, prefix_len);
    w_u32(&w, group_id);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_OPEN_EXTENDED_CHANNEL_SUCCESS);
}

int sp_sv2_decode_open_extended_success(const uint8_t *data, size_t len,
                                       uint32_t *request_id, uint32_t *channel_id,
                                       uint8_t target[32],
                                       uint16_t *extranonce_size,
                                       uint8_t *prefix, size_t prefix_cap,
                                       size_t *prefix_len, uint32_t *group_id)
{
    struct r r = {data, len, 0, 0};
    *request_id = r_u32(&r);
    *channel_id = r_u32(&r);
    r_fixed(&r, target, 32);
    *extranonce_size = r_u16(&r);
    (void)r_b0_32(&r, prefix, prefix_cap, prefix_len);
    *group_id = r_u32(&r);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_open_channel_error(uint8_t *out, size_t cap, size_t *out_len,
                                    uint32_t request_id, const char *code)
{
    BEGIN(out, cap, SP_SV2_MSG_OPEN_MINING_CHANNEL_ERROR);
    w_u32(&w, request_id);
    w_b0_255(&w, code);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_OPEN_MINING_CHANNEL_ERROR);
}

int sp_sv2_decode_open_channel_error(const uint8_t *data, size_t len,
                                    uint32_t *request_id, char *code,
                                    size_t code_cap)
{
    struct r r = {data, len, 0, 0};
    *request_id = r_u32(&r);
    (void)r_str(&r, code, code_cap, 255);
    return r.err ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Jobs                                                                */
/* ------------------------------------------------------------------ */

int sp_sv2_encode_new_job(uint8_t *out, size_t cap, size_t *out_len,
                         const struct sp_sv2_new_job *msg)
{
    BEGIN(out, cap, SP_SV2_MSG_NEW_MINING_JOB);
    w_u32(&w, msg->channel_id);
    w_u32(&w, msg->job_id);
    w_option_u32(&w, msg->has_min_ntime, msg->min_ntime);
    w_u32(&w, msg->version);
    w_fixed(&w, msg->merkle_root, 32);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_NEW_MINING_JOB);
}

int sp_sv2_decode_new_job(const uint8_t *data, size_t len, struct sp_sv2_new_job *out)
{
    struct r r = {data, len, 0, 0};
    memset(out, 0, sizeof(*out));
    out->channel_id = r_u32(&r);
    out->job_id = r_u32(&r);
    (void)r_option_u32(&r, &out->has_min_ntime, &out->min_ntime);
    out->version = r_u32(&r);
    r_fixed(&r, out->merkle_root, 32);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_new_extended_job(uint8_t *out, size_t cap, size_t *out_len,
                                  const struct sp_sv2_new_extended_job *msg)
{
    BEGIN(out, cap, SP_SV2_MSG_NEW_EXTENDED_MINING_JOB);
    w_u32(&w, msg->channel_id);
    w_u32(&w, msg->job_id);
    w_option_u32(&w, msg->has_min_ntime, msg->min_ntime);
    w_u32(&w, msg->version);
    w_bool(&w, msg->version_rolling_allowed);
    if (msg->merkle_count > 255) {
        w.err = 1;
    } else {
        w_u8(&w, (uint8_t)msg->merkle_count);
        for (size_t i = 0; i < msg->merkle_count; i++) {
            w_fixed(&w, msg->merkle_path[i], 32);
        }
    }
    w_b0_64k(&w, msg->coinbase_prefix, msg->coinbase_prefix_len);
    w_b0_64k(&w, msg->coinbase_suffix, msg->coinbase_suffix_len);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_NEW_EXTENDED_MINING_JOB);
}

int sp_sv2_decode_new_extended_job(const uint8_t *data, size_t len,
                                  struct sp_sv2_new_extended_job *out)
{
    struct r r = {data, len, 0, 0};

    memset(out, 0, sizeof(*out));
    out->channel_id = r_u32(&r);
    out->job_id = r_u32(&r);
    (void)r_option_u32(&r, &out->has_min_ntime, &out->min_ntime);
    out->version = r_u32(&r);
    out->version_rolling_allowed = r_bool(&r);
    {
        uint8_t count = r_u8(&r);
        if (count > SP_SV2_MAX_MERKLE) {
            r.err = 1;
            count = 0;
        }
        out->merkle_count = count;
        for (size_t i = 0; i < out->merkle_count; i++) {
            r_fixed(&r, out->merkle_path[i], 32);
        }
    }
    (void)r_b0_64k(&r, out->coinbase_prefix, sizeof(out->coinbase_prefix),
                   &out->coinbase_prefix_len);
    (void)r_b0_64k(&r, out->coinbase_suffix, sizeof(out->coinbase_suffix),
                   &out->coinbase_suffix_len);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_set_new_prev_hash(uint8_t *out, size_t cap, size_t *out_len,
                                   const struct sp_sv2_set_new_prev_hash *msg)
{
    BEGIN(out, cap, SP_SV2_MSG_SET_NEW_PREV_HASH);
    w_u32(&w, msg->channel_id);
    w_u32(&w, msg->job_id);
    w_fixed(&w, msg->prev_hash, 32);
    w_u32(&w, msg->min_ntime);
    w_u32(&w, msg->nbits);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SET_NEW_PREV_HASH);
}

int sp_sv2_decode_set_new_prev_hash(const uint8_t *data, size_t len,
                                   struct sp_sv2_set_new_prev_hash *out)
{
    struct r r = {data, len, 0, 0};
    memset(out, 0, sizeof(*out));
    out->channel_id = r_u32(&r);
    out->job_id = r_u32(&r);
    r_fixed(&r, out->prev_hash, 32);
    out->min_ntime = r_u32(&r);
    out->nbits = r_u32(&r);
    return r.err ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Shares                                                              */
/* ------------------------------------------------------------------ */

static void w_submit_base(struct w *w, const struct sp_sv2_submit_standard *m)
{
    w_u32(w, m->channel_id);
    w_u32(w, m->sequence_num);
    w_u32(w, m->job_id);
    w_u32(w, m->nonce);
    w_u32(w, m->ntime);
    w_u32(w, m->version);
}

int sp_sv2_encode_submit_standard(uint8_t *out, size_t cap, size_t *out_len,
                                 const struct sp_sv2_submit_standard *m)
{
    BEGIN(out, cap, SP_SV2_MSG_SUBMIT_SHARES_STANDARD);
    w_submit_base(&w, m);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SUBMIT_SHARES_STANDARD);
}

int sp_sv2_decode_submit_standard(const uint8_t *data, size_t len,
                                 struct sp_sv2_submit_standard *out)
{
    struct r r = {data, len, 0, 0};
    memset(out, 0, sizeof(*out));
    out->channel_id = r_u32(&r);
    out->sequence_num = r_u32(&r);
    out->job_id = r_u32(&r);
    out->nonce = r_u32(&r);
    out->ntime = r_u32(&r);
    out->version = r_u32(&r);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_submit_extended(uint8_t *out, size_t cap, size_t *out_len,
                                 const struct sp_sv2_submit_extended *m)
{
    BEGIN(out, cap, SP_SV2_MSG_SUBMIT_SHARES_EXTENDED);
    w_submit_base(&w, &m->base);
    w_b0_32(&w, m->extranonce, m->extranonce_len);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SUBMIT_SHARES_EXTENDED);
}

int sp_sv2_decode_submit_extended(const uint8_t *data, size_t len,
                                 struct sp_sv2_submit_extended *out)
{
    struct r r = {data, len, 0, 0};
    memset(out, 0, sizeof(*out));
    out->base.channel_id = r_u32(&r);
    out->base.sequence_num = r_u32(&r);
    out->base.job_id = r_u32(&r);
    out->base.nonce = r_u32(&r);
    out->base.ntime = r_u32(&r);
    out->base.version = r_u32(&r);
    (void)r_b0_32(&r, out->extranonce, sizeof(out->extranonce), &out->extranonce_len);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_submit_success(uint8_t *out, size_t cap, size_t *out_len,
                                uint32_t channel_id, uint32_t last_seq,
                                uint32_t count, uint64_t diff_sum)
{
    BEGIN(out, cap, SP_SV2_MSG_SUBMIT_SHARES_SUCCESS);
    w_u32(&w, channel_id);
    w_u32(&w, last_seq);
    w_u32(&w, count);
    w_u64(&w, diff_sum);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SUBMIT_SHARES_SUCCESS);
}

int sp_sv2_decode_submit_success(const uint8_t *data, size_t len, uint32_t *channel_id,
                                uint32_t *last_seq, uint32_t *count,
                                uint64_t *diff_sum)
{
    struct r r = {data, len, 0, 0};
    *channel_id = r_u32(&r);
    *last_seq = r_u32(&r);
    *count = r_u32(&r);
    *diff_sum = r_u64(&r);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_submit_error(uint8_t *out, size_t cap, size_t *out_len,
                              uint32_t channel_id, uint32_t seq, const char *code)
{
    BEGIN(out, cap, SP_SV2_MSG_SUBMIT_SHARES_ERROR);
    w_u32(&w, channel_id);
    w_u32(&w, seq);
    w_b0_255(&w, code);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SUBMIT_SHARES_ERROR);
}

int sp_sv2_decode_submit_error(const uint8_t *data, size_t len, uint32_t *channel_id,
                              uint32_t *seq, char *code, size_t code_cap)
{
    struct r r = {data, len, 0, 0};
    *channel_id = r_u32(&r);
    *seq = r_u32(&r);
    (void)r_str(&r, code, code_cap, 255);
    return r.err ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Targets / channel management                                        */
/* ------------------------------------------------------------------ */

int sp_sv2_encode_set_target(uint8_t *out, size_t cap, size_t *out_len,
                            const struct sp_sv2_set_target *msg)
{
    BEGIN(out, cap, SP_SV2_MSG_SET_TARGET);
    w_u32(&w, msg->channel_id);
    w_fixed(&w, msg->max_target, 32);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SET_TARGET);
}

int sp_sv2_decode_set_target(const uint8_t *data, size_t len,
                            struct sp_sv2_set_target *out)
{
    struct r r = {data, len, 0, 0};
    memset(out, 0, sizeof(*out));
    out->channel_id = r_u32(&r);
    r_fixed(&r, out->max_target, 32);
    return r.err ? -1 : 0;
}

int sp_sv2_decode_set_custom_target(const uint8_t *data, size_t len,
                                   struct sp_sv2_set_target *out)
{
    return sp_sv2_decode_set_target(data, len, out);
}

int sp_sv2_decode_update_channel(const uint8_t *data, size_t len,
                                struct sp_sv2_update_channel *out)
{
    struct r r = {data, len, 0, 0};
    memset(out, 0, sizeof(*out));
    out->channel_id = r_u32(&r);
    out->nominal_hash_rate = r_f32(&r);
    r_fixed(&r, out->maximum_target, 32);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_update_channel_error(uint8_t *out, size_t cap, size_t *out_len,
                                      uint32_t channel_id, const char *code)
{
    BEGIN(out, cap, SP_SV2_MSG_UPDATE_CHANNEL_ERROR);
    w_u32(&w, channel_id);
    w_b0_255(&w, code);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_UPDATE_CHANNEL_ERROR);
}

int sp_sv2_decode_update_channel_error(const uint8_t *data, size_t len,
                                      uint32_t *channel_id, char *code,
                                      size_t code_cap)
{
    struct r r = {data, len, 0, 0};
    *channel_id = r_u32(&r);
    (void)r_str(&r, code, code_cap, 255);
    return r.err ? -1 : 0;
}

int sp_sv2_decode_close_channel(const uint8_t *data, size_t len, uint32_t *channel_id)
{
    struct r r = {data, len, 0, 0};
    *channel_id = r_u32(&r);
    return r.err ? -1 : 0;
}

int sp_sv2_encode_set_extranonce_prefix(uint8_t *out, size_t cap, size_t *out_len,
                                       uint32_t channel_id, const uint8_t *prefix,
                                       size_t prefix_len)
{
    BEGIN(out, cap, SP_SV2_MSG_SET_EXTRANONCE_PREFIX);
    w_u32(&w, channel_id);
    w_b0_32(&w, prefix, prefix_len);
    return finish(&w, out, cap, out_len, SP_SV2_MSG_SET_EXTRANONCE_PREFIX);
}

/* ------------------------------------------------------------------ */
/* Fuzz                                                                */
/* ------------------------------------------------------------------ */

static uint64_t fuzz_next(uint64_t *state)
{
    uint64_t x = *state;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

int sp_sv2_fuzz(unsigned iterations, uint64_t seed)
{
    uint64_t rng = seed != 0 ? seed : 0x9e3779b97f4a7c15ULL;
    uint8_t good[4][512];
    size_t good_len[4] = {0, 0, 0, 0};
    uint8_t buf[2048];

    /* Seed the corpus with valid encodings of representative messages. */
    {
        struct sp_sv2_setup_connection sc;
        struct sp_sv2_open_channel oc;
        struct sp_sv2_new_job nj;
        struct sp_sv2_submit_standard ss;

        memset(&sc, 0, sizeof(sc));
        sc.protocol = SP_SV2_PROTOCOL_MINING;
        sc.min_version = 2;
        sc.max_version = 2;
        sc.flags = 1;
        snprintf(sc.endpoint, sizeof(sc.endpoint), "127.0.0.1");
        sc.endpoint_port = 3333;
        snprintf(sc.vendor, sizeof(sc.vendor), "fuzz");
        snprintf(sc.hardware, sizeof(sc.hardware), "cpu");
        snprintf(sc.firmware, sizeof(sc.firmware), "1");
        snprintf(sc.device, sizeof(sc.device), "dev");
        (void)sp_sv2_encode_setup_connection(good[0], sizeof(good[0]), &good_len[0],
                                            &sc);

        memset(&oc, 0, sizeof(oc));
        oc.request_id = 1;
        snprintf(oc.user_identity, sizeof(oc.user_identity), "wallet.worker");
        oc.nominal_hash_rate = 1000.0f;
        (void)sp_sv2_encode_open_standard(good[1], sizeof(good[1]), &good_len[1], &oc);

        memset(&nj, 0, sizeof(nj));
        nj.channel_id = 1;
        nj.job_id = 1;
        nj.has_min_ntime = 1;
        nj.min_ntime = 0x65b00000;
        nj.version = 0x20000000;
        (void)sp_sv2_encode_new_job(good[2], sizeof(good[2]), &good_len[2], &nj);

        memset(&ss, 0, sizeof(ss));
        ss.channel_id = 1;
        ss.sequence_num = 1;
        ss.job_id = 1;
        (void)sp_sv2_encode_submit_standard(good[3], sizeof(good[3]), &good_len[3],
                                           &ss);
    }

    for (unsigned it = 0; it < iterations; it++) {
        uint64_t r = fuzz_next(&rng);
        size_t len;

        if ((r & 3) != 0) {
            unsigned pick = (unsigned)(fuzz_next(&rng) % 4);
            len = good_len[pick];
            if (len > sizeof(buf)) {
                len = sizeof(buf);
            }
            memcpy(buf, good[pick], len);
            unsigned muts = (unsigned)(fuzz_next(&rng) % 6);
            for (unsigned m = 0; m < muts && len > 0; m++) {
                size_t pos = (size_t)(fuzz_next(&rng) % len);
                buf[pos] = (uint8_t)fuzz_next(&rng);
            }
        } else {
            len = (size_t)(fuzz_next(&rng) % sizeof(buf));
            for (size_t i = 0; i < len; i++) {
                buf[i] = (uint8_t)fuzz_next(&rng);
            }
        }

        if (len >= SP_SV2_HEADER_SIZE) {
            uint16_t ext;
            uint8_t type;
            uint32_t msg_len;
            (void)sp_sv2_decode_header(buf, &ext, &type, &msg_len);
        }
        /* exercise the decoders with the whole buffer as payload */
        if (len == 0) {
            continue; /* buf[0] would be uninitialized */
        }
        {
            struct sp_sv2_setup_connection sc;
            struct sp_sv2_open_channel oc;
            struct sp_sv2_open_extended_channel oec;
            struct sp_sv2_new_job nj;
            struct sp_sv2_new_extended_job nej;
            struct sp_sv2_set_new_prev_hash ph;
            struct sp_sv2_submit_standard ss;
            struct sp_sv2_submit_extended se;
            struct sp_sv2_update_channel uc;
            struct sp_sv2_set_target st;
            uint32_t u32a, u32b;
            uint64_t u64;
            uint16_t u16;
            uint32_t flags;
            char code[256];
            uint8_t target[32];
            uint8_t prefix[32];
            size_t prefix_len;

            switch (buf[0] % 14) {
            case 0:
                (void)sp_sv2_decode_setup_connection(buf, len, &sc);
                break;
            case 1:
                (void)sp_sv2_decode_open_standard(buf, len, &oc);
                break;
            case 2:
                (void)sp_sv2_decode_open_extended(buf, len, &oec);
                break;
            case 3:
                (void)sp_sv2_decode_new_job(buf, len, &nj);
                break;
            case 4:
                (void)sp_sv2_decode_new_extended_job(buf, len, &nej);
                break;
            case 5:
                (void)sp_sv2_decode_set_new_prev_hash(buf, len, &ph);
                break;
            case 6:
                (void)sp_sv2_decode_submit_standard(buf, len, &ss);
                break;
            case 7:
                (void)sp_sv2_decode_submit_extended(buf, len, &se);
                break;
            case 8:
                (void)sp_sv2_decode_update_channel(buf, len, &uc);
                break;
            case 9:
                (void)sp_sv2_decode_set_target(buf, len, &st);
                break;
            case 10:
                (void)sp_sv2_decode_setup_success(buf, len, &u16, &flags);
                break;
            case 11:
                (void)sp_sv2_decode_submit_success(buf, len, &u32a, &u32b, &u32a,
                                                  &u64);
                break;
            case 12:
                (void)sp_sv2_decode_submit_error(buf, len, &u32a, &u32b, code,
                                                sizeof(code));
                break;
            default:
                (void)sp_sv2_decode_open_standard_success(buf, len, &u32a, &u32b,
                                                         target, prefix,
                                                         sizeof(prefix),
                                                         &prefix_len, &u32a);
                break;
            }
        }
    }
    return 0;
}
