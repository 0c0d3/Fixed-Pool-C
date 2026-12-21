#include "timing.h"

#ifdef SP_TIMING
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static const char *const slot_names[SP_TM_SLOTS] = {
    "share.lock",   "share.job",      "share.target", "share.validate",
    "share.dup",    "share.ack",      "share.stats",  "share.db",
    "share.total",  "notify.build",   "notify.write", "broadcast.total",
    "resp.build",   "resp.write",
};

#define TM_CAP (1u << 20)

static uint32_t *samples[SP_TM_SLOTS];
static _Atomic size_t sample_count[SP_TM_SLOTS];

uint64_t sp_tm_now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void sp_tm_add(int slot, uint64_t ns)
{
    size_t i;

    if (slot < 0 || slot >= SP_TM_SLOTS) {
        return;
    }
    i = atomic_fetch_add_explicit(&sample_count[slot], 1, memory_order_relaxed);
    if (i < TM_CAP && samples[slot] != NULL) {
        samples[slot][i] = ns > 0xffffffffu ? 0xffffffffu : (uint32_t)ns;
    }
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;

    return x < y ? -1 : x > y;
}

static void sp_tm_dump(void)
{
    fprintf(stderr, "SP_TIMING slot count p50_ns p95_ns p99_ns max_ns\n");
    for (int i = 0; i < SP_TM_SLOTS; i++) {
        size_t n = atomic_load_explicit(&sample_count[i], memory_order_relaxed);

        if (n == 0 || samples[i] == NULL) {
            continue;
        }
        if (n > TM_CAP) {
            n = TM_CAP;
        }
        qsort(samples[i], n, sizeof(uint32_t), cmp_u32);
        fprintf(stderr, "SP_TIMING %-14s %zu %u %u %u %u\n", slot_names[i], n,
                samples[i][(size_t)((double)n * 0.50)],
                samples[i][(size_t)((double)n * 0.95)],
                samples[i][(size_t)((double)n * 0.99)],
                samples[i][n - 1]);
        free(samples[i]);
        samples[i] = NULL;
    }
}

void sp_tm_init(void)
{
    /* Allocate up front, before the worker threads start: lazy allocation
     * from several threads would race (and leak the loser's buffer). */
    for (int i = 0; i < SP_TM_SLOTS; i++) {
        samples[i] = calloc(TM_CAP, sizeof(uint32_t));
    }
    atexit(sp_tm_dump);
}
#else
/* Keep the translation unit non-empty in the default build. */
typedef int sp_tm_unused;
#endif
