#include <dirent.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <zmq.h>

#include "api.h"
#include "config.h"
#include "crypto.h"
#include "explorer.h"
#include "job.h"
#include "log.h"
#include "share.h"
#include "stratum.h"
#include "sv2.h"
#include "sv2_noise.h"
#include "vardiff.h"
#include "zmq_sub.h"

static int failures;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                              \
        }                                                                            \
    } while (0)

static void expect_hex(const uint8_t *got, size_t n, const char *want)
{
    char buf[4096];

    sp_hex_encode(got, n, buf);
    if (strcmp(buf, want) != 0) {
        fprintf(stderr, "FAIL hex:\n  got  %s\n  want %s\n", buf, want);
        failures++;
    }
}

static void test_sha256d(void)
{
    uint8_t out[32];

    CHECK(sp_sha256d("", 0, out) == 0);
    expect_hex(out, 32, "5df6e0e2761359d30a8275058e299fcc0381534545f55cf43e41983f5d4c9456");
    CHECK(sp_sha256d("abc", 3, out) == 0);
    expect_hex(out, 32, "4f8b42c22dd3729b519ba6f68d2da7cc5b2d606d05daed5ad5128cc03e6c6358");
}

static void test_hex(void)
{
    uint8_t buf[8];
    size_t n = 0;
    char out[17];

    CHECK(sp_hex_decode("00ff10", 6, buf, sizeof(buf), &n) == 0);
    CHECK(n == 3);
    CHECK(buf[0] == 0x00 && buf[1] == 0xff && buf[2] == 0x10);
    CHECK(sp_hex_decode("abc", 3, buf, sizeof(buf), &n) != 0);
    CHECK(sp_hex_decode("zz", 2, buf, sizeof(buf), &n) != 0);
    CHECK(sp_hex_decode("0011", 4, buf, 1, &n) != 0);
    sp_hex_encode(buf, 2, out);
    CHECK(strcmp(out, "00ff") == 0);
}

static void test_target(void)
{
    struct sp_target t;
    uint8_t hash[32];

    CHECK(sp_target_from_bits(0x1d00ffffu, &t) == 0);
    expect_hex(t.be, 32,
               "00000000ffff0000000000000000000000000000000000000000000000000000");
    CHECK(sp_target_from_bits(0x207fffffu, &t) == 0);
    expect_hex(t.be, 32,
               "7fffff0000000000000000000000000000000000000000000000000000000000");
    CHECK(sp_target_from_bits(0x05000001u, &t) == 0);
    expect_hex(t.be, 32,
               "0000000000000000000000000000000000000000000000000000000000010000");
    CHECK(sp_target_from_bits(0x22000001u, &t) == 0);
    expect_hex(t.be, 32,
               "0100000000000000000000000000000000000000000000000000000000000000");
    CHECK(sp_target_from_bits(0x00000000u, &t) != 0);
    CHECK(sp_target_from_bits(0x1d800000u, &t) != 0);
    CHECK(sp_target_from_bits(0x24000001u, &t) != 0);

    CHECK(sp_target_from_bits(0x1d00ffffu, &t) == 0);
    memset(hash, 0, sizeof(hash));
    CHECK(sp_target_meets(hash, &t) == 1);
    memset(hash, 0xff, sizeof(hash));
    CHECK(sp_target_meets(hash, &t) == 0);
    memset(hash, 0, sizeof(hash));
    for (size_t i = 0; i < 32; i++) {
        hash[i] = t.be[31 - i];
    }
    CHECK(sp_target_meets(hash, &t) == 1);
}

static void test_difficulty_target(void)
{
    struct sp_target d1, d2, d4, net;

    CHECK(sp_difficulty_to_target(1.0, &d1) == 0);
    CHECK(sp_target_from_bits(0x1d00ffffu, &net) == 0);
    CHECK(memcmp(d1.be, net.be, 32) == 0);
    CHECK(sp_difficulty_to_target(2.0, &d2) == 0);
    CHECK(sp_difficulty_to_target(4.0, &d4) == 0);
    CHECK(memcmp(d2.be, d1.be, 32) < 0);
    CHECK(memcmp(d4.be, d2.be, 32) < 0);
    CHECK(sp_difficulty_to_target(0.0, &d1) != 0);
    CHECK(sp_difficulty_to_target(-1.0, &d1) != 0);
}

static const char *TEST_CB1 =
    "01000000010000000000000000000000000000000000000000000000000000000000000000"
    "ffffffff1c03ccbbaa0a53706972616c506f6f6c0c";
static const char *TEST_CB2 =
    "ffffffff01e8030000000000001976a9140000000000000000000000000000000000000000"
    "88ac00000000";
static const char *TEST_BRANCH =
    "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20";

static void test_coinbase_merkle_header(void)
{
    uint8_t cb1[1024], cb2[1024], en1[4], en2[8];
    size_t cb1_len = 0, cb2_len = 0;
    uint8_t coinbase[4096];
    size_t cb_len = 0;
    uint8_t cb_hash[32];
    uint8_t branch[32];
    uint8_t merkle[32];
    uint8_t prev[32];
    uint8_t header[80];
    uint8_t hash[32];
    struct sp_target t;

    CHECK(sp_hex_decode(TEST_CB1, strlen(TEST_CB1), cb1, sizeof(cb1), &cb1_len) == 0);
    CHECK(sp_hex_decode(TEST_CB2, strlen(TEST_CB2), cb2, sizeof(cb2), &cb2_len) == 0);
    CHECK(sp_hex_decode("deadbeef", 8, en1, sizeof(en1), NULL) == 0);
    CHECK(sp_hex_decode("0011223344556677", 16, en2, sizeof(en2), NULL) == 0);
    CHECK(sp_build_coinbase(cb1, cb1_len, en1, sizeof(en1), en2, sizeof(en2), cb2,
                            cb2_len, coinbase, sizeof(coinbase), &cb_len) == 0);
    CHECK(cb_len == 58 + 4 + 8 + 43);
    CHECK(sp_sha256d(coinbase, cb_len, cb_hash) == 0);
    expect_hex(cb_hash, 32,
               "b1e4f1e21204a308adc18f8d94d52522a5e9d8e3f4034ca9332b15688caef315");

    CHECK(sp_hex_decode(TEST_BRANCH, 64, branch, sizeof(branch), NULL) == 0);
    CHECK(sp_merkle_root(cb_hash, &branch, 1, merkle) == 0);
    expect_hex(merkle, 32,
               "b7e7c20ca26a4623c6a17546642d50ba0a9568225e580c10d1f15fbfc0d4c347");

    CHECK(sp_hex_decode("0000000000000000000000000000000000000000000000000000000000000001",
                        64, prev, sizeof(prev), NULL) == 0);
    sp_build_header(0x20000000u, prev, merkle, 0x65b00000u, 0x207fffffu, 0x12345678u,
                    header);
    expect_hex(header, 80,
               "000000200000000000000000000000000000000000000000000000000000000001000000"
               "b7e7c20ca26a4623c6a17546642d50ba0a9568225e580c10d1f15fbfc0d4c347"
               "0000b065ffff7f2078563412");
    CHECK(sp_hash_header(header, hash) == 0);
    expect_hex(hash, 32,
               "42dd4050599d9e2f67057605fd7ce8cdb8425f87ef0068fe5bc32125e0302db7");
    CHECK(sp_target_from_bits(0x207fffffu, &t) == 0);
    CHECK(sp_target_meets(hash, &t) == 0);

    sp_build_header(0x20000000u, prev, merkle, 0x65b00000u, 0x207fffffu, 0, header);
    CHECK(sp_hash_header(header, hash) == 0);
    expect_hex(hash, 32,
               "fd49b70cb02cd323bb2224e5d0696f6083cea396684937f0b3e905e12e50367b");
    CHECK(sp_target_meets(hash, &t) == 1);
}

static void test_script_num_push(void)
{
    uint8_t buf[8];

    /* CScript << n: OP_0 / OP_N for 0..16 (BIP34 requires this exact form). */
    CHECK(sp_script_num_push(buf, sizeof(buf), 0) == 1);
    CHECK(buf[0] == 0x00);
    CHECK(sp_script_num_push(buf, sizeof(buf), 1) == 1);
    CHECK(buf[0] == 0x51);
    CHECK(sp_script_num_push(buf, sizeof(buf), 16) == 1);
    CHECK(buf[0] == 0x60);
    CHECK(sp_script_num_push(buf, sizeof(buf), 17) == 2);
    CHECK(buf[0] == 0x01 && buf[1] == 0x11);
    CHECK(sp_script_num_push(buf, sizeof(buf), 127) == 2);
    CHECK(buf[0] == 0x01 && buf[1] == 0x7f);
    CHECK(sp_script_num_push(buf, sizeof(buf), 128) == 3);
    CHECK(buf[0] == 0x02 && buf[1] == 0x80 && buf[2] == 0x00);
    CHECK(sp_script_num_push(buf, sizeof(buf), 255) == 3);
    CHECK(buf[0] == 0x02 && buf[1] == 0xff && buf[2] == 0x00);
    CHECK(sp_script_num_push(buf, sizeof(buf), 256) == 3);
    CHECK(buf[0] == 0x02 && buf[1] == 0x00 && buf[2] == 0x01);
    CHECK(sp_script_num_push(buf, sizeof(buf), 0x7fffff) == 4);
    CHECK(buf[0] == 0x03 && buf[1] == 0xff && buf[2] == 0xff && buf[3] == 0x7f);
    CHECK(sp_script_num_push(buf, sizeof(buf), 0x800000) == 5);
    CHECK(buf[0] == 0x04 && buf[1] == 0x00 && buf[2] == 0x00 && buf[3] == 0x80 &&
          buf[4] == 0x00);
    CHECK(sp_script_num_push(buf, 2, 0x800000) == (size_t)-1);
}

static void test_gbt_params(void)
{
    char buf[128];

    CHECK(sp_gbt_params_for_symbol("DGB", buf, sizeof(buf)) == 0);
    CHECK(strcmp(buf, "[{\"rules\":[\"segwit\",\"digidollar-oracle\"]},"
                      "\"sha256d\"]") == 0);
    CHECK(sp_gbt_params_for_symbol("BTC", buf, sizeof(buf)) == 0);
    CHECK(strcmp(buf, "[{\"rules\":[\"segwit\"]}]") == 0);
    CHECK(sp_gbt_params_for_symbol("BCH", buf, sizeof(buf)) == 0);
    CHECK(strcmp(buf, "[{\"rules\":[]}]") == 0);
    CHECK(sp_gbt_params_for_symbol("XEC", buf, sizeof(buf)) == 0);
    CHECK(strcmp(buf, "[{\"rules\":[]}]") == 0);
    CHECK(sp_gbt_params_for_symbol("DGB", buf, 8) != 0);
}

static void test_address_scripts(void)
{
    uint8_t script[64];
    size_t len = 0;

    CHECK(sp_address_to_script("D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z", "DGB", script,
                               sizeof(script), &len) == 0);
    CHECK(len == 25);
    expect_hex(script, len,
               "76a914000102030405060708090a0b0c0d0e0f1011121388ac");
    CHECK(sp_address_to_script("D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z", "BTC", script,
                               sizeof(script), &len) != 0);
    CHECK(sp_address_to_script("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", "BTC",
                               script, sizeof(script), &len) == 0);
    CHECK(len == 22);
    expect_hex(script, len, "0014751e76e8199196d454941c45d1b3a323f1433bd6");
    CHECK(sp_address_to_script("bitcoincash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvcnueldtz",
                               "BCH", script, sizeof(script), &len) == 0);
    CHECK(len == 25);
    expect_hex(script, len,
               "76a914000102030405060708090a0b0c0d0e0f1011121388ac");
    CHECK(sp_address_to_script("ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4", "XEC",
                               script, sizeof(script), &len) == 0);
    CHECK(len == 25);
    expect_hex(script, len,
               "76a914000102030405060708090a0b0c0d0e0f1011121388ac");
    CHECK(sp_address_to_script("qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4", "XEC",
                               script, sizeof(script), &len) == 0);
    CHECK(len == 25);
    CHECK(sp_address_to_script("ecash:pqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvkm4ar5kg", "XEC",
                               script, sizeof(script), &len) == 0);
    CHECK(len == 23);
    expect_hex(script, len, "a914000102030405060708090a0b0c0d0e0f1011121387");
    CHECK(sp_address_to_script("ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhdq", "XEC",
                               script, sizeof(script), &len) != 0);
}

static void test_ellswift(void)
{
    uint8_t enc[64];
    uint8_t x[32];

    if (!sp_sv2_ellswift_available()) {
        printf("ellswift: skipped (libsecp256k1 not available)\n");
        return;
    }
    /* BIP324 ellswift_decode vectors */
    CHECK(sp_hex_decode("0000000000000000000000000000000000000000000000000000000000000000"
                        "0000000000000000000000000000000000000000000000000000000000000000",
                        128, enc, sizeof(enc), NULL) == 0);
    CHECK(sp_sv2_ellswift_test_decode(enc, x) == 0);
    expect_hex(x, 32,
               "edd1fd3e327ce90cc7a3542614289aee9682003e9cf7dcc9cf2ca9743be5aa0c");
    CHECK(sp_hex_decode("0000000000000000000000000000000000000000000000000000000000000000"
                        "01d3475bf7655b0fb2d852921035b2ef607f49069b97454e6795251062741771",
                        128, enc, sizeof(enc), NULL) == 0);
    CHECK(sp_sv2_ellswift_test_decode(enc, x) == 0);
    expect_hex(x, 32,
               "b5da00b73cd6560520e7c364086e7cd23a34bf60d0e707be9fc34d4cd5fdfa2c");

    /* encode is randomized but must round-trip to the same x */
    CHECK(sp_sv2_ellswift_test_encode(x, enc) == 0);
    {
        uint8_t x2[32];
        CHECK(sp_sv2_ellswift_test_decode(enc, x2) == 0);
        CHECK(memcmp(x, x2, 32) == 0);
    }

    /* BIP324 v2_ecdh vectors */
    {
        uint8_t priv[32], ours[64], theirs[64], out[32];
        CHECK(sp_hex_decode("61062ea5071d800bbfd59e2e8b53d47d194b095ae5a4df04936b49772ef0d4d7",
                            64, priv, sizeof(priv), NULL) == 0);
        CHECK(sp_hex_decode("ec0adff257bbfe500c188c80b4fdd640f6b45a482bbc15fc7cef5931deff0aa1"
                            "86f6eb9bba7b85dc4dcc28b28722de1e3d9108b985e2967045668f66098e475b",
                            128, ours, sizeof(ours), NULL) == 0);
        CHECK(sp_hex_decode("a4a94dfce69b4a2a0a099313d10f9f7e7d649d60501c9e1d274c300e0d89aafa"
                            "ffffffffffffffffffffffffffffffffffffffffffffffffffffffff8faf88d5",
                            128, theirs, sizeof(theirs), NULL) == 0);
        CHECK(sp_sv2_ellswift_test_ecdh(priv, ours, theirs, 1, out) == 0);
        expect_hex(out, 32,
                   "c6992a117f5edbea70c3f511d32d26b9798be4b81a62eaee1a5acaa8459a3592");
    }
}

static void test_vardiff(void)
{
    struct sp_vardiff_state v;
    struct sp_vardiff_result r;
    const time_t t0 = 1000;

    /* disabled: never changes */
    sp_vardiff_init(&v, 0, 0.001, 100.0, 10, 5, 1.0);
    for (int i = 0; i < 20; i++) {
        CHECK(sp_vardiff_on_share(&v, t0 + i, 0, &r) == 0);
    }
    CHECK(v.last_diff == 1.0);

    /* manual difficulty: never changes, even with fast shares */
    sp_vardiff_init(&v, 1, 0.001, 100.0, 10, 5, 1.0);
    for (int i = 0; i < 20; i++) {
        CHECK(sp_vardiff_on_share(&v, t0 + i, 1, &r) == 0);
    }
    CHECK(v.last_diff == 1.0);
    CHECK(r.changed == 0);

    /* fast shares: rise after the count-based early retarget, then clamp */
    sp_vardiff_init(&v, 1, 0.001, 100.0, 10, 5, 1.0);
    CHECK(sp_vardiff_on_share(&v, t0, 0, &r) == 0);
    CHECK(sp_vardiff_on_share(&v, t0 + 1, 0, &r) == 0);
    CHECK(sp_vardiff_on_share(&v, t0 + 2, 0, &r) == 0);
    /* 4 shares in 3 s: 4x the expected count for retargetTime 5 / target 10,
     * so the retarget happens immediately instead of waiting 5 s. */
    CHECK(sp_vardiff_on_share(&v, t0 + 3, 0, &r) == 1);
    CHECK(r.changed == 1 && r.new_diff > 1.0);
    CHECK(sp_vardiff_on_share(&v, t0 + 4, 0, &r) == 0); /* window reset */
    for (int i = 5; i < 300; i++) {
        (void)sp_vardiff_on_share(&v, t0 + i, 0, &r);
    }
    CHECK(v.last_diff == 100.0);

    /* slow shares: fall to minDiff */
    sp_vardiff_init(&v, 1, 0.5, 100.0, 10, 5, 10.0);
    for (int i = 0; i < 300; i++) {
        (void)sp_vardiff_on_share(&v, t0 + i * 100, 0, &r);
    }
    CHECK(v.last_diff == 0.5);

    /* interval == target: hold */
    sp_vardiff_init(&v, 1, 0.001, 100.0, 10, 5, 4.0);
    for (int i = 0; i < 20; i++) {
        (void)sp_vardiff_on_share(&v, t0 + i * 10, 0, &r);
    }
    CHECK(v.last_diff == 4.0);
    CHECK(r.changed == 0);
}

static void test_vardiff_ramp(void)
{
    struct sp_vardiff_state v;
    struct sp_vardiff_result r;
    const time_t t0 = 5000;
    double first;

    /* ASIC on a tiny starting difficulty: hundreds of shares in one second.
     * The ramp cap (x16) plus count-based retarget must move it by orders of
     * magnitude without waiting retargetTime. */
    sp_vardiff_init(&v, 1, 0.001, 1e9, 10, 60, 0.001);
    first = v.last_diff;
    for (int i = 0; i < 400; i++) {
        (void)sp_vardiff_on_share(&v, t0, 0, &r);
    }
    CHECK(v.last_diff > first * 100.0);
    CHECK(v.last_diff <= 1e9);

    /* Forced bump used by the rate-limit guard. */
    sp_vardiff_init(&v, 1, 0.001, 1e9, 10, 60, 0.001);
    CHECK(sp_vardiff_force(&v, t0, 64.0, &r) == 1);
    CHECK(r.changed == 1);
    CHECK(fabs(r.new_diff - 0.064) < 1e-12);
    CHECK(fabs(v.last_diff - 0.064) < 1e-12);
    /* Manual difficulty: no vardiff activity at all. */
    CHECK(sp_vardiff_on_share(&v, t0, 1, &r) == 0);
}

static void test_hashrate_window(void)
{
    struct sp_pool_stats st;
    double hr = 0;
    double sps = 0;

    /* Two workers at diff 512 and 4096: the estimate is the weighted sum and
     * does not depend on the configured initial difficulty. */
    memset(&st, 0, sizeof(st));
    st.d1 = 512.0 + 4096.0;
    st.n1 = 2;
    sp_pool_stats_hashrate(&st, &hr, &sps);
    CHECK(fabs(hr - (512.0 + 4096.0) * 4294967296.0 / 60.0) < 1.0);
    CHECK(fabs(sps - 2.0 / 60.0) < 1e-12);

    /* Empty 1m window: fall back to 5m, then 15m. */
    memset(&st, 0, sizeof(st));
    st.d5 = 1024.0;
    st.n5 = 1;
    sp_pool_stats_hashrate(&st, &hr, &sps);
    CHECK(fabs(hr - 1024.0 * 4294967296.0 / 300.0) < 1.0);
    CHECK(fabs(sps - 1.0 / 300.0) < 1e-12);
    memset(&st, 0, sizeof(st));
    st.d15 = 2048.0;
    st.n15 = 2;
    sp_pool_stats_hashrate(&st, &hr, &sps);
    CHECK(fabs(hr - 2048.0 * 4294967296.0 / 900.0) < 1.0);
    memset(&st, 0, sizeof(st));
    sp_pool_stats_hashrate(&st, &hr, &sps);
    CHECK(hr == 0 && sps == 0);
    CHECK(sp_hashrate_from_window(0, 60) == 0);
    CHECK(sp_hashrate_from_window(1, 0) == 0);
}

static void test_job_history(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    struct sp_job_manager jm;
    struct sp_job old;
    struct sp_job got;
    struct sp_job unknown;
    struct json_object *gbt = NULL;
    struct sp_block_candidate cand;
    char err[256] = "";
    uint8_t en1[4] = {0xde, 0xad, 0xbe, 0xef};
    uint8_t en2[8] = {0};

    CHECK(cfg != NULL);
    if (cfg == NULL) {
        return;
    }
    sp_config_test_defaults(cfg);
    CHECK(sp_job_manager_init(&jm, &cfg->coins[0], NULL) == 0);
    CHECK(sp_job_manager_load_static(&jm) == 0);
    CHECK(sp_job_manager_snapshot(&jm, &old) == 0);

    /* Simulate a refresh that replaced the job: the old template moves to
     * the history ring (same bookkeeping sp_job_manager_refresh does). */
    pthread_rwlock_wrlock(&jm.lock);
    if (jm.gbt != NULL) {
        json_object_put(jm.gbt);
    }
    jm.gbt = json_object_new_object();
    json_object_object_add(jm.gbt, "transactions", json_object_new_array());
    {
        struct sp_job_history_entry *h = &jm.history[jm.history_next];

        h->job = jm.current;
        h->gbt = json_object_get(jm.gbt);
        jm.history_next = (jm.history_next + 1) % SP_JOB_HISTORY;
        jm.history_count = 1;
    }
    jm.current.seq++;
    snprintf(jm.current.id, sizeof(jm.current.id), "new-job");
    pthread_rwlock_unlock(&jm.lock);

    /* The validated job is no longer current but is still resolvable. */
    CHECK(sp_job_manager_template_for(&jm, &old, &got, &gbt) == 0);
    CHECK(gbt != NULL);
    CHECK(strcmp(got.id, old.id) == 0);
    if (gbt != NULL) {
        json_object_put(gbt);
    }

    /* And the block can still be assembled from it. */
    CHECK(sp_job_build_block(&jm, &old, en1, sizeof(en1), en2, sizeof(en2),
                             old.ntime, 0, old.version, &cand, err,
                             sizeof(err)) == 0);
    CHECK(cand.block_hex != NULL);
    CHECK(cand.height == old.height);
    CHECK(strlen(cand.hash) == 64);
    sp_block_candidate_free(&cand);

    /* A job neither current nor in history is refused. */
    unknown = old;
    unknown.seq += 1000;
    CHECK(sp_job_manager_template_for(&jm, &unknown, &got, &gbt) != 0);
    sp_job_manager_destroy(&jm);
    free(cfg);
}

static void test_coinbase_witness(void)
{
    static const char *legacy_hex =
        "01000000010000000000000000000000000000000000000000000000000000000000000000"
        "ffffffff1c03ccbbaa0a53706972616c506f6f6c0cdeadbeef0011223344556677ffffffff"
        "01e8030000000000001976a914000000000000000000000000000000000000000088ac"
        "00000000";
    static const char *witness_hex =
        "01000000000101000000000000000000000000000000000000000000000000000000000000"
        "0000ffffffff1c03ccbbaa0a53706972616c506f6f6c0cdeadbeef0011223344556677ffff"
        "ffff01e8030000000000001976a914000000000000000000000000000000000000000088ac"
        "01200000000000000000000000000000000000000000000000000000000000000000000000"
        "00";
    uint8_t legacy[256];
    uint8_t out[512];
    size_t legacy_len = 0;
    size_t out_len = 0;

    CHECK(sp_hex_decode(legacy_hex, strlen(legacy_hex), legacy, sizeof(legacy),
                        &legacy_len) == 0);
    CHECK(sp_coinbase_to_witness(legacy, legacy_len, out, sizeof(out), &out_len) == 0);
    CHECK(out_len == legacy_len + 36);
    expect_hex(out, out_len, witness_hex);
    CHECK(sp_coinbase_to_witness(legacy, legacy_len, out, legacy_len + 35,
                                 &out_len) != 0);
    CHECK(sp_coinbase_to_witness(legacy, 5, out, sizeof(out), &out_len) != 0);
}

static void test_authority_token(void)
{
    uint8_t pub[32];
    uint8_t back[32];
    char token[80];

    for (size_t i = 0; i < 32; i++) {
        pub[i] = (uint8_t)i;
    }
    CHECK(sp_sv2_authority_token(pub, token, sizeof(token)) == 0);
    CHECK(sp_sv2_authority_from_token(token, back) == 0);
    CHECK(memcmp(pub, back, 32) == 0);
    CHECK(sp_sv2_authority_token(pub, token, 8) != 0);
    CHECK(sp_sv2_authority_from_token("not-a-token", back) != 0);
}

static void test_sv2_encoding(void)
{
    uint8_t buf[8192];
    size_t len = 0;

    /* header: channel bit + 24-bit length */
    {
        uint8_t hdr[6];
        uint16_t ext;
        uint8_t type;
        uint32_t mlen;
        sp_sv2_encode_header(hdr, SP_SV2_CHANNEL_BIT, SP_SV2_MSG_SUBMIT_SHARES_STANDARD,
                             0x023456);
        CHECK(sp_sv2_decode_header(hdr, &ext, &type, &mlen) == 0);
        CHECK(ext == SP_SV2_CHANNEL_BIT);
        CHECK(type == SP_SV2_MSG_SUBMIT_SHARES_STANDARD);
        CHECK(mlen == 0x023456);
        CHECK(sp_sv2_is_channel_message(type) == 1);
        CHECK(sp_sv2_is_channel_message(SP_SV2_MSG_SETUP_CONNECTION) == 0);
    }
    /* SetupConnection round-trip */
    {
        struct sp_sv2_setup_connection in;
        struct sp_sv2_setup_connection out;
        memset(&in, 0, sizeof(in));
        in.protocol = 0;
        in.min_version = 2;
        in.max_version = 2;
        in.flags = 7;
        snprintf(in.endpoint, sizeof(in.endpoint), "127.0.0.1");
        in.endpoint_port = 3333;
        snprintf(in.vendor, sizeof(in.vendor), "vendor");
        snprintf(in.hardware, sizeof(in.hardware), "hw");
        snprintf(in.firmware, sizeof(in.firmware), "fw");
        snprintf(in.device, sizeof(in.device), "dev");
        CHECK(sp_sv2_encode_setup_connection(buf, sizeof(buf), &len, &in) == 0);
        CHECK(sp_sv2_decode_setup_connection(buf + 6, len - 6, &out) == 0);
        CHECK(out.protocol == 0 && out.min_version == 2 && out.max_version == 2);
        CHECK(out.flags == 7 && out.endpoint_port == 3333);
        CHECK(strcmp(out.endpoint, "127.0.0.1") == 0);
        CHECK(strcmp(out.vendor, "vendor") == 0 && strcmp(out.device, "dev") == 0);
        CHECK(sp_sv2_decode_setup_connection(buf + 6, len - 7, &out) != 0);
    }
    /* NewMiningJob with and without min_ntime */
    {
        struct sp_sv2_new_job in;
        struct sp_sv2_new_job out;
        memset(&in, 0, sizeof(in));
        in.channel_id = 3;
        in.job_id = 9;
        in.has_min_ntime = 1;
        in.min_ntime = 0x65b00000;
        in.version = 0x20000000;
        for (int i = 0; i < 32; i++) {
            in.merkle_root[i] = (uint8_t)i;
        }
        CHECK(sp_sv2_encode_new_job(buf, sizeof(buf), &len, &in) == 0);
        CHECK(sp_sv2_decode_new_job(buf + 6, len - 6, &out) == 0);
        CHECK(out.channel_id == 3 && out.job_id == 9 && out.has_min_ntime == 1);
        CHECK(out.min_ntime == 0x65b00000 && out.version == 0x20000000);
        CHECK(memcmp(out.merkle_root, in.merkle_root, 32) == 0);
        in.has_min_ntime = 0;
        CHECK(sp_sv2_encode_new_job(buf, sizeof(buf), &len, &in) == 0);
        CHECK(sp_sv2_decode_new_job(buf + 6, len - 6, &out) == 0);
        CHECK(out.has_min_ntime == 0);
    }
    /* NewExtendedMiningJob round-trip */
    {
        struct sp_sv2_new_extended_job in;
        struct sp_sv2_new_extended_job out;
        memset(&in, 0, sizeof(in));
        in.channel_id = 1;
        in.job_id = 2;
        in.has_min_ntime = 1;
        in.min_ntime = 123;
        in.version = 0x20000000;
        in.version_rolling_allowed = 1;
        in.merkle_count = 2;
        memset(in.merkle_path[0], 0xaa, 32);
        memset(in.merkle_path[1], 0xbb, 32);
        in.coinbase_prefix_len = 10;
        memset(in.coinbase_prefix, 0x11, 10);
        in.coinbase_suffix_len = 7;
        memset(in.coinbase_suffix, 0x22, 7);
        CHECK(sp_sv2_encode_new_extended_job(buf, sizeof(buf), &len, &in) == 0);
        CHECK(sp_sv2_decode_new_extended_job(buf + 6, len - 6, &out) == 0);
        CHECK(out.merkle_count == 2 && out.coinbase_prefix_len == 10);
        CHECK(out.coinbase_suffix_len == 7 && out.version_rolling_allowed == 1);
        CHECK(memcmp(out.merkle_path[1], in.merkle_path[1], 32) == 0);
    }
    /* SubmitSharesExtended round-trip */
    {
        struct sp_sv2_submit_extended in;
        struct sp_sv2_submit_extended out;
        memset(&in, 0, sizeof(in));
        in.base.channel_id = 4;
        in.base.sequence_num = 5;
        in.base.job_id = 6;
        in.base.nonce = 7;
        in.base.ntime = 8;
        in.base.version = 9;
        in.extranonce_len = 8;
        memset(in.extranonce, 0x33, 8);
        CHECK(sp_sv2_encode_submit_extended(buf, sizeof(buf), &len, &in) == 0);
        CHECK(sp_sv2_decode_submit_extended(buf + 6, len - 6, &out) == 0);
        CHECK(out.base.nonce == 7 && out.extranonce_len == 8);
        CHECK(memcmp(out.extranonce, in.extranonce, 8) == 0);
    }
    /* SetNewPrevHash round-trip */
    {
        struct sp_sv2_set_new_prev_hash in;
        struct sp_sv2_set_new_prev_hash out;
        memset(&in, 0, sizeof(in));
        in.channel_id = 1;
        in.job_id = 2;
        memset(in.prev_hash, 0xcc, 32);
        in.min_ntime = 3;
        in.nbits = 0x207fffff;
        CHECK(sp_sv2_encode_set_new_prev_hash(buf, sizeof(buf), &len, &in) == 0);
        CHECK(sp_sv2_decode_set_new_prev_hash(buf + 6, len - 6, &out) == 0);
        CHECK(out.nbits == 0x207fffff && out.min_ntime == 3);
        CHECK(memcmp(out.prev_hash, in.prev_hash, 32) == 0);
    }
    /* B0_32 bound: 33-byte prefix must fail to encode */
    {
        uint8_t target[32] = {0};
        uint8_t prefix[33] = {0};
        CHECK(sp_sv2_encode_open_standard_success(buf, sizeof(buf), &len, 1, 2,
                                                  target, prefix, sizeof(prefix),
                                                  0) != 0);
    }
}

static void test_log_sanitize(void)
{
    char buf[64];

    snprintf(buf, sizeof(buf), "worker\033[31mevil\nline");
    sp_log_sanitize(buf);
    CHECK(strchr(buf, '\033') == NULL);
    CHECK(strchr(buf, '\n') == NULL);
    CHECK(strstr(buf, "worker") != NULL);
}

static void test_utf8_sanitize(void)
{
    char buf[64];

    /* Valid sequences are preserved (2, 3 and 4 byte forms). */
    snprintf(buf, sizeof(buf), "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80");
    CHECK(sp_utf8_sanitize(buf) == strlen("caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80"));
    CHECK(strcmp(buf, "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80") == 0);

    /* Lone continuation, overlong, surrogate, >U+10FFFF, truncated, 0xFF. */
    snprintf(buf, sizeof(buf), "a\x80""b\xc0\x80""c\xed\xa0\x80""d\xf4\x90\x80\x80"
                              "e\xe2\x82""f\xff");
    (void)sp_utf8_sanitize(buf);
    CHECK(strcmp(buf, "a?b??c???d????e??f?") == 0);
}

static void test_prevhash(void)
{
    uint8_t display[32], stratum[32], header[32];

    memset(display, 0, sizeof(display));
    display[31] = 1;
    sp_prevhash_display_to_stratum(display, stratum);
    CHECK(stratum[3] == 1 && stratum[0] == 0 && stratum[31] == 0);
    sp_prevhash_stratum_to_header(stratum, header);
    CHECK(header[0] == 1);
    for (int i = 0; i < 32; i++) {
        if (i != 0) {
            CHECK(header[i] == 0);
        }
    }
}

static int write_temp(const char *content, char *path, size_t pathcap)
{
    int fd;
    FILE *f;

    snprintf(path, pathcap, "/tmp/opencode/sp-unit-XXXXXX");
    fd = mkstemp(path);
    if (fd < 0) {
        return -1;
    }
    f = fdopen(fd, "w");
    if (f == NULL) {
        close(fd);
        unlink(path);
        return -1;
    }
    if (fputs(content, f) < 0) {
        fclose(f);
        unlink(path);
        return -1;
    }
    if (fclose(f) != 0) {
        unlink(path);
        return -1;
    }
    return 0;
}

static const char *CONFIG_OK =
    "version: 1\n"
    "global:\n"
    "  log_level: debug\n"
    "  api_enabled: false\n"
    "database:\n"
    "  enabled: false\n"
    "coins:\n"
    "  - symbol: XEC\n"
    "    pool_id: xec_test\n"
    "    enabled: true\n"
    "    coinbase_text: \"Spiral Pool\"\n"
    "    fee_address: \"ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4\"\n"
    "    fee_percent: 1.0\n"
    "    stratum:\n"
    "      port: 3333\n"
    "      extranonce2_size: 8\n"
    "      difficulty:\n"
    "        initial: 0.000000001\n"
    "        allowMinerOverride: true\n"
    "      connection:\n"
    "        maxConnections: 8\n"
    "    test_template:\n"
    "      job_id: job-0001\n"
    "      prevhash: \"0000000000000000000000000000000000000000000000000000000000000001\"\n"
    "      coinb1: \"" "01000000010000000000000000000000000000000000000000000000000000000000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c" "\"\n"
    "      coinb2: \"" "ffffffff01e8030000000000001976a914000000000000000000000000000000000000000088ac00000000" "\"\n"
    "      merkle:\n"
    "        - \"" "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20" "\"\n"
    "      version: \"20000000\"\n"
    "      nbits: \"207fffff\"\n"
    "      ntime: \"65b00000\"\n";

static void test_config(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    char path[128];
    char err[512];

    CHECK(cfg != NULL);
    if (cfg == NULL) {
        return;
    }
    CHECK(write_temp(CONFIG_OK, path, sizeof(path)) == 0);
    CHECK(sp_config_load(cfg, path, err, sizeof(err)) == 0);
    CHECK(cfg->coin_count == 1);
    CHECK(cfg->coins[0].stratum_port == 3333);
    CHECK(cfg->coins[0].extranonce2_size == 8);
    CHECK(cfg->coins[0].test_template.enabled == 1);
    CHECK(cfg->coins[0].test_template.nbits == 0x207fffffu);
    CHECK(cfg->coins[0].test_template.merkle_count == 1);
    CHECK(cfg->coins[0].fee_percent == 1.0);
    CHECK(strcmp(cfg->coins[0].fee_address,
                 "ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4") == 0);
    CHECK(cfg->global.log_level == SP_LOG_DEBUG);
    CHECK(cfg->db.async == 1); /* C extension default: async writer on */
    CHECK(cfg->coins[0].vardiff_enabled == 1); /* vardiff on by default (QW-02) */
    unlink(path);

    {
        /* An explicit varDiff.enabled:false still wins over the default. */
        char variant[8192];
        const char *anchor = "        allowMinerOverride: true\n";
        const char *pos = strstr(CONFIG_OK, anchor);
        int n;

        CHECK(pos != NULL);
        n = snprintf(variant, sizeof(variant),
                     "%.*s%s%s%s", (int)(pos - CONFIG_OK), CONFIG_OK, anchor,
                     "        varDiff:\n          enabled: false\n",
                     pos + strlen(anchor));
        CHECK(n > 0 && (size_t)n < sizeof(variant));
        CHECK(write_temp(variant, path, sizeof(path)) == 0);
        CHECK(sp_config_load(cfg, path, err, sizeof(err)) == 0);
        CHECK(cfg->coins[0].vardiff_enabled == 0);
        unlink(path);
    }

    {
        char bad[8192];
        snprintf(bad, sizeof(bad), "%s", CONFIG_OK);
        char *p = strstr(bad, "nbits: \"207fffff\"");
        CHECK(p != NULL);
        if (p != NULL) {
            memcpy(p, "nbits: \"zzzzzzzz\"", strlen("nbits: \"zzzzzzzz\""));
        }
        CHECK(write_temp(bad, path, sizeof(path)) == 0);
        CHECK(sp_config_load(cfg, path, err, sizeof(err)) != 0);
        unlink(path);
    }

    {
        /* fee_percent must stay below 100... */
        char bad[8192];
        const char *old = "fee_percent: 1.0";
        const char *neu = "fee_percent: 100.0";
        const char *pos = strstr(CONFIG_OK, old);
        int n;

        CHECK(pos != NULL);
        n = snprintf(bad, sizeof(bad), "%.*s%s%s", (int)(pos - CONFIG_OK), CONFIG_OK,
                     neu, pos + strlen(old));
        CHECK(n > 0 && (size_t)n < sizeof(bad));
        CHECK(write_temp(bad, path, sizeof(path)) == 0);
        CHECK(sp_config_load(cfg, path, err, sizeof(err)) != 0);
        unlink(path);
    }

    {
        /* ...and a fee needs an address. */
        char bad[8192];
        const char *old = "fee_address: \"ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4\"";
        const char *neu = "fee_address: \"\"";
        const char *pos = strstr(CONFIG_OK, old);
        int n;

        CHECK(pos != NULL);
        n = snprintf(bad, sizeof(bad), "%.*s%s%s", (int)(pos - CONFIG_OK), CONFIG_OK,
                     neu, pos + strlen(old));
        CHECK(n > 0 && (size_t)n < sizeof(bad));
        CHECK(write_temp(bad, path, sizeof(path)) == 0);
        CHECK(sp_config_load(cfg, path, err, sizeof(err)) != 0);
        unlink(path);
    }

    free(cfg);
}

static int write_config_with_db(const char *db_block, char *path, size_t pathcap)
{
    static const char *anchor = "  enabled: false\n";
    const char *pos = strstr(CONFIG_OK, anchor);
    char buf[8192];
    int n;

    if (pos == NULL) {
        return -1;
    }
    n = snprintf(buf, sizeof(buf), "%.*s%s%s", (int)(pos - CONFIG_OK), CONFIG_OK,
                 db_block, pos + strlen(anchor));
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        return -1;
    }
    return write_temp(buf, path, pathcap);
}

static void test_config_db_compat(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    char path[128];
    char err[512];

    CHECK(cfg != NULL);
    if (cfg == NULL) {
        return;
    }

    /* Spiral production shape: no `enabled` key, camelCase SSL keys,
     * maxConnections up to 1000. The database must be enabled implicitly. */
    CHECK(write_config_with_db(
              "  host: 127.0.0.1\n"
              "  port: 5432\n"
              "  user: spiralstratum\n"
              "  password: secret\n"
              "  database: spiralstratum\n"
              "  maxConnections: 1000\n"
              "  sslMode: verify-full\n"
              "  sslRootCert: /etc/ssl/root.crt\n",
              path, sizeof(path)) == 0);
    CHECK(sp_config_load(cfg, path, err, sizeof(err)) == 0);
    CHECK(cfg->db.enabled == 1);
    CHECK(strcmp(cfg->db.sslmode, "verify-full") == 0);
    CHECK(strcmp(cfg->db.sslrootcert, "/etc/ssl/root.crt") == 0);
    CHECK(cfg->db.max_connections == 1000);
    CHECK(cfg->db.async == 1); /* absent key keeps the documented default on */
    unlink(path);

    /* async is a C extension defaulting to on; an explicit false wins. */
    CHECK(write_config_with_db("  host: h\n  user: u\n  database: d\n"
                               "  async: false\n", path, sizeof(path)) == 0);
    CHECK(sp_config_load(cfg, path, err, sizeof(err)) == 0);
    CHECK(cfg->db.async == 0);
    unlink(path);

    /* Go default when no SSL key is present: require. */
    CHECK(write_config_with_db("  host: 127.0.0.1\n  user: u\n  password: p\n"
                               "  database: d\n", path, sizeof(path)) == 0);
    CHECK(sp_config_load(cfg, path, err, sizeof(err)) == 0);
    CHECK(cfg->db.enabled == 1);
    CHECK(strcmp(cfg->db.sslmode, "require") == 0);
    unlink(path);

    /* Legacy lowercase key still works; explicit enabled:false wins. */
    CHECK(write_config_with_db("  enabled: false\n  host: 127.0.0.1\n"
                               "  user: u\n  database: d\n"
                               "  sslmode: disable\n", path, sizeof(path)) == 0);
    CHECK(sp_config_load(cfg, path, err, sizeof(err)) == 0);
    CHECK(cfg->db.enabled == 0);
    CHECK(strcmp(cfg->db.sslmode, "disable") == 0);
    unlink(path);

    /* Precedence: sslMode (Go spelling) wins over sslmode. */
    CHECK(write_config_with_db("  host: h\n  user: u\n  database: d\n"
                               "  sslmode: disable\n  sslMode: require\n",
                               path, sizeof(path)) == 0);
    CHECK(sp_config_load(cfg, path, err, sizeof(err)) == 0);
    CHECK(strcmp(cfg->db.sslmode, "require") == 0);
    unlink(path);

    /* The new ceiling is enforced. */
    CHECK(write_config_with_db("  host: h\n  user: u\n  database: d\n"
                               "  maxConnections: 1001\n",
                               path, sizeof(path)) == 0);
    CHECK(sp_config_load(cfg, path, err, sizeof(err)) != 0);
    unlink(path);

    free(cfg);
}

static void test_config_ports(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    char err[256];

    CHECK(cfg != NULL);
    if (cfg == NULL) {
        return;
    }
    /* A Stratum V2-only coin is a valid listener configuration. */
    sp_config_test_defaults(cfg);
    cfg->coins[0].stratum_port = 0;
    cfg->coins[0].stratum_v2_port = 6333;
    CHECK(sp_config_validate(cfg, err, sizeof(err)) == 0);

    /* The HTTP API port must not collide with a stratum listener: the pool
     * would start and then fail to bind the API. */
    cfg->global.api_enabled = 1;
    cfg->global.api_port = 6333;
    CHECK(sp_config_validate(cfg, err, sizeof(err)) != 0);
    cfg->global.api_port = 8090;
    CHECK(sp_config_validate(cfg, err, sizeof(err)) == 0);

    /* Stratum V2 inserts exactly 8 extranonce2 bytes; any other configured
     * size would build an invalid coinbase, so it is rejected at config time. */
    cfg->coins[0].extranonce2_size = 4;
    CHECK(sp_config_validate(cfg, err, sizeof(err)) != 0);
    cfg->coins[0].extranonce2_size = 8;
    CHECK(sp_config_validate(cfg, err, sizeof(err)) == 0);

    /* ZMQ is per node: enabled without an endpoint (silently ignored before)
     * and endpoints libzmq cannot use are configuration errors. */
    cfg->coins[0].node_count = 1;
    snprintf(cfg->coins[0].nodes[0].id, sizeof(cfg->coins[0].nodes[0].id), "n0");
    snprintf(cfg->coins[0].nodes[0].host, sizeof(cfg->coins[0].nodes[0].host),
             "127.0.0.1");
    cfg->coins[0].nodes[0].port = 18443;
    cfg->coins[0].nodes[0].zmq_enabled = 1;
    cfg->coins[0].nodes[0].zmq_endpoint[0] = '\0';
    CHECK(sp_config_validate(cfg, err, sizeof(err)) != 0);
    snprintf(cfg->coins[0].nodes[0].zmq_endpoint,
             sizeof(cfg->coins[0].nodes[0].zmq_endpoint), "udp://127.0.0.1:28332");
    CHECK(sp_config_validate(cfg, err, sizeof(err)) != 0);
    snprintf(cfg->coins[0].nodes[0].zmq_endpoint,
             sizeof(cfg->coins[0].nodes[0].zmq_endpoint), "tcp://127.0.0.1:28332");
    CHECK(sp_config_validate(cfg, err, sizeof(err)) == 0);
    /* Disabled ZMQ needs no endpoint. */
    cfg->coins[0].nodes[0].zmq_enabled = 0;
    cfg->coins[0].nodes[0].zmq_endpoint[0] = '\0';
    CHECK(sp_config_validate(cfg, err, sizeof(err)) == 0);
    free(cfg);
}

static void test_explorer_config(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    char path[128];
    char err[512];
    static const struct {
        const char *symbol;
        const char *url;
    } defaults[] = {
        {"DGB", "https://dgb.tokenview.io/"},
        {"BTC", "https://btc.tokenview.io/"},
        {"BCH", "https://bch.tokenview.io/"},
        {"XEC", "https://explorer.e.cash/"},
    };

    CHECK(cfg != NULL);
    if (cfg == NULL) {
        return;
    }
    /* The pure helpers. */
    CHECK(strcasecmp(sp_explorer_default_url("dgb"),
                     "https://dgb.tokenview.io/") == 0);
    CHECK(sp_explorer_default_url("LTC") == NULL);
    CHECK(sp_explorer_default_url(NULL) == NULL);
    CHECK(sp_explorer_url_valid("https://dgb.tokenview.io/"));
    CHECK(sp_explorer_url_valid("http://example.org/x?a=1"));
    CHECK(!sp_explorer_url_valid(NULL));
    CHECK(!sp_explorer_url_valid(""));
    CHECK(!sp_explorer_url_valid("javascript:alert(1)"));
    CHECK(!sp_explorer_url_valid("data:text/html,<script>x</script>"));
    CHECK(!sp_explorer_url_valid("ftp://example.org/"));
    CHECK(!sp_explorer_url_valid("http://"));
    CHECK(!sp_explorer_url_valid("//example.org/"));
    CHECK(!sp_explorer_url_valid("https://exa mple.org/"));
    CHECK(!sp_explorer_url_valid("https://example.org/\"onmouseover=x"));

    /* Default mapping per coin when the config has no web section. */
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
        sp_config_test_defaults(cfg);
        cfg->coins[0].stratum_port = 3333;
        snprintf(cfg->coins[0].symbol, sizeof(cfg->coins[0].symbol), "%s",
                 defaults[i].symbol);
        cfg->coins[0].explorer_url[0] = '\0';
        CHECK(sp_config_validate(cfg, err, sizeof(err)) == 0);
        CHECK(strcmp(cfg->coins[0].explorer_url, defaults[i].url) == 0);
    }
    /* A coin without a default gets no link, not a broken one. */
    sp_config_test_defaults(cfg);
    cfg->coins[0].stratum_port = 3333;
    snprintf(cfg->coins[0].symbol, sizeof(cfg->coins[0].symbol), "LTC");
    cfg->coins[0].explorer_url[0] = '\0';
    CHECK(sp_config_validate(cfg, err, sizeof(err)) == 0);
    CHECK(cfg->coins[0].explorer_url[0] == '\0');

    /* Override through the YAML web section. */
    {
        static const char *anchor = "    coinbase_text: \"Spiral Pool\"\n";
        const char *pos = strstr(CONFIG_OK, anchor);
        char variant[8192];
        int n;

        CHECK(pos != NULL);
        n = snprintf(variant, sizeof(variant),
                     "%.*s%s%s%s", (int)(pos - CONFIG_OK), CONFIG_OK, anchor,
                     "    web:\n      explorer_url: \"https://example.org/explorer\"\n",
                     pos + strlen(anchor));
        CHECK(n > 0 && (size_t)n < sizeof(variant));
        CHECK(write_temp(variant, path, sizeof(path)) == 0);
        CHECK(sp_config_load(cfg, path, err, sizeof(err)) == 0);
        CHECK(strcmp(cfg->coins[0].explorer_url, "https://example.org/explorer") == 0);
        unlink(path);
    }
    /* javascript: and other non-http(s) schemes are rejected at load. */
    {
        static const char *anchor = "    coinbase_text: \"Spiral Pool\"\n";
        const char *pos = strstr(CONFIG_OK, anchor);
        char variant[8192];
        int n;

        CHECK(pos != NULL);
        n = snprintf(variant, sizeof(variant),
                     "%.*s%s%s%s", (int)(pos - CONFIG_OK), CONFIG_OK, anchor,
                     "    web:\n      explorer_url: \"javascript:alert(1)\"\n",
                     pos + strlen(anchor));
        CHECK(n > 0 && (size_t)n < sizeof(variant));
        CHECK(write_temp(variant, path, sizeof(path)) == 0);
        CHECK(sp_config_load(cfg, path, err, sizeof(err)) != 0);
        unlink(path);
    }
    free(cfg);
}

static void test_share_validation(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    struct sp_job_manager jm;
    struct sp_job job;
    struct sp_target share_target;
    struct sp_share_result r;

    CHECK(cfg != NULL);
    if (cfg == NULL) {
        return;
    }
    sp_config_test_defaults(cfg);
    CHECK(sp_job_manager_init(&jm, &cfg->coins[0], NULL) == 0);
    CHECK(sp_job_manager_load_static(&jm) == 0);
    CHECK(sp_job_manager_snapshot(&jm, &job) == 0);
    CHECK(sp_difficulty_to_target(cfg->coins[0].initial_difficulty, &share_target) == 0);

    CHECK(sp_share_validate(&job, &share_target, (const uint8_t *)"\xde\xad\xbe\xef", 4,
                            job.id, "0011223344556677", "65b00000", "00000000", NULL,
                            8, 0, 0, &r) == 0);
    CHECK(r.is_block == 1);
    CHECK(r.error_code == 0);
    CHECK(sp_share_validate(&job, &share_target, (const uint8_t *)"\xde\xad\xbe\xef", 4,
                            job.id, "0011223344556677", "65b00000", "12345678", NULL,
                            8, 0, 0, &r) == 23);
    CHECK(strcmp(r.reason, "Low difficulty share") == 0);
    CHECK(sp_share_validate(&job, &share_target, (const uint8_t *)"\xde\xad\xbe\xef", 4,
                            job.id, "0011", "65b00000", "00000000", NULL, 8, 0, 0,
                            &r) == 20);
    CHECK(sp_share_validate(&job, &share_target, (const uint8_t *)"\xde\xad\xbe\xef", 4,
                            "no-such-job", "0011223344556677", "65b00000", "00000000",
                            NULL, 8, 0, 0, &r) == 21);
    CHECK(sp_share_validate(&job, &share_target, (const uint8_t *)"\xde\xad\xbe\xef", 4,
                            job.id, "0011223344556677", "65b00000", "00000000",
                            "00002000", 8, 0, 0x1fffe000u, &r) == 20);
    CHECK(sp_share_validate(&job, &share_target, (const uint8_t *)"\xde\xad\xbe\xef", 4,
                            job.id, "0011223344556677", "65b00000", "00000000",
                            "40000000", 8, 1, 0x1fffe000u, &r) == 20);

    {
        struct sp_job j2 = job;
        struct sp_target easy;
        char t[9];

        /* Same window as the Go reference: [job.ntime, job.ntime + 7200],
         * and reject timestamps near the uint32 wrap. An easy target keeps
         * this about ntime, not about mining luck. Rolling ntime backwards
         * is rejected: the block could fall under the node MTP and be
         * refused by submitblock after the share was accepted. */
        CHECK(sp_difficulty_to_target(1e-12, &easy) == 0);
        j2.ntime = 0x65b00000u;
        snprintf(t, sizeof(t), "%08x", j2.ntime);
        CHECK(sp_share_validate(&j2, &easy, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, j2.id, "0011223344556677", t, "00000000",
                                NULL, 8, 0, 0, &r) == 0);
        snprintf(t, sizeof(t), "%08x", j2.ntime - 1u);
        CHECK(sp_share_validate(&j2, &easy, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, j2.id, "0011223344556677", t, "00000000",
                                NULL, 8, 0, 0, &r) == 20);
        snprintf(t, sizeof(t), "%08x", j2.ntime - 7200u);
        CHECK(sp_share_validate(&j2, &easy, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, j2.id, "0011223344556677", t, "00000000",
                                NULL, 8, 0, 0, &r) == 20);
        snprintf(t, sizeof(t), "%08x", j2.ntime + 7200u);
        CHECK(sp_share_validate(&j2, &easy, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, j2.id, "0011223344556677", t, "00000000",
                                NULL, 8, 0, 0, &r) == 0);
        snprintf(t, sizeof(t), "%08x", j2.ntime + 7201u);
        CHECK(sp_share_validate(&j2, &easy, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, j2.id, "0011223344556677", t, "00000000",
                                NULL, 8, 0, 0, &r) == 20);
        /* Near the uint32 wrap the comparison must not wrap around, and the
         * template itself is rejected (year 2106+), like the Go. */
        j2.ntime = 0xffffff00u;
        CHECK(sp_share_validate(&j2, &easy, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, j2.id, "0011223344556677", "00000100", "00000000",
                                NULL, 8, 0, 0, &r) == 20);
        CHECK(sp_share_validate(&j2, &easy, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, j2.id, "0011223344556677", "ffffffff", "00000000",
                                NULL, 8, 0, 0, &r) == 20);
        CHECK(sp_share_validate(&j2, &easy, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, j2.id, "0011223344556677", "ffffff10", "00000000",
                                NULL, 8, 0, 0, &r) == 20);
    }

    {
        struct sp_dup_set dups;
        sp_dup_init(&dups);
        CHECK(sp_share_validate(&job, &share_target, (const uint8_t *)"\xde\xad\xbe\xef",
                                4, job.id, "0011223344556677", "65b00000", "00000000",
                                NULL, 8, 0, 0, &r) == 0);
        CHECK(sp_dup_check_and_add(&dups, job.id, &r) == 0);
        CHECK(sp_dup_check_and_add(&dups, job.id, &r) == 1);
    }

    /* Ring eviction of the hashed duplicate set: after SP_DUP_SLOTS distinct
     * shares the oldest one is gone (it would be a false negative only for a
     * share older than the whole ring, same as the previous linear ring). */
    {
        struct sp_dup_set dups;
        struct sp_share_result d;

        sp_dup_init(&dups);
        memset(&d, 0, sizeof(d));
        d.en2_len = 8;
        for (uint32_t i = 0; i < SP_DUP_SLOTS; i++) {
            d.nonce = i;
            CHECK(sp_dup_check_and_add(&dups, job.id, &d) == 0);
        }
        d.nonce = SP_DUP_SLOTS - 1;
        CHECK(sp_dup_check_and_add(&dups, job.id, &d) == 1);
        d.nonce = 0xdead0001; /* ring full: this insert evicts the oldest (nonce 0) */
        CHECK(sp_dup_check_and_add(&dups, job.id, &d) == 0);
        d.nonce = 0;
        CHECK(sp_dup_check_and_add(&dups, job.id, &d) == 0); /* evicted */
        d.nonce = 0;
        CHECK(sp_dup_check_and_add(&dups, job.id, &d) == 1); /* re-inserted */
    }

    /* The per-session midstate cache is keyed on (version, merkle root) but
     * the midstate covers the whole first 64-byte header block, prevhash
     * included. A job with the same id/seq/merkle/version but a different
     * prevhash (same-height reorg with an identical transaction set) must not
     * reuse it: the cached result has to be identical to the cold one. */
    {
        struct sp_share_cache cache;
        struct sp_share_result warm;
        struct sp_share_result cold;
        struct sp_job reorg = job;
        int rc_warm;
        int rc_cold;

        reorg.prevhash[0] ^= 0xff;
        reorg.prevhash[SP_SHA256_LEN - 1] ^= 0x01;
        sp_share_cache_init(&cache);
        /* Warm the cache with the original job (same id and seq). */
        (void)sp_share_validate_cached(&job, &share_target,
                                       (const uint8_t *)"\xde\xad\xbe\xef", 4,
                                       job.id, "0011223344556677", "65b00000",
                                       "00000000", NULL, 8, 0, 0, &cache, &warm);
        rc_warm = sp_share_validate_cached(&reorg, &share_target,
                                           (const uint8_t *)"\xde\xad\xbe\xef", 4,
                                           reorg.id, "0011223344556677", "65b00000",
                                           "00000000", NULL, 8, 0, 0, &cache, &warm);
        rc_cold = sp_share_validate(&reorg, &share_target,
                                    (const uint8_t *)"\xde\xad\xbe\xef", 4,
                                    reorg.id, "0011223344556677", "65b00000",
                                    "00000000", NULL, 8, 0, 0, &cold);
        CHECK(rc_warm == rc_cold);
        CHECK(warm.error_code == cold.error_code);
        CHECK(memcmp(warm.hash, cold.hash, SP_SHA256_LEN) == 0);
        CHECK(memcmp(warm.header, cold.header, SP_HEADER_LEN) == 0);
    }

    /* A test template with more merkle entries than the job array holds must
     * be rejected instead of overflowing it (config validation already bounds
     * it; the job manager keeps its own guard for direct callers). */
    cfg->coins[0].test_template.merkle_count = SP_MAX_MERKLE + 1;
    CHECK(sp_job_manager_load_static(&jm) != 0);
    cfg->coins[0].test_template.merkle_count = 1;

    /* A share validated against a job that has since been replaced must never
     * be submitted as part of the newer job's block: sp_job_submit_block
     * re-checks seq/id and refuses before touching the RPC. */
    {
        struct sp_job old;
        struct sp_rpc_client rpc;
        char err[128] = "";
        uint8_t en2[8] = {0};

        memset(&rpc, 0, sizeof(rpc));
        CHECK(sp_job_manager_snapshot(&jm, &old) == 0);
        pthread_rwlock_wrlock(&jm.lock);
        jm.gbt = json_object_new_object();
        jm.current.seq++; /* job rotated after the share was validated */
        pthread_rwlock_unlock(&jm.lock);
        CHECK(sp_job_submit_block(&jm, &old, &rpc, (const uint8_t *)"\xde\xad\xbe\xef",
                                  4, en2, sizeof(en2), old.ntime, 0, old.version,
                                  err, sizeof(err)) == SP_SUBMIT_ERROR);
        CHECK(strstr(err, "stale") != NULL);
    }

    /* Ban policy: low-diff (23) and stale/job-not-found (21) shares are honest
     * miner behaviour around a retarget or a job switch, not abuse. */
    CHECK(sp_share_error_counts_for_ban(20) == 1);
    CHECK(sp_share_error_counts_for_ban(21) == 0);
    CHECK(sp_share_error_counts_for_ban(22) == 1);
    CHECK(sp_share_error_counts_for_ban(23) == 0);

    sp_job_manager_destroy(&jm);
    free(cfg);
}

static void test_version_rolling(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    struct sp_job_manager jm;
    struct sp_job job;
    struct sp_target share_target;
    struct sp_share_result r;
    const uint8_t en1[4] = {0xde, 0xad, 0xbe, 0xef};

    CHECK(cfg != NULL);
    if (cfg == NULL) {
        return;
    }
    sp_config_test_defaults(cfg);
    CHECK(sp_job_manager_init(&jm, &cfg->coins[0], NULL) == 0);
    CHECK(sp_job_manager_load_static(&jm) == 0);
    CHECK(sp_job_manager_snapshot(&jm, &job) == 0);
    /* Daemon-set bit 0x00800000 lives INSIDE the BIP320 mask (DigiByte). */
    job.version = 0x20800202u;
    /* Very easy target so the hash always passes; this test is about the
     * version field, not about mining luck. */
    CHECK(sp_difficulty_to_target(1e-12, &share_target) == 0);

    /* No version bits: the template version (including the daemon bit) is
     * preserved. A clear-then-set formula would strip 0x00800000 here. */
    CHECK(sp_share_validate(&job, &share_target, en1, sizeof(en1), job.id,
                            "0011223344556677", "65b00000", "00000000", NULL, 8, 1,
                            0x1fffe000u, &r) == 0);
    CHECK(r.version == 0x20800202u);

    /* Rolled bits are ORed onto the base version, like the Go pool and the
     * miners do (never replacing the masked region). */
    CHECK(sp_share_validate(&job, &share_target, en1, sizeof(en1), job.id,
                            "0011223344556677", "65b00000", "00000000", "02768000",
                            8, 1, 0x1fffe000u, &r) == 0);
    CHECK(r.version == (0x20800202u | 0x02768000u));
    CHECK(r.header[0] == (uint8_t)(r.version & 0xff));

    sp_job_manager_destroy(&jm);
    free(cfg);
}

static void test_submitblock_result(void)
{
    /* BIP22: null means the block became the tip. The string results are
     * not transport failures; "inconclusive" is a valid block that did not
     * connect (competing block won the height) and "duplicate" is known. */
    CHECK(sp_submitblock_result(NULL) == SP_SUBMIT_OK);
    CHECK(sp_submitblock_result("") == SP_SUBMIT_OK);
    CHECK(sp_submitblock_result("inconclusive") == SP_SUBMIT_INCONCLUSIVE);
    CHECK(sp_submitblock_result("inconclusive-not-best-prevblk") ==
          SP_SUBMIT_INCONCLUSIVE);
    CHECK(sp_submitblock_result("duplicate") == SP_SUBMIT_DUPLICATE);
    CHECK(sp_submitblock_result("duplicate-inconclusive") == SP_SUBMIT_DUPLICATE);
    CHECK(sp_submitblock_result("bad-txnmrklroot") == SP_SUBMIT_ERROR);
    CHECK(sp_submitblock_result("high-hash") == SP_SUBMIT_ERROR);
    CHECK(sp_submitblock_result("rejected") == SP_SUBMIT_ERROR);
}

struct zmq_counter {
    _Atomic int blocks;
};

static void zmq_count_cb(void *arg)
{
    struct zmq_counter *c = arg;

    atomic_fetch_add_explicit(&c->blocks, 1, memory_order_relaxed);
}

/* End-to-end hashblock subscription against a local PUB socket: multipart
 * parsing, slow-joiner retransmission, malformed message draining and a clean
 * cross-thread stop. */
static void test_zmq_sub(void)
{
    void *ctx = zmq_ctx_new();
    void *pub = NULL;
    char endpoint[128];
    size_t len = sizeof(endpoint);
    struct sp_zmq_sub sub;
    struct sp_logger log;
    struct zmq_counter counter;

    atomic_init(&counter.blocks, 0);
    CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    pub = zmq_socket(ctx, ZMQ_PUB);
    CHECK(pub != NULL);
    if (pub == NULL) {
        zmq_ctx_term(ctx);
        return;
    }
    CHECK(zmq_bind(pub, "tcp://127.0.0.1:*") == 0);
    CHECK(zmq_getsockopt(pub, ZMQ_LAST_ENDPOINT, endpoint, &len) == 0);
    CHECK(sp_logger_init(&log, SP_LOG_WARN, 0) == 0);
    CHECK(sp_zmq_start(&sub, endpoint, zmq_count_cb, &counter, &log) == 0);
    /* PUB drops messages until the subscription reaches it (slow joiner), so
     * retransmit a well-formed [hashblock][32-byte hash][sequence] message. */
    for (int i = 0; i < 250 && atomic_load(&counter.blocks) == 0; i++) {
        uint8_t body[32] = {0};
        uint32_t seq = (uint32_t)i;

        (void)zmq_send(pub, "hashblock", 9, ZMQ_SNDMORE);
        (void)zmq_send(pub, body, sizeof(body), ZMQ_SNDMORE);
        (void)zmq_send(pub, &seq, sizeof(seq), 0);
        usleep(20000);
    }
    CHECK(atomic_load(&counter.blocks) > 0);

    /* A truncated hashblock message must be drained and not delivered. Wait
     * for the counter to be stable first: well-formed messages sent by the
     * loop above can still be queued in the SUB socket. */
    {
        int before;
        int last = -1;
        int stable_ms = 0;

        while (stable_ms < 300) {
            int now = atomic_load(&counter.blocks);

            if (now == last) {
                stable_ms += 20;
            } else {
                stable_ms = 0;
                last = now;
            }
            usleep(20000);
        }
        before = atomic_load(&counter.blocks);
        (void)zmq_send(pub, "hashblock", 9, ZMQ_SNDMORE);
        (void)zmq_send(pub, "short", 5, 0);
        usleep(150000);
        CHECK(atomic_load(&counter.blocks) == before);
    }

    /* Stop must join the callback thread: after this the counter can no
     * longer change and the stack objects are safe to leave. */
    sp_zmq_stop(&sub);
    {
        int after_stop = atomic_load(&counter.blocks);

        usleep(50000);
        CHECK(atomic_load(&counter.blocks) == after_stop);
    }
    zmq_close(pub);
    zmq_ctx_term(ctx);
    sp_logger_destroy(&log);
}

struct wait_probe {
    int fd;
    int wake_fd;
    int timeout_ms;
    _Atomic int result;
};

static void *wait_probe_thread(void *arg)
{
    struct wait_probe *p = arg;

    atomic_store(&p->result,
                 sp_sv2_wait_input(p->fd, p->wake_fd, p->timeout_ms));
    return NULL;
}

static int count_open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    int n = 0;

    if (d == NULL) {
        return -1;
    }
    while (readdir(d) != NULL) {
        n++;
    }
    closedir(d);
    return n;
}

static double monotonic_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* The SV2 session wait is woken by an eventfd instead of the 1 s poll
 * timeout; this checks the wake latency, the sticky/drained counter and the
 * fd lifetime (no leak, close only after join). */
static void test_sv2_wakeup(void)
{
    int sv[2];
    int wake;
    struct wait_probe p;
    pthread_t tid;
    uint64_t one = 1;
    double t0;
    double elapsed;
    int fds_before = count_open_fds();

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(wake >= 0);
    memset(&p, 0, sizeof(p));
    p.fd = sv[0];
    p.wake_fd = wake;
    p.timeout_ms = 5000;
    atomic_init(&p.result, -2);
    CHECK(pthread_create(&tid, NULL, wait_probe_thread, &p) == 0);
    usleep(50000); /* let the thread enter poll() */
    t0 = monotonic_ms();
    CHECK(write(wake, &one, sizeof(one)) == (ssize_t)sizeof(one));
    pthread_join(tid, NULL);
    elapsed = monotonic_ms() - t0;
    CHECK(atomic_load(&p.result) == 2);
    CHECK(elapsed < 100.0); /* was up to 1000 ms before the wakeup fd */
    printf("sv2 wakeup latency: %.3f ms\n", elapsed);

    /* The counter was drained: a second wait times out. */
    CHECK(sp_sv2_wait_input(sv[0], wake, 20) == 0);
    /* Socket input still wins. */
    CHECK(write(sv[1], "x", 1) == 1);
    CHECK(sp_sv2_wait_input(sv[0], wake, 1000) == 1);
    {
        char c;
        CHECK(read(sv[0], &c, 1) == 1);
    }
    /* wake_fd < 0: socket-only fallback. */
    CHECK(sp_sv2_wait_input(sv[0], -1, 20) == 0);

    close(sv[0]);
    close(sv[1]);
    close(wake);
    CHECK(count_open_fds() == fds_before);
}

/* Seq-keyed snapshot cache used on the per-share hot path: no-job, fill,
 * hit (including the in-place `created` advance) and replacement miss. */
static void test_snapshot_cached(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    struct sp_job_manager jm;
    struct sp_job cache;
    uint64_t seq = 0;
    int valid = 0;

    CHECK(cfg != NULL);
    if (cfg == NULL) {
        return;
    }
    sp_config_test_defaults(cfg);
    memset(&cache, 0, sizeof(cache));
    CHECK(sp_job_manager_init(&jm, &cfg->coins[0], NULL) == 0);
    CHECK(sp_job_manager_snapshot_cached(&jm, &cache, &seq, &valid) != 0);
    CHECK(sp_job_manager_load_static(&jm) == 0);

    CHECK(sp_job_manager_snapshot_cached(&jm, &cache, &seq, &valid) == 0);
    CHECK(valid == 1);
    CHECK(seq == jm.current.seq);
    CHECK(cache.height == jm.current.height);

    /* The unchanged-template refresh advances created without a seq bump;
     * a cache hit must still return the fresh value (D1). */
    pthread_rwlock_wrlock(&jm.lock);
    jm.current.created += 10;
    pthread_rwlock_unlock(&jm.lock);
    CHECK(sp_job_manager_snapshot_cached(&jm, &cache, &seq, &valid) == 0);
    CHECK(cache.created == jm.current.created);

    /* A real replacement bumps seq: the cache is refilled. */
    pthread_rwlock_wrlock(&jm.lock);
    jm.current.seq++;
    jm.current.height += 1;
    pthread_rwlock_unlock(&jm.lock);
    CHECK(sp_job_manager_snapshot_cached(&jm, &cache, &seq, &valid) == 0);
    CHECK(seq == jm.current.seq);
    CHECK(cache.height == jm.current.height);

    sp_job_manager_destroy(&jm);
    free(cfg);
}

/* Bounded fresh-work nudge after a duplicate share: a fixed cached share is
 * nudged once, repeats are not, and a different share waits for the
 * cooldown instead of stacking clean jobs. */
static void test_dup_notify_policy(void)
{
    struct sp_dup_notify_state st;
    char nonce[16];

    memset(&st, 0, sizeof(st));

    /* First replay of a cached share gets one nudge. */
    CHECK(sp_dup_notify_should_send(&st, "job-a", "00000001", 1000) == 1);
    /* The same share never nudges again. */
    CHECK(sp_dup_notify_should_send(&st, "job-a", "00000001", 1000) == 0);
    CHECK(sp_dup_notify_should_send(&st, "job-a", "00000001", 5000) == 0);
    /* A different share inside the cooldown is suppressed... */
    CHECK(sp_dup_notify_should_send(&st, "job-a", "00000002", 1030) == 0);
    /* ...and not recorded: it gets its nudge after the cooldown. */
    CHECK(sp_dup_notify_should_send(&st, "job-a", "00000002", 1060) == 1);
    /* A different job is a different fingerprint. */
    CHECK(sp_dup_notify_should_send(&st, "job-b", "00000002", 1120) == 1);
    CHECK(sp_dup_notify_should_send(&st, "job-b", "00000002", 1180) == 0);
    /* The ring only remembers the last SP_DUP_NOTIFY_RING fingerprints; an
     * evicted one may nudge again, but the cooldown still spaces it out. */
    for (int i = 0; i < SP_DUP_NOTIFY_RING; i++) {
        snprintf(nonce, sizeof(nonce), "%08x", 0x100 + i);
        CHECK(sp_dup_notify_should_send(&st, "job-c", nonce,
                                        1180 + 60 * (i + 1)) == 1);
    }
    CHECK(sp_dup_notify_should_send(&st, "job-a", "00000001", 3000) == 1);
    /* A backwards clock jump suppresses instead of flooding. */
    CHECK(sp_dup_notify_should_send(&st, "job-d", "00000009", 1000) == 0);
    /* NULL inputs are rejected. */
    CHECK(sp_dup_notify_should_send(NULL, "job-a", "00000001", 3000) == 0);
    CHECK(sp_dup_notify_should_send(&st, NULL, "00000001", 3000) == 0);
    CHECK(sp_dup_notify_should_send(&st, "job-a", NULL, 3000) == 0);
}

/* Long-window hashrate: accepted-share sum over a window -> H/s, with the
 * denominator clamped to the age of the oldest recorded share (a history
 * younger than the window must not divide by the full window). */
static void test_longhr_hashrate(void)
{
    double unit = 4294967296.0;

    /* History older than the window: the window itself is the denominator. */
    CHECK(fabs(sp_longhr_hashrate(3.0, 3600.0, 604800.0) -
               3.0 * unit / 3600.0) < 1e-6);
    /* History younger than the window: clamp to what exists. */
    CHECK(fabs(sp_longhr_hashrate(3.0, 604800.0, 3600.0) -
               3.0 * unit / 3600.0) < 1e-6);
    /* History exactly as long as the window. */
    CHECK(fabs(sp_longhr_hashrate(1.0, 86400.0, 86400.0) - unit / 86400.0) <
           1e-6);
    /* Guards: nothing to average over stays zero. */
    CHECK(sp_longhr_hashrate(0.0, 3600.0, 604800.0) == 0.0);
    CHECK(sp_longhr_hashrate(-1.0, 3600.0, 604800.0) == 0.0);
    CHECK(sp_longhr_hashrate(1.0, 0.0, 604800.0) == 0.0);
    CHECK(sp_longhr_hashrate(1.0, -3600.0, 604800.0) == 0.0);
    CHECK(sp_longhr_hashrate(1.0, 3600.0, 0.0) == 0.0);
    CHECK(sp_longhr_hashrate(1.0, 3600.0, -1.0) == 0.0);
}

int main(void)
{
    test_sha256d();    test_hex();
    test_target();
    test_difficulty_target();
    test_coinbase_merkle_header();
    test_prevhash();
    test_script_num_push();
    test_gbt_params();
    test_address_scripts();
    test_coinbase_witness();
    test_vardiff();
    test_vardiff_ramp();
    test_hashrate_window();
    test_job_history();
    test_ellswift();
    test_authority_token();
    test_sv2_encoding();
    test_log_sanitize();
    test_utf8_sanitize();
    test_config();
    test_config_db_compat();
    test_config_ports();
    test_explorer_config();
    test_share_validation();
    test_version_rolling();
    test_submitblock_result();
    test_zmq_sub();
    test_sv2_wakeup();
    test_snapshot_cached();
    test_dup_notify_policy();
    test_longhr_hashrate();

    if (failures != 0) {
        fprintf(stderr, "unit tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("unit tests: all passed\n");
    return 0;
}
