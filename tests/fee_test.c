/* Regression test: pool fee output in the getblocktemplate coinbase.
 *
 * Before the fix this port parsed no fee_address/fee_percent at all and paid
 * the whole remaining coinbase value to the miner output: the 1% pool fee
 * silently disappeared from every block. The Go reference always emits a
 * separate fee output, even when fee_address == address.
 *
 * Built against job.c with -DSP_TEST_BUILD (like the differential harness) so
 * it can drive build_gbt_job directly.
 */
#include <json-c/json.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config.h"
#include "crypto.h"
#include "job.h"
#include "log.h"

/* Provided by src/job.c when compiled with -DSP_TEST_BUILD. */
int sp_job_build_from_template(struct sp_job_manager *jm, struct json_object *res,
                              struct sp_job *j, char *err, size_t errcap);

static int failures;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                              \
        }                                                                            \
    } while (0)

#define ADDR_A "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z"
#define ADDR_B "D8L5M5ig4zq6BEYfMgLJvwZuaBxaCD3HNr"
#define XEC_ADDR "ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4"
#define STAKING_HEX "76a914000102030405060708090a0b0c0d0e0f1011121388ac"

struct cb_out {
    uint64_t value;
    uint8_t script[512];
    size_t len;
};

static uint64_t rd_le64(const uint8_t *p)
{
    uint64_t v = 0;

    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

static int rd_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *out)
{
    uint8_t b;

    if (*pos >= len) {
        return -1;
    }
    b = buf[(*pos)++];
    if (b < 0xfd) {
        *out = b;
        return 0;
    }
    if (b == 0xfd) {
        if (*pos + 2 > len) {
            return -1;
        }
        *out = (uint64_t)buf[*pos] | ((uint64_t)buf[*pos + 1] << 8);
        *pos += 2;
        return 0;
    }
    if (b == 0xfe) {
        if (*pos + 4 > len) {
            return -1;
        }
        *out = (uint64_t)buf[*pos] | ((uint64_t)buf[*pos + 1] << 8) |
               ((uint64_t)buf[*pos + 2] << 16) | ((uint64_t)buf[*pos + 3] << 24);
        *pos += 4;
        return 0;
    }
    if (*pos + 8 > len) {
        return -1;
    }
    *out = rd_le64(buf + *pos);
    *pos += 8;
    return 0;
}

/* Outputs of coinb2: [sequence][count][value][script]... [locktime] */
static int parse_coinb2(const struct sp_job *j, struct cb_out *outs, size_t cap,
                        size_t *count)
{
    size_t pos = 4;
    uint64_t n = 0;

    if (j->coinb2_len < 5 ||
        rd_varint(j->coinb2, j->coinb2_len, &pos, &n) != 0 || n > cap) {
        return -1;
    }
    for (uint64_t i = 0; i < n; i++) {
        uint64_t sl = 0;

        if (pos + 8 > j->coinb2_len) {
            return -1;
        }
        outs[i].value = rd_le64(j->coinb2 + pos);
        pos += 8;
        if (rd_varint(j->coinb2, j->coinb2_len, &pos, &sl) != 0 ||
            sl > sizeof(outs[i].script) || pos + sl > j->coinb2_len) {
            return -1;
        }
        memcpy(outs[i].script, j->coinb2 + pos, (size_t)sl);
        outs[i].len = (size_t)sl;
        pos += (size_t)sl;
    }
    *count = (size_t)n;
    return 0;
}

static json_object *template_json(uint64_t coinbasevalue)
{
    json_object *res = json_object_new_object();

    json_object_object_add(res, "version", json_object_new_int64(0x20000000));
    json_object_object_add(res, "previousblockhash",
                           json_object_new_string(
                               "0000000000000000000000000000000000000000000000000000000000000001"));
    json_object_object_add(res, "height", json_object_new_int64(1000));
    json_object_object_add(res, "curtime", json_object_new_int64(1700000000));
    json_object_object_add(res, "bits", json_object_new_string("1d00ffff"));
    json_object_object_add(res, "coinbasevalue",
                           json_object_new_int64((int64_t)coinbasevalue));
    json_object_object_add(res, "transactions", json_object_new_array());
    return res;
}

struct case_coin {
    const char *symbol;
    const char *address;
    const char *coinbase_script_hex;
    const char *fee_address;
    double fee_percent;
};

static int run_case_ex(const struct case_coin *cc, json_object *tmpl,
                       struct sp_job *job, struct cb_out *outs, size_t *nout,
                       int expect_fail)
{
    struct sp_coin coin;
    struct sp_job_manager jm;
    struct sp_logger log;
    char err[256] = "";
    int rc;

    memset(&coin, 0, sizeof(coin));
    snprintf(coin.symbol, sizeof(coin.symbol), "%s", cc->symbol);
    snprintf(coin.pool_id, sizeof(coin.pool_id), "fee_test");
    if (cc->address != NULL) {
        snprintf(coin.address, sizeof(coin.address), "%s", cc->address);
    }
    if (cc->coinbase_script_hex != NULL) {
        snprintf(coin.coinbase_script_hex, sizeof(coin.coinbase_script_hex), "%s",
                 cc->coinbase_script_hex);
    }
    if (cc->fee_address != NULL) {
        snprintf(coin.fee_address, sizeof(coin.fee_address), "%s", cc->fee_address);
    }
    coin.fee_percent = cc->fee_percent;
    coin.extranonce2_size = 8;

    if (sp_logger_init(&log, SP_LOG_ERROR, 0) != 0) {
        json_object_put(tmpl);
        return -1;
    }
    if (sp_job_manager_init(&jm, &coin, &log) != 0) {
        sp_logger_destroy(&log);
        json_object_put(tmpl);
        return -1;
    }
    rc = sp_job_build_from_template(&jm, tmpl, job, err, sizeof(err));
    json_object_put(tmpl);
    sp_job_manager_destroy(&jm);
    sp_logger_destroy(&log);
    if (rc != 0) {
        if (!expect_fail) {
            fprintf(stderr, "  build failed: %s\n", err);
        }
        return -1;
    }
    return parse_coinb2(job, outs, 8, nout);
}

static int run_case(const struct case_coin *cc, json_object *tmpl,
                    struct sp_job *job, struct cb_out *outs, size_t *nout)
{
    return run_case_ex(cc, tmpl, job, outs, nout, 0);
}

static void test_fee_same_address(void)
{
    struct case_coin cc = {"DGB", ADDR_A, NULL, ADDR_A, 1.0};
    struct sp_job job;
    struct cb_out outs[8];
    size_t n = 0;
    uint8_t want[SP_MAX_ADDR];
    size_t want_len = 0;

    CHECK(sp_address_to_script(ADDR_A, "DGB", want, sizeof(want), &want_len) == 0);
    CHECK(run_case(&cc, template_json(100000000), &job, outs, &n) == 0);
    /* The regression: fee_address == address must still be a SEPARATE output
     * (the Go pool does not merge them). */
    CHECK(n == 2);
    if (n == 2) {
        CHECK(outs[0].value == 99000000);
        CHECK(outs[1].value == 1000000);
        CHECK(outs[0].value + outs[1].value == 100000000);
        CHECK(outs[0].len == want_len &&
              memcmp(outs[0].script, want, want_len) == 0);
        CHECK(outs[1].len == want_len &&
              memcmp(outs[1].script, want, want_len) == 0);
    }
}

static void test_fee_distinct_address(void)
{
    struct case_coin cc = {"DGB", ADDR_A, NULL, ADDR_B, 2.5};
    struct sp_job job;
    struct cb_out outs[8];
    size_t n = 0;
    uint8_t miner[SP_MAX_ADDR];
    uint8_t fee[SP_MAX_ADDR];
    size_t miner_len = 0;
    size_t fee_len = 0;

    CHECK(sp_address_to_script(ADDR_A, "DGB", miner, sizeof(miner), &miner_len) == 0);
    CHECK(sp_address_to_script(ADDR_B, "DGB", fee, sizeof(fee), &fee_len) == 0);
    CHECK(run_case(&cc, template_json(123456789), &job, outs, &n) == 0);
    CHECK(n == 2);
    if (n == 2) {
        /* trunc(123456789 * 2.5 / 100) = 3086419 */
        CHECK(outs[1].value == 3086419);
        CHECK(outs[0].value == 120370370);
        CHECK(outs[0].value + outs[1].value == 123456789);
        CHECK(outs[0].len == miner_len &&
              memcmp(outs[0].script, miner, miner_len) == 0);
        CHECK(outs[1].len == fee_len &&
              memcmp(outs[1].script, fee, fee_len) == 0);
    }
}

static void test_fee_ordering_with_witness_and_oracle(void)
{
    const char *wc = "6a24aa21a9ed"
                     "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    const char *oracle = "6a0b0102030405060708090a0b0c";
    struct case_coin cc = {"DGB", ADDR_A, NULL, ADDR_A, 1.0};
    struct sp_job job;
    struct cb_out outs[8];
    size_t n = 0;
    json_object *tmpl = template_json(100000000);

    json_object_object_add(tmpl, "default_witness_commitment",
                           json_object_new_string(wc));
    json_object_object_add(tmpl, "default_oracle_commitment",
                           json_object_new_string(oracle));
    CHECK(run_case(&cc, tmpl, &job, outs, &n) == 0);
    /* Same order as the Go reference: miner, fee, witness, oracle. */
    CHECK(n == 4);
    if (n == 4) {
        CHECK(outs[0].value == 99000000);
        CHECK(outs[1].value == 1000000);
        CHECK(outs[2].value == 0 && outs[2].script[0] == 0x6a);
        CHECK(outs[3].value == 0 && outs[3].len == 14 &&
              outs[3].script[0] == 0x6a);
        CHECK(outs[0].value + outs[1].value + outs[2].value + outs[3].value ==
              100000000);
    }
}

static void test_no_fee_and_edge_values(void)
{
    struct sp_job job;
    struct cb_out outs[8];
    size_t n = 0;

    {
        struct case_coin cc = {"DGB", ADDR_A, NULL, ADDR_A, 0.0};

        CHECK(run_case(&cc, template_json(100000000), &job, outs, &n) == 0);
        CHECK(n == 1 && outs[0].value == 100000000);
    }
    {
        /* fee rounds to zero: no extra output, nothing lost */
        struct case_coin cc = {"DGB", ADDR_A, NULL, ADDR_A, 1.0};

        CHECK(run_case(&cc, template_json(50), &job, outs, &n) == 0);
        CHECK(n == 1 && outs[0].value == 50);
    }
    {
        struct case_coin cc = {"DGB", ADDR_A, NULL, ADDR_A, 1.0};

        CHECK(run_case(&cc, template_json(0), &job, outs, &n) == 0);
        CHECK(n == 1 && outs[0].value == 0);
    }
}

static void test_fee_after_mandatory_xec_outputs(void)
{
    struct case_coin cc = {"XEC", NULL, STAKING_HEX, XEC_ADDR, 1.0};
    struct sp_job job;
    struct cb_out outs[8];
    size_t n = 0;
    json_object *tmpl = template_json(1000);
    json_object *cbt = json_object_new_object();
    json_object *mf = json_object_new_object();
    json_object *addrs = json_object_new_array();
    json_object *sr = json_object_new_object();
    json_object *ps = json_object_new_object();

    json_object_array_add(addrs, json_object_new_string(XEC_ADDR));
    json_object_object_add(mf, "addresses", addrs);
    json_object_object_add(mf, "minimumvalue", json_object_new_int64(100));
    json_object_object_add(cbt, "minerfund", mf);
    json_object_object_add(ps, "hex", json_object_new_string(STAKING_HEX));
    json_object_object_add(sr, "payoutscript", ps);
    json_object_object_add(sr, "minimumvalue", json_object_new_int64(50));
    json_object_object_add(cbt, "stakingrewards", sr);
    json_object_object_add(tmpl, "coinbasetxn", cbt);

    CHECK(run_case(&cc, tmpl, &job, outs, &n) == 0);
    /* remaining = 1000 - 100 - 50 = 850; fee = 8; miner = 842 */
    CHECK(n == 4);
    if (n == 4) {
        CHECK(outs[0].value == 842);
        CHECK(outs[1].value == 8);
        CHECK(outs[2].value == 100);
        CHECK(outs[3].value == 50);
        CHECK(outs[0].value + outs[1].value + outs[2].value + outs[3].value ==
              1000);
    }
}

static void test_invalid_fee_config(void)
{
    struct sp_job job;
    struct cb_out outs[8];
    size_t n = 0;

    {
        /* fee_percent without fee_address must fail closed, never silently
         * pay the whole reward to the miner. */
        struct case_coin cc = {"DGB", ADDR_A, NULL, NULL, 1.0};

        CHECK(run_case_ex(&cc, template_json(100000000), &job, outs, &n, 1) != 0);
    }
    {
        struct case_coin cc = {"DGB", ADDR_A, NULL, ADDR_A, 100.0};

        CHECK(run_case_ex(&cc, template_json(100000000), &job, outs, &n, 1) != 0);
    }
    {
        struct case_coin cc = {"DGB", ADDR_A, NULL, "Dnotanaddress", 1.0};

        CHECK(run_case_ex(&cc, template_json(100000000), &job, outs, &n, 1) != 0);
    }
}

int main(void)
{
    test_fee_same_address();
    test_fee_distinct_address();
    test_fee_ordering_with_witness_and_oracle();
    test_no_fee_and_edge_values();
    test_fee_after_mandatory_xec_outputs();
    test_invalid_fee_config();
    if (failures != 0) {
        fprintf(stderr, "fee_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("fee_test: all checks passed\n");
    return 0;
}
