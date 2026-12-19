#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config.h"
#include "crypto.h"
#include "job.h"
#include "share.h"

#define ITERS 200000

static double now_seconds(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

#define TIME(label, ...)                                                      \
    do {                                                                       \
        double t0_ = now_seconds();                                            \
        for (int i_ = 0; i_ < ITERS; i_++) {                                    \
            __VA_ARGS__;                                                              \
        }                                                                      \
        double e_ = now_seconds() - t0_;                                       \
        printf("%-24s %8.1f ns/op\n", label, e_ * 1e9 / ITERS);                 \
    } while (0)

int main(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    struct sp_job_manager jm;
    struct sp_job job;
    struct sp_target share_target;
    struct sp_share_result r;
    struct sp_share_cache cache;
    char nonce_hex[9];
    char en2_hex[17];
    uint8_t en1[4] = {0xde, 0xad, 0xbe, 0xef};
    volatile int sink = 0;

    sp_config_test_defaults(cfg);
    sp_job_manager_init(&jm, &cfg->coins[0], NULL);
    sp_job_manager_load_static(&jm);
    sp_job_manager_snapshot(&jm, &job);
    sp_difficulty_to_target(cfg->coins[0].initial_difficulty, &share_target);
    sp_share_cache_init(&cache);
    printf("job: id=%s merkle=%zu cb1=%zu cb2=%zu version=%08x nbits=%08x ntime=%08x\n",
           job.id, job.merkle_count, job.coinb1_len, job.coinb2_len, job.version,
           job.nbits, job.ntime);

    TIME("difficulty_to_target", sink += sp_difficulty_to_target(1.0, &share_target));
    {
        struct sp_target ht;
        memset(&ht, 1, sizeof(ht));
        TIME("target_difficulty", sink += (int)sp_target_difficulty(&ht));
    }
    TIME("target_from_bits", {
        struct sp_target t;
        sink += sp_target_from_bits(job.nbits, &t);
    });
    TIME("sha256d(coinbase~100B)", {
        uint8_t cb[128], h[32];
        sink += sp_sha256d(cb, 100, h);
    });
    TIME("merkle_root(1 branch)", {
        uint8_t cb[32] = {0}, br[1][32] = {{0}}, out[32];
        sink += sp_merkle_root(cb, br, 1, out);
    });
    TIME("validate_cached same-en2", {
        snprintf(nonce_hex, sizeof(nonce_hex), "%08x", i_);
        sink += sp_share_validate_cached(&job, &share_target, en1, sizeof(en1),
                                         job.id, "0011223344556677", "65b00000",
                                         nonce_hex, NULL, 8, 0, 0, &cache, &r);
    });
    TIME("validate_cached new-en2", {
        snprintf(nonce_hex, sizeof(nonce_hex), "%08x", i_);
        snprintf(en2_hex, sizeof(en2_hex), "%016x", i_);
        sink += sp_share_validate_cached(&job, &share_target, en1, sizeof(en1),
                                         job.id, en2_hex, "65b00000",
                                         nonce_hex, NULL, 8, 0, 0, &cache, &r);
    });
    TIME("validate plain", {
        snprintf(nonce_hex, sizeof(nonce_hex), "%08x", i_);
        sink += sp_share_validate(&job, &share_target, en1, sizeof(en1), job.id,
                                  "0011223344556677", "65b00000", nonce_hex,
                                  NULL, 8, 0, 0, &r);
    });
    sp_job_manager_destroy(&jm);
    free(cfg);
    return sink == 42;
}
