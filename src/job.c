#include "job.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <json-c/json.h>

#define SP_MAX_TXIDS 100000

/* Witness commitments only apply to SegWit coins (BCH/XEC explicitly not). */
static int sp_coin_supports_segwit(const char *symbol)
{
    if (symbol == NULL) {
        return 1;
    }
    return strncmp(symbol, "BCH", 3) != 0 && strncmp(symbol, "XEC", 3) != 0;
}

static void reverse32(const uint8_t in[SP_SHA256_LEN], uint8_t out[SP_SHA256_LEN])
{
    for (size_t i = 0; i < SP_SHA256_LEN; i++) {
        out[i] = in[SP_SHA256_LEN - 1 - i];
    }
}

static int hex_to_exact(const char *hex, size_t want_bytes, uint8_t *out,
                        size_t out_cap)
{
    size_t n = 0;

    if (hex == NULL || strlen(hex) != want_bytes * 2) {
        return -1;
    }
    if (sp_hex_decode(hex, strlen(hex), out, out_cap, &n) != 0 || n != want_bytes) {
        return -1;
    }
    return 0;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void put_le64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (8 * i)) & 0xff);
    }
}

static size_t put_varint(uint8_t *out, uint64_t v)
{
    if (v < 0xfd) {
        out[0] = (uint8_t)v;
        return 1;
    }
    if (v <= 0xffff) {
        out[0] = 0xfd;
        out[1] = (uint8_t)(v & 0xff);
        out[2] = (uint8_t)((v >> 8) & 0xff);
        return 3;
    }
    if (v <= 0xffffffffu) {
        out[0] = 0xfe;
        put_le32(out + 1, (uint32_t)v);
        return 5;
    }
    out[0] = 0xff;
    put_le64(out + 1, v);
    return 9;
}

/* Bounded writer for the coinbase2 half. Every value copied into the
 * coinbase (reward, witness commitment, XEC fund outputs, DigiDollar oracle
 * script) is checked against the fixed buffer instead of trusting sizes. */
struct cb2_writer {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    int err;
};

static void cb2_bytes(struct cb2_writer *w, const void *data, size_t n)
{
    if (w->err || n > w->cap - w->pos) {
        w->err = 1;
        return;
    }
    if (n != 0) {
        memcpy(w->buf + w->pos, data, n);
    }
    w->pos += n;
}

static void cb2_le32(struct cb2_writer *w, uint32_t v)
{
    uint8_t b[4];
    put_le32(b, v);
    cb2_bytes(w, b, sizeof(b));
}

static void cb2_le64(struct cb2_writer *w, uint64_t v)
{
    uint8_t b[8];
    put_le64(b, v);
    cb2_bytes(w, b, sizeof(b));
}

static void cb2_varint(struct cb2_writer *w, uint64_t v)
{
    uint8_t b[9];
    size_t n = put_varint(b, v);
    cb2_bytes(w, b, n);
}

/* push a data element into a script; returns bytes written or (size_t)-1 */
static size_t script_push(uint8_t *out, size_t cap, const uint8_t *data, size_t len)
{
    size_t need;

    if (len <= 75) {
        need = 1 + len;
        if (need > cap) {
            return (size_t)-1;
        }
        out[0] = (uint8_t)len;
        memcpy(out + 1, data, len);
        return need;
    }
    if (len <= 255) {
        need = 2 + len;
        if (need > cap) {
            return (size_t)-1;
        }
        out[0] = 0x4c;
        out[1] = (uint8_t)len;
        memcpy(out + 2, data, len);
        return need;
    }
    return (size_t)-1;
}

/* ------------------------------------------------------------------ */
/* Address decoding                                                    */
/* ------------------------------------------------------------------ */

static int base58_decode(const char *s, uint8_t *out, size_t cap, size_t *out_len)
{
    static const char alphabet[] =
        "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
    uint8_t le[64] = {0};
    size_t n = 0;
    size_t leading = 0;
    size_t total;

    for (const char *p = s; *p != '\0'; p++) {
        const char *pos = strchr(alphabet, *p);
        int carry;
        if (pos == NULL) {
            return -1;
        }
        carry = (int)(pos - alphabet);
        for (size_t i = 0; i < n; i++) {
            int v = le[i] * 58 + carry;
            le[i] = (uint8_t)(v & 0xff);
            carry = v >> 8;
        }
        while (carry != 0) {
            if (n >= sizeof(le)) {
                return -1;
            }
            le[n++] = (uint8_t)(carry & 0xff);
            carry >>= 8;
        }
    }
    while (s[leading] == '1') {
        leading++;
    }
    total = n + leading;
    if (total > cap || total == 0) {
        return -1;
    }
    memset(out, 0, leading);
    for (size_t i = 0; i < n; i++) {
        out[leading + i] = le[n - 1 - i];
    }
    *out_len = total;
    return 0;
}

static uint32_t bech32_polymod_step(uint32_t chk, uint8_t value)
{
    static const uint32_t gen[5] = {0x3b6a57b2, 0x26508e6d, 0x1ea119fa,
                                    0x3d4233dd, 0x2a1462b3};
    uint8_t top = (uint8_t)(chk >> 25);
    chk = ((chk & 0x1ffffff) << 5) ^ value;
    for (int i = 0; i < 5; i++) {
        if ((top >> i) & 1) {
            chk ^= gen[i];
        }
    }
    return chk;
}

static int bech32_hrp_expand(const char *hrp, uint32_t *chk)
{
    size_t len = strlen(hrp);

    for (size_t i = 0; i < len; i++) {
        *chk = bech32_polymod_step(*chk, (uint8_t)(hrp[i] >> 5));
    }
    *chk = bech32_polymod_step(*chk, 0);
    for (size_t i = 0; i < len; i++) {
        *chk = bech32_polymod_step(*chk, (uint8_t)(hrp[i] & 0x1f));
    }
    return 0;
}

static int convert_bits(const uint8_t *in, size_t in_len, int from, int to,
                        uint8_t *out, size_t out_cap, size_t *out_len)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;
    uint32_t maxv = (1u << to) - 1;

    for (size_t i = 0; i < in_len; i++) {
        if ((in[i] >> from) != 0) {
            return -1;
        }
        acc = (acc << from) | in[i];
        bits += from;
        while (bits >= to) {
            bits -= to;
            if (o >= out_cap) {
                return -1;
            }
            out[o++] = (uint8_t)((acc >> bits) & maxv);
        }
    }
    if (bits >= from || ((acc << (to - bits)) & maxv) != 0) {
        return -1;
    }
    *out_len = o;
    return 0;
}

static int bech32_decode_script(const char *addr, uint8_t *script, size_t cap,
                                size_t *script_len)
{
    static const char charset[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";
    char lower[128];
    size_t len = strlen(addr);
    size_t sep;
    uint32_t chk = 1;
    uint8_t data[128];
    size_t data_len = 0;
    uint8_t program[64];
    size_t program_len = 0;
    int witver;
    int bech32m;

    if (len < 8 || len >= sizeof(lower)) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        if (addr[i] >= 'A' && addr[i] <= 'Z') {
            lower[i] = (char)(addr[i] - 'A' + 'a');
        } else {
            lower[i] = addr[i];
        }
        if (lower[i] < 33 || lower[i] > 126) {
            return -1;
        }
    }
    lower[len] = '\0';
    sep = len;
    while (sep > 0 && lower[sep - 1] != '1') {
        sep--;
    }
    if (sep == 0 || sep < 1 || sep + 7 > len) {
        return -1;
    }
    lower[sep - 1] = '\0';

    (void)bech32_hrp_expand(lower, &chk);
    for (size_t i = sep; i < len; i++) {
        const char *p = strchr(charset, lower[i]);
        if (p == NULL) {
            return -1;
        }
        data[data_len++] = (uint8_t)(p - charset);
        chk = bech32_polymod_step(chk, data[data_len - 1]);
    }
    bech32m = chk == 0x2bc830a3;
    if (chk != 1 && !bech32m) {
        return -1;
    }
    if (data_len < 7) {
        return -1;
    }
    witver = data[0];
    if (witver > 16) {
        return -1;
    }
    if (witver == 0 && bech32m) {
        return -1;
    }
    if (witver != 0 && !bech32m) {
        return -1;
    }
    if (convert_bits(data + 1, data_len - 7, 5, 8, program, sizeof(program),
                     &program_len) != 0) {
        return -1;
    }
    if (program_len < 2 || program_len > 40) {
        return -1;
    }
    if (witver == 0 && program_len != 20 && program_len != 32) {
        return -1;
    }
    if (cap < program_len + 2) {
        return -1;
    }
    script[0] = witver == 0 ? 0x00 : (uint8_t)(0x50 + witver);
    script[1] = (uint8_t)program_len;
    memcpy(script + 2, program, program_len);
    *script_len = program_len + 2;
    return 0;
}

static void base58_versions(const char *symbol, uint8_t *p2pkh, uint8_t *p2sh)
{
    *p2pkh = 0x00;
    *p2sh = 0x05;
    if (symbol != NULL && strncmp(symbol, "DGB", 3) == 0) {
        *p2pkh = 0x1e;
        *p2sh = 0x3f;
    }
}

static uint64_t cashaddr_polymod_step(uint64_t chk, uint8_t value)
{
    static const uint64_t gen[5] = {0x98f2bc8e61ULL, 0x79b76d99e2ULL,
                                   0xf33e5fb3c4ULL, 0xae2eabe2a8ULL,
                                   0x1e4f43e470ULL};
    uint8_t top = (uint8_t)(chk >> 35);

    chk = ((chk & 0x07ffffffffULL) << 5) ^ value;
    for (int i = 0; i < 5; i++) {
        if (((top >> i) & 1) != 0) {
            chk ^= gen[i];
        }
    }
    return chk;
}

static int cashaddr_decode_script(const char *addr, const char *symbol,
                                  uint8_t *script, size_t cap, size_t *script_len)
{
    static const char charset[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";
    static const size_t hash_sizes[8] = {20, 24, 28, 32, 40, 48, 56, 64};
    char lower[160];
    char prefix[48];
    const char *payload;
    const char *colon;
    uint64_t chk = 1;
    uint8_t data[160];
    size_t data_len = 0;
    uint8_t prog[80];
    size_t prog_len = 0;
    size_t len = strlen(addr);
    uint8_t version;
    uint8_t type;
    size_t hash_len;

    if (len == 0 || len >= sizeof(lower)) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)addr[i];
        if (c < 33 || c > 126) {
            return -1;
        }
        lower[i] = (char)tolower(c);
    }
    lower[len] = '\0';
    colon = strchr(lower, ':');
    if (colon != NULL) {
        size_t plen = (size_t)(colon - lower);
        if (plen == 0 || plen >= sizeof(prefix)) {
            return -1;
        }
        memcpy(prefix, lower, plen);
        prefix[plen] = '\0';
        payload = colon + 1;
    } else {
        const char *def = (symbol != NULL && strncmp(symbol, "XEC", 3) == 0)
                              ? "ecash"
                              : "bitcoincash";
        snprintf(prefix, sizeof(prefix), "%s", def);
        payload = lower;
    }
    for (const char *p = prefix; *p != '\0'; p++) {
        chk = cashaddr_polymod_step(chk, (uint8_t)((unsigned char)*p & 0x1f));
    }
    chk = cashaddr_polymod_step(chk, 0);
    for (const char *p = payload; *p != '\0'; p++) {
        const char *pos = strchr(charset, *p);
        if (pos == NULL || data_len >= sizeof(data)) {
            return -1;
        }
        data[data_len] = (uint8_t)(pos - charset);
        chk = cashaddr_polymod_step(chk, data[data_len]);
        data_len++;
    }
    if (data_len < 9 || chk != 1) {
        return -1;
    }
    data_len -= 8; /* checksum */
    if (convert_bits(data, data_len, 5, 8, prog, sizeof(prog), &prog_len) != 0 ||
        prog_len < 2) {
        return -1;
    }
    version = prog[0];
    if ((version & 0x80) != 0) {
        return -1;
    }
    type = (uint8_t)(version >> 3);
    hash_len = hash_sizes[version & 0x07];
    if (type > 1 || prog_len - 1 != hash_len) {
        return -1;
    }
    if (type == 0) {
        if (cap < 25 || hash_len != 20) {
            return -1;
        }
        script[0] = 0x76;
        script[1] = 0xa9;
        script[2] = 0x14;
        memcpy(script + 3, prog + 1, 20);
        script[23] = 0x88;
        script[24] = 0xac;
        *script_len = 25;
    } else {
        if (cap < 23 || hash_len != 20) {
            return -1;
        }
        script[0] = 0xa9;
        script[1] = 0x14;
        memcpy(script + 2, prog + 1, 20);
        script[22] = 0x87;
        *script_len = 23;
    }
    return 0;
}

static int base58_decode_script(const char *address, const char *symbol,
                                uint8_t *script, size_t cap, size_t *script_len)
{
    uint8_t raw[64];
    size_t raw_len = 0;
    uint8_t check[SP_SHA256_LEN];
    uint8_t p2pkh = 0x00;
    uint8_t p2sh = 0x05;

    base58_versions(symbol, &p2pkh, &p2sh);
    if (base58_decode(address, raw, sizeof(raw), &raw_len) != 0 || raw_len < 5) {
        return -1;
    }
    {
        size_t payload = raw_len - 4;
        if (sp_sha256d(raw, payload, check) != 0 ||
            memcmp(check, raw + payload, 4) != 0 || payload != 21) {
            return -1;
        }
    }
    if (raw[0] == p2pkh) {
        if (cap < 25) {
            return -1;
        }
        script[0] = 0x76;
        script[1] = 0xa9;
        script[2] = 0x14;
        memcpy(script + 3, raw + 1, 20);
        script[23] = 0x88;
        script[24] = 0xac;
        *script_len = 25;
        return 0;
    }
    if (raw[0] == p2sh) {
        if (cap < 23) {
            return -1;
        }
        script[0] = 0xa9;
        script[1] = 0x14;
        memcpy(script + 2, raw + 1, 20);
        script[22] = 0x87;
        *script_len = 23;
        return 0;
    }
    return -1;
}

int sp_address_to_script(const char *address, const char *symbol, uint8_t *script,
                         size_t cap, size_t *script_len)
{
    if (address == NULL || script == NULL || script_len == NULL) {
        return -1;
    }
    if (base58_decode_script(address, symbol, script, cap, script_len) == 0) {
        return 0;
    }
    if (bech32_decode_script(address, script, cap, script_len) == 0) {
        return 0;
    }
    return cashaddr_decode_script(address, symbol, script, cap, script_len);
}

int sp_gbt_params_for_symbol(const char *symbol, char *out, size_t cap)
{
    int n;

    if (symbol == NULL || out == NULL || cap == 0) {
        return -1;
    }
    if (strncmp(symbol, "DGB", 3) == 0) {
        n = snprintf(out, cap,
                     "[{\"rules\":[\"segwit\",\"digidollar-oracle\"]},\"sha256d\"]");
    } else if (strncmp(symbol, "XEC", 3) == 0 || strncmp(symbol, "BCH", 3) == 0) {
        n = snprintf(out, cap, "[{\"rules\":[]}]");
    } else {
        n = snprintf(out, cap, "[{\"rules\":[\"segwit\"]}]");
    }
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Job manager                                                         */
/* ------------------------------------------------------------------ */

int sp_job_manager_init(struct sp_job_manager *jm, struct sp_coin *coin,
                        struct sp_logger *log)
{
    if (jm == NULL || coin == NULL) {
        return -1;
    }
    memset(jm, 0, sizeof(*jm));
    jm->coin = coin;
    jm->log = log;
    if (pthread_rwlock_init(&jm->lock, NULL) != 0) {
        return -1;
    }
    if (pthread_mutex_init(&jm->refresh_lock, NULL) != 0) {
        pthread_rwlock_destroy(&jm->lock);
        return -1;
    }
    return 0;
}

void sp_job_manager_destroy(struct sp_job_manager *jm)
{
    if (jm == NULL) {
        return;
    }
    for (size_t i = 0; i < SP_JOB_HISTORY; i++) {
        if (jm->history[i].gbt != NULL) {
            json_object_put(jm->history[i].gbt);
            jm->history[i].gbt = NULL;
        }
    }
    if (jm->gbt != NULL) {
        json_object_put(jm->gbt);
        jm->gbt = NULL;
    }
    pthread_mutex_destroy(&jm->refresh_lock);
    pthread_rwlock_destroy(&jm->lock);
}

int sp_job_manager_load_static(struct sp_job_manager *jm)
{
    struct sp_test_template *t;
    struct sp_job j;
    struct sp_target target;

    if (jm == NULL || jm->coin == NULL) {
        return -1;
    }
    t = &jm->coin->test_template;
    if (!t->enabled) {
        return -1;
    }
    memset(&j, 0, sizeof(j));
    snprintf(j.id, sizeof(j.id), "%s", t->job_id);
    snprintf(j.prevhash_hex, sizeof(j.prevhash_hex), "%s", t->prevhash);
    if (sp_hex_decode(j.prevhash_hex, strlen(j.prevhash_hex), j.prevhash,
                      sizeof(j.prevhash), NULL) != 0) {
        return -1;
    }
    {
        size_t n = 0;
        if (sp_hex_decode(t->coinb1, strlen(t->coinb1), j.coinb1, sizeof(j.coinb1),
                          &n) != 0) {
            return -1;
        }
        j.coinb1_len = n;
        sp_hex_encode(j.coinb1, n, j.coinb1_hex);
        if (sp_hex_decode(t->coinb2, strlen(t->coinb2), j.coinb2, sizeof(j.coinb2),
                          &n) != 0) {
            return -1;
        }
        j.coinb2_len = n;
        sp_hex_encode(j.coinb2, n, j.coinb2_hex);
    }
    j.merkle_count = t->merkle_count;
    if (j.merkle_count > SP_MAX_MERKLE) {
        return -1; /* config validation already enforces this; keep the array bound */
    }
    for (size_t i = 0; i < t->merkle_count; i++) {
        if (sp_hex_decode(t->merkle[i], 64, j.merkle[i], sizeof(j.merkle[i]), NULL) != 0) {
            return -1;
        }
        snprintf(j.merkle_hex[i], sizeof(j.merkle_hex[i]), "%s", t->merkle[i]);
    }
    j.version = t->version;
    j.nbits = t->nbits;
    j.ntime = t->ntime;
    j.height = t->height;
    j.created = time(NULL);
    if (sp_target_from_bits(j.nbits, &target) != 0) {
        return -1;
    }
    j.network_difficulty = sp_target_difficulty(&target);
    j.seq = ++jm->seq;

    pthread_rwlock_wrlock(&jm->lock);
    jm->current = j;
    jm->has_job = 1;
    pthread_rwlock_unlock(&jm->lock);
    return 0;
}

int sp_job_manager_snapshot(struct sp_job_manager *jm, struct sp_job *out)
{
    int rc = -1;

    if (jm == NULL || out == NULL) {
        return -1;
    }
    pthread_rwlock_rdlock(&jm->lock);
    if (jm->has_job) {
        *out = jm->current;
        rc = 0;
    }
    pthread_rwlock_unlock(&jm->lock);
    return rc;
}

int sp_job_manager_snapshot_cached(struct sp_job_manager *jm, struct sp_job *cache,
                                   uint64_t *cache_seq, int *cache_valid)
{
    int rc = -1;

    if (jm == NULL || cache == NULL || cache_seq == NULL || cache_valid == NULL) {
        return -1;
    }
    pthread_rwlock_rdlock(&jm->lock);
    if (jm->has_job) {
        if (*cache_valid && *cache_seq == jm->current.seq) {
            /* `created` is advanced in place when the template is unchanged
             * (poll timer), without a seq bump: refresh it so a hit stays
             * byte-identical to a fresh snapshot. */
            cache->created = jm->current.created;
            rc = 0; /* same job: no 9.6 KiB copy */
        } else {
            *cache = jm->current;
            *cache_seq = jm->current.seq;
            *cache_valid = 1;
            rc = 0;
        }
    }
    pthread_rwlock_unlock(&jm->lock);
    return rc;
}

static int build_merkle_branches(json_object *txs, struct sp_job *j, char *err,
                                 size_t errcap)
{
    size_t n = 0;
    uint8_t *level = NULL;
    size_t count = 0;

    if (txs != NULL) {
        if (!json_object_is_type(txs, json_type_array)) {
            snprintf(err, errcap, "GBT transactions is not an array");
            return -1;
        }
        count = (size_t)json_object_array_length(txs);
    }
    if (count > SP_MAX_TXIDS) {
        snprintf(err, errcap, "GBT has too many transactions (%zu)", count);
        return -1;
    }
    if (count > 0) {
        level = malloc(count * SP_SHA256_LEN);
        if (level == NULL) {
            snprintf(err, errcap, "out of memory");
            return -1;
        }
    }
    for (size_t i = 0; i < count; i++) {
        json_object *tx = json_object_array_get_idx(txs, i);
        json_object *txid;
        uint8_t be[SP_SHA256_LEN];
        if (tx == NULL || !json_object_object_get_ex(tx, "txid", &txid) ||
            json_object_get_string(txid) == NULL ||
            hex_to_exact(json_object_get_string(txid), 32, be, sizeof(be)) != 0) {
            snprintf(err, errcap, "GBT tx %zu has invalid txid", i);
            free(level);
            return -1;
        }
        reverse32(be, level + i * SP_SHA256_LEN);
    }

    n = count;
    while (n > 0) {
        uint8_t pair[SP_SHA256_LEN * 2];
        uint8_t next[SP_SHA256_LEN];
        size_t nn;

        if (j->merkle_count >= SP_MAX_MERKLE) {
            snprintf(err, errcap, "merkle branch too long");
            free(level);
            return -1;
        }
        memcpy(j->merkle[j->merkle_count], level, SP_SHA256_LEN);
        sp_hex_encode(j->merkle[j->merkle_count], SP_SHA256_LEN,
                      j->merkle_hex[j->merkle_count]);
        j->merkle_count++;

        nn = 0;
        for (size_t i = 1; i < n; i += 2) {
            memcpy(pair, level + i * SP_SHA256_LEN, SP_SHA256_LEN);
            if (i + 1 < n) {
                memcpy(pair + SP_SHA256_LEN, level + (i + 1) * SP_SHA256_LEN,
                       SP_SHA256_LEN);
            } else {
                memcpy(pair + SP_SHA256_LEN, level + i * SP_SHA256_LEN,
                       SP_SHA256_LEN);
            }
            if (sp_sha256d(pair, sizeof(pair), next) != 0) {
                snprintf(err, errcap, "sha256d failed");
                free(level);
                return -1;
            }
            memcpy(level + nn * SP_SHA256_LEN, next, SP_SHA256_LEN);
            nn++;
        }
        n = nn;
    }
    free(level);
    return 0;
}

static int get_json_u32(json_object *obj, const char *key, uint32_t *out)
{
    json_object *v;

    if (!json_object_object_get_ex(obj, key, &v)) {
        return -1;
    }
    if (json_object_is_type(v, json_type_int)) {
        int64_t n = json_object_get_int64(v);
        if (n < 0 || n > 0xffffffffLL) {
            return -1;
        }
        *out = (uint32_t)n;
        return 0;
    }
    if (json_object_is_type(v, json_type_string)) {
        const char *s = json_object_get_string(v);
        const char *digits = s;
        char *end = NULL;
        unsigned long n;

        if (s == NULL) {
            return -1;
        }
        if (digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
            digits += 2;
        }
        if (*digits == '\0') {
            return -1;
        }
        /* Only hex digits: strtoul would otherwise accept a leading sign or
         * whitespace ("-1" wraps to ULONG_MAX, 0xffffffff on 32-bit long). */
        for (const char *p = digits; *p != '\0'; p++) {
            if (!isxdigit((unsigned char)*p)) {
                return -1;
            }
        }
        errno = 0;
        n = strtoul(digits, &end, 16);
        if (errno != 0 || end == digits || *end != '\0' || n > 0xffffffffUL) {
            return -1;
        }
        *out = (uint32_t)n;
        return 0;
    }
    return -1;
}

static int build_gbt_job(struct sp_job_manager *jm, json_object *res, struct sp_job *j,
                         char *err, size_t errcap)
{
    struct sp_coin *coin = jm->coin;
    json_object *v;
    uint32_t version = 0;
    uint32_t nbits = 0;
    uint32_t ntime = 0;
    uint32_t height = 0;
    uint64_t value = 0;
    const char *prevhex = NULL;
    uint8_t prev_display[SP_SHA256_LEN];
    uint8_t script[SP_MAX_ADDR];
    size_t script_len = 0;
    uint8_t script_sig[128];
    size_t ss_len = 0;
    size_t pos;
    struct sp_target target;
    uint8_t fee_script[SP_MAX_ADDR];
    size_t fee_script_len = 0;
    uint64_t fee_value = 0;
    int include_fee = 0;
    struct {
        uint64_t value;
        uint8_t script[SP_MAX_ADDR];
        size_t len;
    } extra[4];
    size_t extra_count = 0;
    size_t pre_witness = 0;

    if (!json_object_object_get_ex(res, "version", &v) ||
        get_json_u32(res, "version", &version) != 0 ||
        get_json_u32(res, "bits", &nbits) != 0 ||
        get_json_u32(res, "curtime", &ntime) != 0 ||
        get_json_u32(res, "height", &height) != 0 ||
        !json_object_object_get_ex(res, "previousblockhash", &v) ||
        (prevhex = json_object_get_string(v)) == NULL ||
        !json_object_object_get_ex(res, "coinbasevalue", &v)) {
        snprintf(err, errcap, "GBT missing required fields");
        return -1;
    }
    if (json_object_get_int64(v) < 0) {
        snprintf(err, errcap, "GBT coinbasevalue is negative");
        return -1;
    }
    value = (uint64_t)json_object_get_int64(v);
    if (hex_to_exact(prevhex, 32, prev_display, sizeof(prev_display)) != 0) {
        snprintf(err, errcap, "GBT previousblockhash invalid");
        return -1;
    }

    memset(j, 0, sizeof(*j));
    j->version = version;
    j->nbits = nbits;
    j->ntime = ntime;
    j->height = height;
    j->coinbase_value = value;
    j->created = time(NULL);
    j->seq = ++jm->seq;
    snprintf(j->id, sizeof(j->id), "%016" PRIx64, j->seq);

    sp_prevhash_display_to_stratum(prev_display, j->prevhash);
    sp_hex_encode(j->prevhash, SP_SHA256_LEN, j->prevhash_hex);

    if (sp_target_from_bits(nbits, &target) != 0) {
        snprintf(err, errcap, "GBT bits invalid");
        return -1;
    }
    j->network_difficulty = sp_target_difficulty(&target);

    if (coin->coinbase_script_hex[0] != '\0') {
        if (sp_hex_decode(coin->coinbase_script_hex, strlen(coin->coinbase_script_hex),
                          script, sizeof(script), &script_len) != 0) {
            snprintf(err, errcap, "invalid coinbase_script_hex");
            return -1;
        }
    } else if (sp_address_to_script(coin->address, coin->symbol, script,
                                    sizeof(script), &script_len) != 0) {
        snprintf(err, errcap,
                 "cannot decode address '%s' (use coinbase_script_hex)", coin->address);
        return -1;
    }

    /* Consensus-mandatory extra coinbase outputs carried by the template:
     * - XEC: MinerFund (IFP) and StakingRewards, paid out of coinbasevalue.
     * - DGB DigiDollar: zero-value oracle price commitment, copied verbatim.
     * The Go pool includes them the same way; without them a found block is
     * rejected by the node even when the share itself is valid. */
    {
        json_object *cbt = NULL;

        if (json_object_object_get_ex(res, "coinbasetxn", &cbt) &&
            json_object_is_type(cbt, json_type_object)) {
            json_object *mf = NULL;

            if (json_object_object_get_ex(cbt, "minerfund", &mf) &&
                json_object_is_type(mf, json_type_object)) {
                json_object *addrs = NULL;
                json_object *mv = NULL;
                const char *addr = NULL;
                int64_t amount = 0;

                if (json_object_object_get_ex(mf, "addresses", &addrs) &&
                    json_object_is_type(addrs, json_type_array) &&
                    json_object_array_length(addrs) > 0) {
                    addr = json_object_get_string(json_object_array_get_idx(addrs, 0));
                }
                (void)json_object_object_get_ex(mf, "minimumvalue", &mv);
                if (mv != NULL) {
                    amount = json_object_get_int64(mv);
                }
                if (addr != NULL && amount >= 0 &&
                    extra_count < sizeof(extra) / sizeof(extra[0]) &&
                    sp_address_to_script(addr, coin->symbol, extra[extra_count].script,
                                         sizeof(extra[extra_count].script),
                                         &extra[extra_count].len) == 0) {
                    extra[extra_count].value = (uint64_t)amount;
                    extra_count++;
                } else {
                    SP_LOGW(jm->log,
                            "GBT coinbasetxn.minerfund ignored (address=%s amount=%lld)",
                            addr != NULL ? addr : "?", (long long)amount);
                }
            }
            {
                json_object *sr = NULL;

                if (json_object_object_get_ex(cbt, "stakingrewards", &sr) &&
                    json_object_is_type(sr, json_type_object)) {
                    json_object *ps = NULL;
                    json_object *hx = NULL;
                    json_object *mv = NULL;
                    const char *hex = NULL;
                    int64_t amount = 0;

                    if (json_object_object_get_ex(sr, "payoutscript", &ps) && ps != NULL &&
                        json_object_object_get_ex(ps, "hex", &hx)) {
                        hex = json_object_get_string(hx);
                    }
                    (void)json_object_object_get_ex(sr, "minimumvalue", &mv);
                    if (mv != NULL) {
                        amount = json_object_get_int64(mv);
                    }
                    if (hex != NULL && amount >= 0 &&
                        extra_count < sizeof(extra) / sizeof(extra[0]) &&
                        sp_hex_decode(hex, strlen(hex), extra[extra_count].script,
                                      sizeof(extra[extra_count].script),
                                      &extra[extra_count].len) == 0) {
                        extra[extra_count].value = (uint64_t)amount;
                        extra_count++;
                    } else {
                        SP_LOGW(jm->log, "GBT coinbasetxn.stakingrewards ignored");
                    }
                }
            }
        }
        pre_witness = extra_count;
        {
            json_object *oc = NULL;

            if (json_object_object_get_ex(res, "default_oracle_commitment", &oc) &&
                json_object_get_string(oc) != NULL &&
                extra_count < sizeof(extra) / sizeof(extra[0])) {
                const char *hex = json_object_get_string(oc);

                if (sp_hex_decode(hex, strlen(hex), extra[extra_count].script,
                                  sizeof(extra[extra_count].script),
                                  &extra[extra_count].len) == 0 &&
                    extra[extra_count].len > 0) {
                    extra[extra_count].value = 0;
                    extra_count++;
                } else {
                    SP_LOGW(jm->log, "invalid default_oracle_commitment ignored");
                }
            }
        }
        /* Mandatory outputs are paid out of coinbasevalue: pay the pool less. */
        for (size_t i = 0; i < extra_count; i++) {
            if (extra[i].value > value) {
                SP_LOGW(jm->log,
                        "mandatory coinbase outputs exceed coinbasevalue; pool reward set to 0");
                value = 0;
            } else {
                value -= extra[i].value;
            }
        }
    }

    /* Optional pool fee, matching the Go reference exactly: the percentage is
     * taken from the reward left after mandatory outputs, and the fee is a
     * separate coinbase output even when fee_address == address. Rounding is
     * truncation of value * percent / 100; a zero or whole-reward fee is
     * dropped. */
    if (coin->fee_percent != 0) {
        if (!(coin->fee_percent > 0 && coin->fee_percent < 100) ||
            coin->fee_address[0] == '\0') {
            snprintf(err, errcap,
                     "invalid pool fee configuration (fee_percent=%g fee_address='%s')",
                     coin->fee_percent, coin->fee_address);
            return -1;
        }
        if (sp_address_to_script(coin->fee_address, coin->symbol, fee_script,
                                 sizeof(fee_script), &fee_script_len) != 0) {
            snprintf(err, errcap, "cannot decode fee address '%s'", coin->fee_address);
            return -1;
        }
        if (value > 0) {
            fee_value = (uint64_t)((double)value * (coin->fee_percent / 100.0));
            if (fee_value == 0 || fee_value >= value) {
                fee_value = 0;
            } else {
                value -= fee_value;
                include_fee = 1;
            }
        }
    }

    /* scriptSig: height push (BIP34 minimal), tag push, extranonce push opcode */
    {
        size_t n = sp_script_num_push(script_sig, sizeof(script_sig), height);
        if (n == (size_t)-1) {
            snprintf(err, errcap, "height push too large");
            return -1;
        }
        ss_len = n;
    }
    if (coin->coinbase_text[0] != '\0') {
        size_t n = script_push(script_sig + ss_len, sizeof(script_sig) - ss_len,
                              (const uint8_t *)coin->coinbase_text,
                              strlen(coin->coinbase_text));
        if (n == (size_t)-1) {
            snprintf(err, errcap, "coinbase_text too long");
            return -1;
        }
        ss_len += n;
    }
    {
        size_t en_total = 4 + (size_t)coin->extranonce2_size;
        if (en_total > 75 || ss_len + 1 + en_total > 100) {
            snprintf(err, errcap, "coinbase scriptSig would exceed 100 bytes");
            return -1;
        }
        script_sig[ss_len++] = (uint8_t)en_total;
    }

    /* BIP141 witness commitment: full output script from the template. */
    {
        json_object *wc = NULL;
        int include = 0;

        if (sp_coin_supports_segwit(coin->symbol) &&
            json_object_object_get_ex(res, "default_witness_commitment", &wc) &&
            json_object_get_string(wc) != NULL) {
            const char *hex = json_object_get_string(wc);
            size_t wlen = 0;
            if (sp_hex_decode(hex, strlen(hex), j->witness_commitment,
                              sizeof(j->witness_commitment), &wlen) == 0 &&
                wlen >= 2 && wlen < 253 && j->witness_commitment[0] == 0x6a) {
                j->witness_commitment_len = wlen;
                include = 1;
            } else {
                /* A commitment output is an OP_RETURN script. Including
                 * anything else would make the block invalid; the Go
                 * reference drops it too. */
                SP_LOGW(jm->log, "invalid default_witness_commitment ignored");
            }
        }
        j->has_witness = include;
    }

    /* coinb1 = tx prefix + scriptSig prefix up to extranonces */
    pos = 0;
    put_le32(j->coinb1 + pos, 1); /* tx version */
    pos += 4;
    j->coinb1[pos++] = 0x01; /* input count */
    memset(j->coinb1 + pos, 0, 32);
    pos += 32;
    memset(j->coinb1 + pos, 0xff, 4); /* prevout index */
    pos += 4;
    j->coinb1[pos++] = (uint8_t)(ss_len + 4 + (size_t)coin->extranonce2_size);
    memcpy(j->coinb1 + pos, script_sig, ss_len);
    pos += ss_len;
    j->coinb1_len = pos;

    /* coinb2 = sequence + outputs + locktime */
    {
        struct cb2_writer w = {j->coinb2, sizeof(j->coinb2), 0, 0};
        size_t out_count = 1 + (include_fee ? 1 : 0) +
                           (j->has_witness ? 1 : 0) + extra_count;

        cb2_le32(&w, 0xffffffffu); /* sequence */
        cb2_varint(&w, out_count);
        /* Output 1: pool reward. */
        cb2_le64(&w, value);
        cb2_varint(&w, script_len);
        cb2_bytes(&w, script, script_len);
        /* Output: pool fee (optional), before the mandatory XEC outputs, as
         * in the Go reference. */
        if (include_fee) {
            cb2_le64(&w, fee_value);
            cb2_varint(&w, fee_script_len);
            cb2_bytes(&w, fee_script, fee_script_len);
        }
        /* XEC MinerFund / StakingRewards (coinbasetxn), as in the Go pool. */
        for (size_t i = 0; i < pre_witness; i++) {
            cb2_le64(&w, extra[i].value);
            cb2_varint(&w, extra[i].len);
            cb2_bytes(&w, extra[i].script, extra[i].len);
        }
        if (j->has_witness) {
            /* Zero-value output with the template's full witness commitment. */
            cb2_le64(&w, 0);
            cb2_varint(&w, j->witness_commitment_len);
            cb2_bytes(&w, j->witness_commitment, j->witness_commitment_len);
        }
        /* DigiDollar oracle commitment (zero value), after the witness. */
        for (size_t i = pre_witness; i < extra_count; i++) {
            cb2_le64(&w, extra[i].value);
            cb2_varint(&w, extra[i].len);
            cb2_bytes(&w, extra[i].script, extra[i].len);
        }
        cb2_le32(&w, 0); /* locktime */
        if (w.err) {
            snprintf(err, errcap, "coinbase outputs too large");
            return -1;
        }
        j->coinb2_len = w.pos;
    }

    if (j->coinb1_len > SP_MAX_CB1 || j->coinb2_len > SP_MAX_CB2) {
        snprintf(err, errcap, "coinbase parts too large");
        return -1;
    }
    sp_hex_encode(j->coinb1, j->coinb1_len, j->coinb1_hex);
    sp_hex_encode(j->coinb2, j->coinb2_len, j->coinb2_hex);

    {
        json_object *txs = NULL;
        (void)json_object_object_get_ex(res, "transactions", &txs);
        if (build_merkle_branches(txs, j, err, errcap) != 0) {
            return -1;
        }
    }
    return 0;
}

#ifdef SP_TEST_BUILD
/* Test-only entry point for the differential harness (tests/diff_harness.c).
 * Never compiled into the production binary: the harness target passes
 * -DSP_TEST_BUILD; the normal build does not. */
int sp_job_build_from_template(struct sp_job_manager *jm, struct json_object *res,
                              struct sp_job *j, char *err, size_t errcap)
{
    if (jm == NULL || res == NULL || j == NULL) {
        return -1;
    }
    return build_gbt_job(jm, res, j, err, errcap);
}
#endif

int sp_job_manager_refresh(struct sp_job_manager *jm, struct sp_rpc_client *rpc,
                           char *err, size_t errcap)
{
    json_object *res = NULL;
    struct sp_job j;
    int unchanged = 0;

    if (jm == NULL || rpc == NULL) {
        return -1;
    }
    pthread_mutex_lock(&jm->refresh_lock);
    {
        char params[128];
        if (sp_gbt_params_for_symbol(jm->coin->symbol, params, sizeof(params)) != 0) {
            snprintf(err, errcap, "getblocktemplate params too large");
            pthread_mutex_unlock(&jm->refresh_lock);
            return -1;
        }
        res = sp_rpc_call(rpc, "getblocktemplate", params, err, errcap);
    }
    if (res == NULL) {
        pthread_mutex_unlock(&jm->refresh_lock);
        return -1;
    }
    if (build_gbt_job(jm, res, &j, err, errcap) != 0) {
        json_object_put(res);
        pthread_mutex_unlock(&jm->refresh_lock);
        return -1;
    }

    pthread_rwlock_wrlock(&jm->lock);
    if (jm->has_job && jm->current.height == j.height &&
        memcmp(jm->current.prevhash, j.prevhash, SP_SHA256_LEN) == 0 &&
        jm->current.version == j.version && jm->current.nbits == j.nbits) {
        unchanged = 1;
    }
    if (!unchanged) {
        if (jm->has_job) {
            /* Keep the replaced job and its template: a share validated
             * against it can still be a valid block after this refresh. */
            struct sp_job_history_entry *h = &jm->history[jm->history_next];

            if (h->gbt != NULL) {
                json_object_put(h->gbt);
            }
            h->job = jm->current;
            h->gbt = jm->gbt != NULL ? json_object_get(jm->gbt) : NULL;
            jm->history_next = (jm->history_next + 1) % SP_JOB_HISTORY;
            if (jm->history_count < SP_JOB_HISTORY) {
                jm->history_count++;
            }
        }
        if (jm->gbt != NULL) {
            json_object_put(jm->gbt);
        }
        jm->gbt = json_object_get(res);
        jm->current = j;
        jm->has_job = 1;
    } else {
        /* The template is the same but time has passed: advance `created` so
         * the pool's poll timer (now - j.created) fires once per
         * job_rebroadcast_s instead of every second, and so the rebroadcast
         * can be sent with clean_jobs=false (the job is still current). */
        jm->current.created = j.created;
    }
    pthread_rwlock_unlock(&jm->lock);
    json_object_put(res);
    pthread_mutex_unlock(&jm->refresh_lock);
    return unchanged ? 1 : 0;
}

int sp_submitblock_result(const char *node_result)
{
    if (node_result == NULL || node_result[0] == '\0') {
        return SP_SUBMIT_OK;
    }
    /* BIP22 nodes return several inconclusive variants
     * ("inconclusive", "inconclusive-not-best-prevblk",
     * "duplicate-inconclusive"): a valid block that did not become the tip.
     * The Go reference matches the substring, with "duplicate" winning. */
    if (strstr(node_result, "inconclusive") != NULL) {
        if (strstr(node_result, "duplicate") != NULL) {
            return SP_SUBMIT_DUPLICATE;
        }
        return SP_SUBMIT_INCONCLUSIVE;
    }
    if (strcmp(node_result, "duplicate") == 0) {
        return SP_SUBMIT_DUPLICATE;
    }
    return SP_SUBMIT_ERROR;
}

int sp_job_manager_template_for(struct sp_job_manager *jm,
                                const struct sp_job *validated, struct sp_job *j,
                                struct json_object **gbt)
{
    if (jm == NULL || validated == NULL || j == NULL || gbt == NULL) {
        return -1;
    }
    *gbt = NULL;
    pthread_rwlock_rdlock(&jm->lock);
    if (jm->has_job && jm->gbt != NULL && jm->current.seq == validated->seq &&
        strcmp(jm->current.id, validated->id) == 0) {
        *j = jm->current;
        *gbt = json_object_get(jm->gbt);
        pthread_rwlock_unlock(&jm->lock);
        return 0;
    }
    for (size_t i = 0; i < jm->history_count; i++) {
        struct sp_job_history_entry *h = &jm->history[i];

        if (h->gbt != NULL && h->job.seq == validated->seq &&
            strcmp(h->job.id, validated->id) == 0) {
            *j = h->job;
            *gbt = json_object_get(h->gbt);
            pthread_rwlock_unlock(&jm->lock);
            return 0;
        }
    }
    pthread_rwlock_unlock(&jm->lock);
    return -1;
}

void sp_block_candidate_free(struct sp_block_candidate *c)
{
    if (c != NULL) {
        free(c->block_hex);
        c->block_hex = NULL;
    }
}

int sp_submit_block_hex(struct sp_rpc_client *rpc, const char *block_hex,
                        char *node_result, size_t node_result_cap,
                        char *err, size_t errcap)
{
    char *params;
    size_t hex_len;
    json_object *res;
    int rc = SP_SUBMIT_ERROR;

    if (node_result != NULL && node_result_cap > 0) {
        node_result[0] = '\0';
    }
    if (rpc == NULL || block_hex == NULL) {
        snprintf(err, errcap, "invalid submitblock arguments");
        return SP_SUBMIT_ERROR;
    }
    hex_len = strlen(block_hex);
    params = malloc(hex_len + 8);
    if (params == NULL) {
        snprintf(err, errcap, "out of memory");
        return SP_SUBMIT_ERROR;
    }
    snprintf(params, hex_len + 8, "[\"%s\"]", block_hex);
    res = sp_rpc_call(rpc, "submitblock", params, err, errcap);
    free(params);
    if (res == NULL) {
        /* result:null means the node accepted the block; a transport or
         * JSON-RPC error leaves err set. */
        if (err[0] != '\0') {
            return SP_SUBMIT_ERROR;
        }
        return SP_SUBMIT_OK;
    }
    if (json_object_is_type(res, json_type_string)) {
        const char *raw = json_object_get_string(res);

        if (node_result != NULL && node_result_cap > 0) {
            snprintf(node_result, node_result_cap, "%s", raw);
        }
        rc = sp_submitblock_result(raw);
        if (rc == SP_SUBMIT_INCONCLUSIVE) {
            snprintf(err, errcap,
                     "submitblock inconclusive (valid block, not best chain)");
        } else if (rc == SP_SUBMIT_DUPLICATE) {
            snprintf(err, errcap, "submitblock duplicate (block already known)");
        } else {
            snprintf(err, errcap, "submitblock rejected: %s", raw);
            rc = SP_SUBMIT_ERROR;
        }
        json_object_put(res);
        return rc;
    }
    json_object_put(res);
    return SP_SUBMIT_OK;
}

int sp_job_build_block(struct sp_job_manager *jm, const struct sp_job *validated,
                       const uint8_t *en1, size_t en1_len, const uint8_t *en2,
                       size_t en2_len, uint32_t ntime, uint32_t nonce,
                       uint32_t version, struct sp_block_candidate *out,
                       char *err, size_t errcap)
{
    struct sp_job j;
    json_object *gbt = NULL;
    uint8_t coinbase[SP_MAX_COINBASE];
    uint8_t coinbase_wire[SP_MAX_COINBASE + 36];
    size_t cb_wire_len = 0;
    size_t cb_len = 0;
    uint8_t cb_hash[SP_SHA256_LEN];
    uint8_t merkle[SP_SHA256_LEN];
    uint8_t header[SP_HEADER_LEN];
    uint8_t *block = NULL;
    char *block_hex = NULL;
    size_t block_cap;
    size_t block_len = 0;
    json_object *txs = NULL;
    size_t tx_count = 0;
    uint8_t header_hash[SP_SHA256_LEN];
    struct sp_target header_target;
    int rc = -1;

    if (jm == NULL || validated == NULL || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (sp_job_manager_template_for(jm, validated, &j, &gbt) != 0 || gbt == NULL) {
        snprintf(err, errcap, "stale job (template no longer available)");
        return -1;
    }

    if (sp_build_coinbase(j.coinb1, j.coinb1_len, en1, en1_len, en2, en2_len,
                          j.coinb2, j.coinb2_len, coinbase, sizeof(coinbase),
                          &cb_len) != 0 ||
        sp_sha256d(coinbase, cb_len, cb_hash) != 0 ||
        sp_merkle_root(cb_hash, j.merkle, j.merkle_count, merkle) != 0) {
        snprintf(err, errcap, "coinbase/merkle build failed");
        goto done;
    }
    memcpy(coinbase_wire, coinbase, cb_len);
    cb_wire_len = cb_len;
    if (j.has_witness) {
        if (sp_coinbase_to_witness(coinbase, cb_len, coinbase_wire,
                                   sizeof(coinbase_wire), &cb_wire_len) != 0) {
            snprintf(err, errcap, "witness coinbase serialization failed");
            goto done;
        }
    }
    sp_build_header(version, j.prevhash, merkle, ntime, j.nbits, nonce, header);

    (void)json_object_object_get_ex(gbt, "transactions", &txs);
    if (txs != NULL && json_object_is_type(txs, json_type_array)) {
        tx_count = (size_t)json_object_array_length(txs);
    }
    block_cap = SP_HEADER_LEN + 9 + cb_wire_len + 1024;
    for (size_t i = 0; i < tx_count; i++) {
        json_object *tx = json_object_array_get_idx(txs, i);
        json_object *data = NULL;
        if (tx == NULL || !json_object_object_get_ex(tx, "data", &data) ||
            json_object_get_string(data) == NULL) {
            snprintf(err, errcap, "GBT tx %zu missing data", i);
            goto done;
        }
        block_cap += strlen(json_object_get_string(data)) / 2;
    }
    block = malloc(block_cap);
    block_hex = malloc(block_cap * 2 + 1);
    if (block == NULL || block_hex == NULL) {
        snprintf(err, errcap, "out of memory");
        goto done;
    }
    memcpy(block, header, SP_HEADER_LEN);
    block_len = SP_HEADER_LEN;
    block_len += put_varint(block + block_len, (uint64_t)tx_count + 1);
    memcpy(block + block_len, coinbase_wire, cb_wire_len);
    block_len += cb_wire_len;
    for (size_t i = 0; i < tx_count; i++) {
        json_object *tx = json_object_array_get_idx(txs, i);
        json_object *data = NULL;
        const char *hex;
        size_t n = 0;
        (void)json_object_object_get_ex(tx, "data", &data);
        hex = json_object_get_string(data);
        if (sp_hex_decode(hex, strlen(hex), block + block_len, block_cap - block_len,
                          &n) != 0) {
            snprintf(err, errcap, "GBT tx %zu invalid data", i);
            goto done;
        }
        block_len += n;
    }
    sp_hex_encode(block, block_len, block_hex);
    if (sp_hash_header(header, header_hash) != 0) {
        snprintf(err, errcap, "header hash failed");
        goto done;
    }
    sp_hash_to_target(header_hash, &header_target);
    out->height = j.height;
    out->network_difficulty = j.network_difficulty;
    out->coinbase_value = j.coinbase_value;
    sp_hex_encode(header_target.be, SP_SHA256_LEN, out->hash);
    snprintf(out->prevhash, sizeof(out->prevhash), "%s", j.prevhash_hex);
    out->ntime = ntime;
    snprintf(out->template_id, sizeof(out->template_id), "%s", j.id);
    out->found_at = (int64_t)time(NULL);
    out->block_hex = block_hex;
    block_hex = NULL;
    rc = 0;

done:
    free(block_hex);
    free(block);
    json_object_put(gbt);
    return rc;
}

int sp_job_submit_block(struct sp_job_manager *jm, const struct sp_job *validated,
                        struct sp_rpc_client *rpc, const uint8_t *en1, size_t en1_len,
                        const uint8_t *en2, size_t en2_len, uint32_t ntime,
                        uint32_t nonce, uint32_t version, char *err, size_t errcap)
{
    struct sp_block_candidate cand;
    int rc;

    rc = sp_job_build_block(jm, validated, en1, en1_len, en2, en2_len, ntime, nonce,
                            version, &cand, err, errcap);
    if (rc != 0) {
        return SP_SUBMIT_ERROR;
    }
    rc = sp_submit_block_hex(rpc, cand.block_hex, NULL, 0, err, errcap);
    sp_block_candidate_free(&cand);
    return rc;
}
