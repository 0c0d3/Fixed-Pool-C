/* Directed property tests for the block-assembly primitives.
 *
 * Complements tests/diff_harness.c (differential against the Go reference):
 * here the expected values are computed independently inside the test, with
 * emphasis on size boundaries and on inputs that must be rejected without
 * reading or writing out of bounds (run under ASan/UBSan with make test-asan).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "crypto.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static uint64_t rng_state = 0x123456789abcdefULL;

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

static size_t rnd_range(size_t n)
{
    return n == 0 ? 0 : (size_t)(rnd64() % n);
}

static void rnd_fill(uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = (uint8_t)rnd64();
    }
}

/* Independent CScriptNum reader: returns the number of bytes consumed and the
 * value, or 0 when the push is not minimal. */
static size_t csnum_parse(const uint8_t *p, size_t n, uint32_t *value)
{
    uint64_t v = 0;

    if (n == 0) {
        return 0;
    }
    if (p[0] == 0x00) {
        *value = 0;
        return 1;
    }
    if (p[0] >= 0x51 && p[0] <= 0x60) {
        *value = (uint32_t)(p[0] - 0x50);
        return 1;
    }
    if (p[0] > 5 || (size_t)p[0] + 1 > n) {
        return 0;
    }
    for (size_t i = 0; i < p[0]; i++) {
        v |= (uint64_t)p[1 + i] << (8 * i);
    }
    if (v > 0xffffffffu) {
        return 0;
    }
    /* Minimality: the top byte must not be a redundant sign byte. */
    if (p[0] > 1 && p[p[0]] == 0x00 && (p[p[0] - 1] & 0x80) == 0) {
        return 0;
    }
    if (p[0] == 1 && p[1] == 0x00) {
        return 0; /* 0 must be OP_0 */
    }
    if (p[0] == 1 && p[1] >= 0x01 && p[1] <= 0x10) {
        return 0; /* 1..16 must be OP_N */
    }
    *value = (uint32_t)v;
    return (size_t)p[0] + 1;
}

static void test_script_num_boundaries(void)
{
    static const uint32_t edges[] = {
        0, 1, 15, 16, 17, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff,
        0x10000, 0x7fffff, 0x800000, 0xffffff, 0x1000000, 0x7fffffff,
        0x80000000, 0xffffffff,
    };
    uint8_t buf[8];

    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
        uint32_t decoded = 0;
        size_t n = sp_script_num_push(buf, sizeof(buf), edges[i]);

        CHECK(n > 0 && n <= 6);
        CHECK(csnum_parse(buf, n, &decoded) == n);
        CHECK(decoded == edges[i]);
        CHECK(sp_script_num_push(buf, n - 1, edges[i]) == (size_t)-1);
    }
}

static void test_build_coinbase_sizes(void)
{
    uint8_t cb1[64];
    uint8_t cb2[64];
    uint8_t en1[32];
    uint8_t en2[32];
    uint8_t out[512];
    uint8_t want[512];

    rnd_fill(cb1, sizeof(cb1));
    rnd_fill(cb2, sizeof(cb2));
    rnd_fill(en1, sizeof(en1));
    rnd_fill(en2, sizeof(en2));
    for (size_t l1 = 0; l1 <= 32; l1++) {
        for (size_t l2 = 0; l2 <= 32; l2++) {
            size_t c1 = rnd_range(sizeof(cb1) + 1);
            size_t c2 = rnd_range(sizeof(cb2) + 1);
            size_t total = c1 + l1 + l2 + c2;
            size_t got = 0;

            memcpy(want, cb1, c1);
            memcpy(want + c1, en1, l1);
            memcpy(want + c1 + l1, en2, l2);
            memcpy(want + c1 + l1 + l2, cb2, c2);
            CHECK(sp_build_coinbase(cb1, c1, en1, l1, en2, l2, cb2, c2, out,
                                    sizeof(out), &got) == 0);
            CHECK(got == total);
            CHECK(memcmp(out, want, total) == 0);
            /* One byte short must fail without writing past the buffer. */
            if (total > 0) {
                CHECK(sp_build_coinbase(cb1, c1, en1, l1, en2, l2, cb2, c2, out,
                                        total - 1, &got) == -1);
            }
            CHECK(sp_build_coinbase(cb1, c1, en1, l1, en2, l2, cb2, c2, out,
                                    total, &got) == 0);
            /* NULL with non-zero length is rejected, NULL+0 is accepted. */
            CHECK(sp_build_coinbase(NULL, 1, en1, l1, en2, l2, cb2, c2, out,
                                    sizeof(out), &got) == -1);
            CHECK(sp_build_coinbase(NULL, 0, en1, l1, en2, l2, cb2, c2, out,
                                    sizeof(out), &got) == 0);
        }
    }
}

static void test_merkle_branches(void)
{
    uint8_t cb[SP_SHA256_LEN];
    uint8_t branches[SP_MAX_MERKLE][SP_SHA256_LEN];
    uint8_t out[SP_SHA256_LEN];
    uint8_t want[SP_SHA256_LEN];
    uint8_t pair[SP_SHA256_LEN * 2];

    rnd_fill(cb, sizeof(cb));
    for (size_t i = 0; i < SP_MAX_MERKLE; i++) {
        rnd_fill(branches[i], SP_SHA256_LEN);
    }
    for (size_t n = 0; n <= SP_MAX_MERKLE; n++) {
        memcpy(want, cb, SP_SHA256_LEN);
        for (size_t i = 0; i < n; i++) {
            memcpy(pair, want, SP_SHA256_LEN);
            memcpy(pair + SP_SHA256_LEN, branches[i], SP_SHA256_LEN);
            CHECK(sp_sha256d(pair, sizeof(pair), want) == 0);
        }
        CHECK(sp_merkle_root(cb, branches, n, out) == 0);
        CHECK(memcmp(out, want, SP_SHA256_LEN) == 0);
    }
    CHECK(sp_merkle_root(cb, branches, SP_MAX_MERKLE + 1, out) == -1);
    CHECK(sp_merkle_root(cb, NULL, 1, out) == -1);
}

static void test_witness_conversion(void)
{
    uint8_t tx[4096];
    uint8_t out[4096 + 36];
    uint8_t want[4096 + 36];

    for (int it = 0; it < 200; it++) {
        size_t len = 10 + rnd_range(sizeof(tx) - 10);
        size_t got = 0;

        rnd_fill(tx, len);
        for (size_t cap = 0; cap < len + 36; cap++) {
            CHECK(sp_coinbase_to_witness(tx, len, out, cap, &got) == -1);
        }
        CHECK(sp_coinbase_to_witness(tx, len, out, len + 36, &got) == 0);
        CHECK(got == len + 36);
        memcpy(want, tx, 4);
        want[4] = 0x00;
        want[5] = 0x01;
        memcpy(want + 6, tx + 4, len - 8);
        want[len - 2] = 0x01;
        want[len - 1] = 0x20;
        memset(want + len, 0, 32);
        memcpy(want + len + 32, tx + len - 4, 4);
        CHECK(memcmp(out, want, got) == 0);
    }
    {
        size_t got = 0;

        CHECK(sp_coinbase_to_witness(tx, 9, out, sizeof(out), &got) == -1);
        CHECK(sp_coinbase_to_witness(NULL, 10, out, sizeof(out), &got) == -1);
        CHECK(sp_coinbase_to_witness(tx, 10, NULL, sizeof(out), &got) == -1);
    }
}

static void test_hex_decode_bounds(void)
{
    static const size_t lens[] = {0, 1, 2, 255, 256, 257, 1000, 10000};
    char hex[20001];
    uint8_t out[256];

    for (size_t k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
        size_t n = lens[k];
        size_t got = 0;

        for (size_t i = 0; i < n * 2; i++) {
            hex[i] = "0123456789abcdef"[i % 16];
        }
        hex[n * 2] = '\0';
        if (n <= sizeof(out)) {
            CHECK(sp_hex_decode(hex, n * 2, out, sizeof(out), &got) == 0);
            CHECK(got == n);
        } else {
            CHECK(sp_hex_decode(hex, n * 2, out, sizeof(out), &got) == -1);
        }
        CHECK(sp_hex_decode(hex, n * 2 - (n > 0 ? 1 : 0), out, sizeof(out),
                            &got) == -1 ||
              n == 0);
    }
    CHECK(sp_hex_decode("zz", 2, out, sizeof(out), NULL) == -1);
    CHECK(sp_hex_decode("0", 1, out, sizeof(out), NULL) == -1);
    CHECK(sp_hex_decode(NULL, 2, out, sizeof(out), NULL) == -1);
    CHECK(sp_hex_decode("00", 2, NULL, 0, NULL) == -1);
}

static void test_header_layout(void)
{
    uint8_t prev[SP_SHA256_LEN];
    uint8_t merkle[SP_SHA256_LEN];
    uint8_t header[SP_HEADER_LEN];
    uint32_t version = rnd32();
    uint32_t ntime = rnd32();
    uint32_t nbits = rnd32();
    uint32_t nonce = rnd32();

    rnd_fill(prev, sizeof(prev));
    rnd_fill(merkle, sizeof(merkle));
    sp_build_header(version, prev, merkle, ntime, nbits, nonce, header);
    for (int i = 0; i < 4; i++) {
        CHECK(header[i] == (uint8_t)(version >> (8 * i)));
        CHECK(header[68 + i] == (uint8_t)(ntime >> (8 * i)));
        CHECK(header[72 + i] == (uint8_t)(nbits >> (8 * i)));
        CHECK(header[76 + i] == (uint8_t)(nonce >> (8 * i)));
    }
    for (size_t g = 0; g < 8; g++) {
        for (size_t b = 0; b < 4; b++) {
            CHECK(header[4 + g * 4 + b] == prev[g * 4 + (3 - b)]);
        }
    }
    CHECK(memcmp(header + 36, merkle, SP_SHA256_LEN) == 0);
}

/* A 100-output coinbase body must survive the witness conversion untouched. */
static void test_many_outputs(void)
{
    uint8_t tx[2048];
    uint8_t out[2048 + 36];
    size_t len = 0;
    size_t got = 0;

    memcpy(tx + len, "\x01\x00\x00\x00", 4);
    len += 4;
    tx[len++] = 0x01; /* inputs */
    memset(tx + len, 0, 32);
    len += 32;
    memset(tx + len, 0xff, 4);
    len += 4;
    tx[len++] = 0x00; /* scriptSig */
    tx[len++] = 0xff; /* sequence */
    tx[len++] = 0xff;
    tx[len++] = 0xff;
    tx[len++] = 0xff;
    tx[len++] = 100; /* 100 outputs: 1-byte varint */
    for (int i = 0; i < 100; i++) {
        memset(tx + len, 0, 8);
        len += 8;
        tx[len++] = 1;
        tx[len++] = (uint8_t)i;
    }
    memset(tx + len, 0, 4); /* locktime */
    len += 4;
    CHECK(sp_coinbase_to_witness(tx, len, out, sizeof(out), &got) == 0);
    CHECK(got == len + 36);
    CHECK(memcmp(out, tx, 4) == 0);
    CHECK(out[4] == 0x00 && out[5] == 0x01);
    CHECK(memcmp(out + 6, tx + 4, len - 8) == 0);
    CHECK(memcmp(out + got - 4, tx + len - 4, 4) == 0);
}

/* The midstate after the first 64-byte block must reproduce the full
 * SHA256d of the 80-byte header exactly. */
static void test_sha_midstate(void)
{
    for (int it = 0; it < 2000; it++) {
        uint8_t header[SP_HEADER_LEN];
        uint8_t full[SP_SHA256_LEN];
        uint8_t mid_hash[SP_SHA256_LEN];
        struct sp_sha256_midstate ms;

        rnd_fill(header, sizeof(header));
        CHECK(sp_sha256d(header, sizeof(header), full) == 0);
        CHECK(sp_sha256_midstate_init(header, &ms) == 0);
        CHECK(sp_sha256d_from_midstate(&ms, header + 64, 16, mid_hash) == 0);
        CHECK(memcmp(full, mid_hash, SP_SHA256_LEN) == 0);
    }
}

int main(void)
{
    test_script_num_boundaries();
    test_build_coinbase_sizes();
    test_merkle_branches();
    test_witness_conversion();
    test_hex_decode_bounds();
    test_header_layout();
    test_many_outputs();
    test_sha_midstate();
    if (failures != 0) {
        fprintf(stderr, "property tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("property tests: all passed\n");
    return 0;
}
