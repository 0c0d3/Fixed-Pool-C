/* Differential harness: C production job/coinbase/share assembly against the
 * Go reference pool.
 *
 * The case generator produces random-but-valid getblocktemplate replies and
 * share inputs, runs them through the real C code (job.c's build_gbt_job via
 * the SP_TEST_BUILD hook, then share.c's validation/assembly), and writes:
 *   - cases.json : the generated inputs, consumed by the Go harness
 *   - c_out.txt  : one canonical line per case with the C results
 *
 * tests/diff_test.sh then runs the Go reference harness and diff_compare.py
 * compares the two outputs key by key. Any difference is a bug candidate.
 *
 * Build/run: make diff
 */
#include <inttypes.h>
#include <json-c/json.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "crypto.h"
#include "job.h"
#include "log.h"
#include "share.h"

/* Provided by src/job.c when compiled with -DSP_TEST_BUILD. */
int sp_job_build_from_template(struct sp_job_manager *jm, struct json_object *res,
                              struct sp_job *j, char *err, size_t errcap);

#define MAX_TX 40
#define MF_ADDR "ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4"

static uint64_t rng_state;

static uint64_t rnd64(void)
{
    uint64_t z = (rng_state += 0x9e3779b97f4a7c15ULL);

    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static uint32_t rnd32(void)
{
    return (uint32_t)rnd64();
}

static uint32_t rnd_range(uint32_t n)
{
    return n == 0 ? 0 : (uint32_t)(rnd64() % n);
}

static void rnd_bytes(uint8_t *out, size_t n)
{
    size_t i = 0;

    while (i < n) {
        uint64_t v = rnd64();
        for (int k = 0; k < 8 && i < n; k++, i++) {
            out[i] = (uint8_t)(v >> (8 * k));
        }
    }
}

static void bytes_hex(const uint8_t *in, size_t n, char *out)
{
    static const char d[] = "0123456789abcdef";

    for (size_t i = 0; i < n; i++) {
        out[i * 2] = d[in[i] >> 4];
        out[i * 2 + 1] = d[in[i] & 0xf];
    }
    out[n * 2] = '\0';
}

static void rnd_hex(uint8_t *bytes, size_t n, char *out)
{
    rnd_bytes(bytes, n);
    bytes_hex(bytes, n, out);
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
        for (int i = 0; i < 4; i++) {
            out[1 + i] = (uint8_t)((v >> (8 * i)) & 0xff);
        }
        return 5;
    }
    out[0] = 0xff;
    for (int i = 0; i < 8; i++) {
        out[1 + i] = (uint8_t)((v >> (8 * i)) & 0xff);
    }
    return 9;
}

struct gen_case {
    const char *symbol;
    char coinbase_text[128];
    uint8_t out_script[SP_MAX_ADDR];
    size_t out_script_len;
    uint32_t version;
    uint32_t bits;
    uint32_t curtime;
    uint32_t height;
    int64_t coinbasevalue;
    int ntx;
    char txid[MAX_TX][65];
    char txdata[MAX_TX][1301];
    int has_wc;
    char wc[220];
    int has_oracle;
    char oracle[440];
    int has_mf;
    int64_t mf_value;
    int has_sr;
    char sr_hex[440];
    int64_t sr_value;
    uint8_t en1[4];
    uint8_t en2[8];
    uint8_t nonce[4];
    uint32_t version_bits;
    uint32_t version_mask;
    uint32_t share_ntime;
};

static const uint32_t valid_bits[] = {
    0x1d00ffff, 0x1e0fffff, 0x207fffff, 0x1b0404cb, 0x1900896c,
    0x1a05db8b, 0x1c00ffff, 0x1d00abcd,
};

static const uint32_t edge_heights[] = {
    0, 1, 2, 15, 16, 17, 127, 128, 129, 255, 256, 257,
    0x7fffff, 0x800000, 0x800001, 0xffffff, 1000000, 3547000,
};

static void gen_case(struct gen_case *c, unsigned index)
{
    static const char *symbols[] = {"DGB", "BCH", "XEC", "BTC"};

    memset(c, 0, sizeof(*c));
    c->symbol = symbols[index % 4];

    {
        /* Empty on purpose: the C coinbase encodes the text as a script push
         * while the Go reference appends the raw bytes, so only an empty text
         * makes the two coinbase1 halves comparable. The push format is
         * covered by the C unit tests. */
        c->coinbase_text[0] = '\0';
    }
    {
        /* Exercise the compact-size boundaries of the output script. */
        static const size_t lens[] = {1, 2, 25, 63, 100, 252, 253, 254, 255, 256};
        size_t n = lens[rnd_range(sizeof(lens) / sizeof(lens[0]))];
        rnd_bytes(c->out_script, n);
        c->out_script_len = n;
    }
    c->version = rnd32();
    if (rnd_range(2) == 0) {
        c->version = (c->version & 0x1fffffff) | 0x20000000;
    }
    if (rnd_range(3) == 0) {
        c->version |= 0x00800000; /* daemon-fixed bit inside the BIP320 mask */
    }
    c->bits = valid_bits[rnd_range(sizeof(valid_bits) / sizeof(valid_bits[0]))];
    /* Keep the template time below the year-2100 cutoff enforced by the ntime
     * validator (share.c), so every generated share can be validated. */
    c->curtime = rnd32() % 0xF0000000u;
    c->height = rnd_range(2) == 0
                    ? edge_heights[rnd_range(sizeof(edge_heights) / sizeof(edge_heights[0]))]
                    : rnd32();
    c->coinbasevalue = (int64_t)(rnd64() % 2100000000000001ULL);
    if (rnd_range(5) == 0) {
        c->coinbasevalue = (int64_t)rnd_range(3); /* 0, 1 or 2 sats */
    }
    c->ntx = (int)rnd_range(MAX_TX + 1);
    for (int i = 0; i < c->ntx; i++) {
        uint8_t txid[32];
        uint8_t data[650];
        size_t dlen = 10 + rnd_range(591);

        rnd_hex(txid, sizeof(txid), c->txid[i]);
        rnd_hex(data, dlen, c->txdata[i]);
    }
    c->has_wc = rnd_range(2) == 0;
    if (c->has_wc) {
        uint8_t script[38];

        rnd_bytes(script, sizeof(script));
        script[0] = 0x6a;
        script[1] = 0x24;
        script[2] = 0xaa;
        script[3] = 0x21;
        script[4] = 0xa9;
        script[5] = 0xed;
        /* Every few SegWit cases the "commitment" is not an OP_RETURN script:
         * the Go reference drops it (and with it the coinbase witness), so
         * the C must not include it either. */
        if ((strcmp(c->symbol, "DGB") == 0 || strcmp(c->symbol, "BTC") == 0) &&
            rnd_range(4) == 0) {
            script[0] = 0x51;
        }
        bytes_hex(script, sizeof(script), c->wc);
    }
    c->has_oracle = rnd_range(3) != 0;
    if (c->has_oracle) {
        uint8_t script[200];
        size_t slen = 2 + rnd_range(199);
        rnd_bytes(script, slen);
        script[0] = 0x6a;
        bytes_hex(script, slen, c->oracle);
    }
    c->has_mf = rnd_range(2) == 0;
    if (c->has_mf) {
        c->mf_value = (int64_t)(rnd64() % (uint64_t)(c->coinbasevalue + 1));
    }
    c->has_sr = rnd_range(2) == 0;
    if (c->has_sr) {
        uint8_t script[200];
        size_t slen = 1 + rnd_range(199);

        rnd_hex(script, slen, c->sr_hex);
        c->sr_value = (int64_t)(rnd64() % (uint64_t)(c->coinbasevalue + 1));
    }
    rnd_bytes(c->en1, sizeof(c->en1));
    rnd_bytes(c->en2, sizeof(c->en2));
    rnd_bytes(c->nonce, sizeof(c->nonce));
    switch (rnd_range(4)) {
    case 0:
        c->version_mask = 0;
        break;
    case 1:
        c->version_mask = 0x1fffe000;
        break;
    case 2:
        c->version_mask = 0x00ffff00;
        break;
    default:
        c->version_mask = rnd32();
        break;
    }
    c->version_bits = rnd32() & c->version_mask;
    c->share_ntime = c->curtime + rnd_range(7201);
}

static json_object *build_template_json(const struct gen_case *c, char *prev_hex,
                                        size_t prev_cap)
{
    json_object *res = json_object_new_object();
    json_object *txs = json_object_new_array();
    uint8_t prev[32];

    rnd_hex(prev, sizeof(prev), prev_hex);
    json_object_object_add(res, "version", json_object_new_int64((int64_t)c->version));
    json_object_object_add(res, "previousblockhash", json_object_new_string(prev_hex));
    json_object_object_add(res, "height", json_object_new_int64((int64_t)c->height));
    json_object_object_add(res, "curtime", json_object_new_int64((int64_t)c->curtime));
    {
        char bits[9];
        snprintf(bits, sizeof(bits), "%08x", c->bits);
        json_object_object_add(res, "bits", json_object_new_string(bits));
    }
    json_object_object_add(res, "coinbasevalue",
                           json_object_new_int64(c->coinbasevalue));
    for (int i = 0; i < c->ntx; i++) {
        json_object *tx = json_object_new_object();
        json_object_object_add(tx, "txid", json_object_new_string(c->txid[i]));
        json_object_object_add(tx, "data", json_object_new_string(c->txdata[i]));
        json_object_array_add(txs, tx);
    }
    json_object_object_add(res, "transactions", txs);
    if (c->has_wc) {
        json_object_object_add(res, "default_witness_commitment",
                               json_object_new_string(c->wc));
    }
    if (c->has_oracle) {
        json_object_object_add(res, "default_oracle_commitment",
                               json_object_new_string(c->oracle));
    }
    if (c->has_mf || c->has_sr) {
        json_object *cbt = json_object_new_object();

        if (c->has_mf) {
            json_object *mf = json_object_new_object();
            json_object *addrs = json_object_new_array();

            json_object_array_add(addrs, json_object_new_string(MF_ADDR));
            json_object_object_add(mf, "addresses", addrs);
            json_object_object_add(mf, "minimumvalue",
                                   json_object_new_int64(c->mf_value));
            json_object_object_add(cbt, "minerfund", mf);
        }
        if (c->has_sr) {
            json_object *sr = json_object_new_object();
            json_object *ps = json_object_new_object();

            json_object_object_add(ps, "hex", json_object_new_string(c->sr_hex));
            json_object_object_add(sr, "payoutscript", ps);
            json_object_object_add(sr, "minimumvalue",
                                   json_object_new_int64(c->sr_value));
            json_object_object_add(cbt, "stakingrewards", sr);
        }
        json_object_object_add(res, "coinbasetxn", cbt);
    }
    (void)prev_cap;
    return res;
}

static json_object *build_case_json(const struct gen_case *c, json_object *tmpl,
                                    uint32_t share_ntime)
{
    json_object *o = json_object_new_object();
    char hex[1024];
    char en1_hex[9];
    char en2_hex[17];
    char nonce_hex[9];

    json_object_object_add(o, "symbol", json_object_new_string(c->symbol));
    json_object_object_add(o, "coinbase_text",
                           json_object_new_string(c->coinbase_text));
    bytes_hex(c->out_script, c->out_script_len, hex);
    json_object_object_add(o, "output_script_hex", json_object_new_string(hex));
    json_object_object_add(o, "template", json_object_get(tmpl));
    bytes_hex(c->en1, sizeof(c->en1), en1_hex);
    bytes_hex(c->en2, sizeof(c->en2), en2_hex);
    bytes_hex(c->nonce, sizeof(c->nonce), nonce_hex);
    json_object_object_add(o, "en1", json_object_new_string(en1_hex));
    json_object_object_add(o, "en2", json_object_new_string(en2_hex));
    {
        char t[9];
        snprintf(t, sizeof(t), "%08x", share_ntime);
        json_object_object_add(o, "share_ntime", json_object_new_string(t));
    }
    json_object_object_add(o, "nonce", json_object_new_string(nonce_hex));
    json_object_object_add(o, "version_bits",
                           json_object_new_int64((int64_t)c->version_bits));
    json_object_object_add(o, "version_mask",
                           json_object_new_int64((int64_t)c->version_mask));
    return o;
}

static void run_c_case(struct sp_job_manager *jm, json_object *res,
                       const struct gen_case *c, uint32_t share_ntime,
                       FILE *out, unsigned index)
{
    struct sp_job job;
    char err[256] = "";
    uint8_t coinbase[SP_MAX_COINBASE];
    uint8_t wire[SP_MAX_COINBASE + 36];
    size_t cb_len = 0;
    size_t wire_len = 0;
    uint8_t merkle[SP_SHA256_LEN];
    struct sp_target easy;
    struct sp_share_result r;
    char en2_hex[17];
    char ntime_hex[9];
    char nonce_hex[9];
    char vbits_hex[9];
    char cb_hex[SP_MAX_COINBASE * 2 + 1];
    char wire_hex[(SP_MAX_COINBASE + 36) * 2 + 1];
    char merkle_hex[65];
    char header_hex[161];
    char branches[SP_MAX_MERKLE * 66];
    char block_hex[80000];
    size_t block_len = 0;

    if (sp_job_build_from_template(jm, res, &job, err, sizeof(err)) != 0) {
        fprintf(out, "case=%u c_error=%s\n", index, err);
        return;
    }
    bytes_hex(c->en2, sizeof(c->en2), en2_hex);
    snprintf(ntime_hex, sizeof(ntime_hex), "%08x", share_ntime);
    bytes_hex(c->nonce, sizeof(c->nonce), nonce_hex);
    snprintf(vbits_hex, sizeof(vbits_hex), "%08x", c->version_bits);
    memset(&easy, 0xff, sizeof(easy));

    if (sp_share_merkle_root(&job, c->en1, sizeof(c->en1), c->en2,
                             sizeof(c->en2), merkle) != 0 ||
        sp_share_validate(&job, &easy, c->en1, sizeof(c->en1), job.id, en2_hex,
                          ntime_hex, nonce_hex, vbits_hex, sizeof(c->en2), 1,
                          c->version_mask, &r) != 0) {
        fprintf(out, "case=%u c_error=share_validate\n", index);
        return;
    }
    if (sp_build_coinbase(job.coinb1, job.coinb1_len, c->en1, sizeof(c->en1),
                          c->en2, sizeof(c->en2), job.coinb2, job.coinb2_len,
                          coinbase, sizeof(coinbase), &cb_len) != 0) {
        fprintf(out, "case=%u c_error=build_coinbase\n", index);
        return;
    }
    memcpy(wire, coinbase, cb_len);
    wire_len = cb_len;
    if (job.has_witness &&
        sp_coinbase_to_witness(coinbase, cb_len, wire, sizeof(wire),
                               &wire_len) != 0) {
        fprintf(out, "case=%u c_error=witness\n", index);
        return;
    }

    /* Full block, exactly like sp_job_submit_block. */
    {
        json_object *txs = NULL;
        size_t ntx = 0;

        {
            uint8_t block[SP_HEADER_LEN + 9 + sizeof(wire) + 650 * MAX_TX];

            memcpy(block, r.header, SP_HEADER_LEN);
            block_len = SP_HEADER_LEN;
            (void)json_object_object_get_ex(res, "transactions", &txs);
            if (txs != NULL && json_object_is_type(txs, json_type_array)) {
                ntx = (size_t)json_object_array_length(txs);
            }
            block_len += put_varint(block + block_len, (uint64_t)ntx + 1);
            memcpy(block + block_len, wire, wire_len);
            block_len += wire_len;
            for (size_t i = 0; i < ntx; i++) {
                json_object *tx = json_object_array_get_idx(txs, i);
                json_object *data = NULL;
                const char *hex;
                size_t n = 0;

                (void)json_object_object_get_ex(tx, "data", &data);
                hex = json_object_get_string(data);
                if (sp_hex_decode(hex, strlen(hex), block + block_len,
                                  sizeof(block) - block_len, &n) != 0) {
                    fprintf(out, "case=%u c_error=tx_data\n", index);
                    return;
                }
                block_len += n;
            }
            bytes_hex(block, block_len, block_hex);
        }
    }

    bytes_hex(coinbase, cb_len, cb_hex);
    bytes_hex(wire, wire_len, wire_hex);
    bytes_hex(merkle, sizeof(merkle), merkle_hex);
    bytes_hex(r.header, sizeof(r.header), header_hex);
    branches[0] = '\0';
    for (size_t i = 0; i < job.merkle_count; i++) {
        if (i != 0) {
            strncat(branches, ",", sizeof(branches) - strlen(branches) - 1);
        }
        strncat(branches, job.merkle_hex[i],
                sizeof(branches) - strlen(branches) - 1);
    }

    fprintf(out,
            "case=%u cb1=%s cb2=%s branches=%s prevhash=%s base_version=%08x "
            "final_version=%08x nbits=%08x ntime=%08x height=%" PRIu64
            " coinbase=%s witness_coinbase=%s merkle=%s header=%s block=%s\n",
            index, job.coinb1_hex, job.coinb2_hex, branches, job.prevhash_hex,
            job.version, r.version, job.nbits, job.ntime, job.height, cb_hex,
            wire_hex, merkle_hex, header_hex, block_hex);
}

int main(int argc, char **argv)
{
    struct sp_logger log;
    json_object *cases = json_object_new_array();
    FILE *c_out;
    unsigned count = 40;
    uint64_t seed = 1;
    int rc = 0;

    if (argc < 4) {
        fprintf(stderr,
                "usage: %s <cases.json> <c_out.txt> [count] [seed]\n", argv[0]);
        return 2;
    }
    if (argc >= 4) {
        count = (unsigned)strtoul(argv[3], NULL, 10);
    }
    if (argc >= 5) {
        seed = strtoull(argv[4], NULL, 10);
    }
    rng_state = seed;
    c_out = fopen(argv[2], "w");
    if (c_out == NULL) {
        perror("c_out");
        return 2;
    }
    if (sp_logger_init(&log, SP_LOG_ERROR, 0) != 0) {
        fclose(c_out);
        return 2;
    }
    for (unsigned i = 0; i < count; i++) {
        struct gen_case c;
        struct sp_coin coin;
        struct sp_job_manager jm;
        json_object *res;
        char prev[65];

        gen_case(&c, i);
        memset(&coin, 0, sizeof(coin));
        snprintf(coin.symbol, sizeof(coin.symbol), "%s", c.symbol);
        snprintf(coin.pool_id, sizeof(coin.pool_id), "diff_%s", c.symbol);
        snprintf(coin.coinbase_text, sizeof(coin.coinbase_text), "%s",
                 c.coinbase_text);
        bytes_hex(c.out_script, c.out_script_len, coin.coinbase_script_hex);
        coin.extranonce2_size = (int)sizeof(c.en2);
        coin.version_mask = c.version_mask;
        coin.version_rolling = 1;

        memset(&jm, 0, sizeof(jm));
        if (sp_job_manager_init(&jm, &coin, &log) != 0) {
            rc = 1;
            break;
        }
        res = build_template_json(&c, prev, sizeof(prev));
        run_c_case(&jm, res, &c, c.share_ntime, c_out, i);
        json_object_array_add(cases, build_case_json(&c, res, c.share_ntime));
        json_object_put(res);
        sp_job_manager_destroy(&jm);
    }
    fclose(c_out);
    {
        FILE *f = fopen(argv[1], "w");

        if (f == NULL) {
            perror("cases");
            rc = 1;
        } else {
            fprintf(f, "%s\n",
                    json_object_to_json_string_ext(cases,
                                                   JSON_C_TO_STRING_PLAIN));
            fclose(f);
        }
    }
    json_object_put(cases);
    sp_logger_destroy(&log);
    return rc;
}
