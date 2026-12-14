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

int main(void)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    struct sp_job_manager jm;
    struct sp_job job;
    struct sp_target share_target;
    struct sp_share_result r;
    char nonce_hex[9];
    uint8_t en1[4] = {0xde, 0xad, 0xbe, 0xef};
    double t0;
    double elapsed;
    volatile int accepted = 0;

    if (cfg == NULL) {
        return 2;
    }
    sp_config_test_defaults(cfg);
    if (sp_job_manager_init(&jm, &cfg->coins[0], NULL) != 0 ||
        sp_job_manager_load_static(&jm) != 0 ||
        sp_job_manager_snapshot(&jm, &job) != 0 ||
        sp_difficulty_to_target(cfg->coins[0].initial_difficulty, &share_target) != 0) {
        fprintf(stderr, "bench setup failed\n");
        free(cfg);
        return 2;
    }

    /* warmup */
    for (uint32_t i = 0; i < 1000; i++) {
        snprintf(nonce_hex, sizeof(nonce_hex), "%08x", i);
        (void)sp_share_validate(&job, &share_target, en1, sizeof(en1), job.id,
                                "0011223344556677", "65b00000", nonce_hex, NULL, 8,
                                0, 0, &r);
    }

    t0 = now_seconds();
    for (uint32_t i = 0; i < ITERS; i++) {
        snprintf(nonce_hex, sizeof(nonce_hex), "%08x", i);
        if (sp_share_validate(&job, &share_target, en1, sizeof(en1), job.id,
                              "0011223344556677", "65b00000", nonce_hex, NULL, 8, 0,
                              0, &r) == 0) {
            accepted++;
        }
    }
    elapsed = now_seconds() - t0;

    printf("bench share_validate: %d iters in %.6f s -> %.0f shares/s, %.1f ns/share"
           " (accepted=%d)\n",
           ITERS, elapsed, (double)ITERS / elapsed,
           elapsed * 1e9 / (double)ITERS, accepted);

    t0 = now_seconds();
    {
        uint8_t header[80];
        uint8_t hash[32];
        memset(header, 0x42, sizeof(header));
        for (uint32_t i = 0; i < ITERS; i++) {
            header[76] = (uint8_t)i;
            header[77] = (uint8_t)(i >> 8);
            (void)sp_hash_header(header, hash);
        }
    }
    elapsed = now_seconds() - t0;
    printf("bench sha256d(80B):  %d iters in %.6f s -> %.0f hashes/s, %.1f ns/hash\n",
           ITERS, elapsed, (double)ITERS / elapsed,
           elapsed * 1e9 / (double)ITERS);

    sp_job_manager_destroy(&jm);
    free(cfg);
    return 0;
}
