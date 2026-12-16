#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dbq.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static struct sp_dbq_op share_op(uint64_t height)
{
    struct sp_dbq_op op;

    memset(&op, 0, sizeof(op));
    op.kind = SP_DBQ_SHARE;
    snprintf(op.pool_id, sizeof(op.pool_id), "xec_test");
    snprintf(op.coin, sizeof(op.coin), "XEC");
    snprintf(op.miner, sizeof(op.miner), "miner-%llu", (unsigned long long)height);
    op.height = height;
    return op;
}

static void test_fifo_and_drop(void)
{
    struct sp_dbq *q = NULL;
    struct sp_dbq_op ops[8];
    struct sp_dbq_op op;

    CHECK(sp_dbq_init(&q, 8, 4, 0) == 0);
    CHECK(sp_dbq_capacity(q) == 8);
    for (uint64_t i = 0; i < 8; i++) {
        op = share_op(i);
        CHECK(sp_dbq_push(q, &op) == 0);
    }
    CHECK(sp_dbq_depth(q) == 8);
    op = share_op(99);
    CHECK(sp_dbq_push(q, &op) == 1); /* full: dropped, never blocks */
    CHECK(sp_dbq_depth(q) == 8);
    CHECK(sp_dbq_dropped(q) == 1);

    CHECK(sp_dbq_pop_batch(q, ops, 4, 0) == 4);
    for (uint64_t i = 0; i < 4; i++) {
        CHECK(ops[i].height == i);
    }
    CHECK(sp_dbq_pop_batch(q, ops, 4, 0) == 4);
    for (uint64_t i = 0; i < 4; i++) {
        CHECK(ops[i].height == i + 4);
    }
    CHECK(sp_dbq_pop_batch(q, ops, 4, 0) == 0); /* empty: idle timeout 0 */
    CHECK(sp_dbq_depth(q) == 0);
    sp_dbq_destroy(q);
}

struct late_producer {
    struct sp_dbq *q;
};

static void *late_push(void *arg)
{
    struct late_producer *lp = arg;
    struct sp_dbq_op op = share_op(3);

    usleep(15000);
    (void)sp_dbq_push(lp->q, &op);
    return NULL;
}

static void test_batch_window(void)
{
    struct sp_dbq *q = NULL;
    struct sp_dbq_op ops[16];
    struct late_producer lp;
    pthread_t th;
    double t0;
    double elapsed;
    size_t n;

    CHECK(sp_dbq_init(&q, 64, 16, 50) == 0);
    for (uint64_t i = 0; i < 3; i++) {
        struct sp_dbq_op op = share_op(i);
        CHECK(sp_dbq_push(q, &op) == 0);
    }
    lp.q = q;
    CHECK(pthread_create(&th, NULL, late_push, &lp) == 0);
    t0 = now_ms();
    n = sp_dbq_pop_batch(q, ops, 16, 1000);
    elapsed = now_ms() - t0;
    pthread_join(th, NULL);
    /* The batch waits for its window, so the op pushed 15 ms later is in it. */
    CHECK(n == 4);
    CHECK(ops[3].height == 3);
    CHECK(elapsed >= 10.0);
    CHECK(elapsed < 500.0);
    sp_dbq_destroy(q);
}

static void test_full_batch_no_wait(void)
{
    struct sp_dbq *q = NULL;
    struct sp_dbq_op ops[8];
    double t0;
    double elapsed;

    CHECK(sp_dbq_init(&q, 64, 4, 250) == 0);
    for (uint64_t i = 0; i < 4; i++) {
        struct sp_dbq_op op = share_op(i);
        CHECK(sp_dbq_push(q, &op) == 0);
    }
    t0 = now_ms();
    CHECK(sp_dbq_pop_batch(q, ops, 4, 1000) == 4);
    elapsed = now_ms() - t0;
    /* A batch that is already full must not keep waiting for its window. */
    CHECK(elapsed < 100.0);
    sp_dbq_destroy(q);
}

static void test_stop_drain(void)
{
    struct sp_dbq *q = NULL;
    struct sp_dbq_op ops[4];
    struct sp_dbq_op op = share_op(42);
    size_t total = 0;
    size_t n;

    CHECK(sp_dbq_init(&q, 16, 4, 0) == 0);
    for (uint64_t i = 0; i < 10; i++) {
        op = share_op(i);
        CHECK(sp_dbq_push(q, &op) == 0);
    }
    sp_dbq_stop(q);
    CHECK(sp_dbq_stopped(q) == 1);
    /* Everything already queued is still returned after stop. */
    while ((n = sp_dbq_pop_batch(q, ops, 4, 0)) > 0) {
        total += n;
    }
    CHECK(total == 10);
    op = share_op(1);
    CHECK(sp_dbq_push(q, &op) == 1); /* stopped: refused */
    CHECK(sp_dbq_dropped(q) == 1);
    sp_dbq_destroy(q);
}

struct conc_producer {
    struct sp_dbq *q;
    uint64_t pushed;
    int done;
};

static void *conc_push(void *arg)
{
    struct conc_producer *p = arg;

    for (uint64_t i = 0; i < 2000; i++) {
        struct sp_dbq_op op = share_op(i);
        if (sp_dbq_push(p->q, &op) == 0) {
            p->pushed++;
        }
    }
    __atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_concurrent(void)
{
    struct sp_dbq *q = NULL;
    struct sp_dbq_op ops[32];
    struct conc_producer a;
    struct conc_producer b;
    pthread_t ta;
    pthread_t tb;
    uint64_t consumed = 0;

    CHECK(sp_dbq_init(&q, 32, 8, 1) == 0);
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.q = q;
    b.q = q;
    CHECK(pthread_create(&ta, NULL, conc_push, &a) == 0);
    CHECK(pthread_create(&tb, NULL, conc_push, &b) == 0);
    for (;;) {
        size_t n = sp_dbq_pop_batch(q, ops, 32, 5);
        consumed += n;
        if (n == 0 && __atomic_load_n(&a.done, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&b.done, __ATOMIC_ACQUIRE) && sp_dbq_depth(q) == 0) {
            break;
        }
    }
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    /* Every accepted operation is consumed exactly once; the rest are drops. */
    CHECK(consumed == a.pushed + b.pushed);
    CHECK(sp_dbq_dropped(q) == 4000 - (a.pushed + b.pushed));
    sp_dbq_destroy(q);
}

static void test_invalid_args(void)
{
    struct sp_dbq *q = NULL;
    struct sp_dbq_op op = share_op(0);
    struct sp_dbq_op out;

    CHECK(sp_dbq_init(&q, 0, 4, 0) == -1);
    CHECK(sp_dbq_init(&q, 8, 0, 0) == -1);
    CHECK(sp_dbq_init(&q, 8, 4, -1) == -1);
    CHECK(sp_dbq_init(NULL, 8, 4, 0) == -1);
    CHECK(sp_dbq_push(NULL, &op) == 1);
    CHECK(sp_dbq_pop_batch(NULL, &out, 1, 0) == 0);
    CHECK(sp_dbq_depth(NULL) == 0);
    CHECK(sp_dbq_capacity(NULL) == 0);
    CHECK(sp_dbq_dropped(NULL) == 0);
    CHECK(sp_dbq_stopped(NULL) == 1);
    sp_dbq_destroy(NULL);
    sp_dbq_stop(NULL);
    CHECK(sp_dbq_init(&q, 4, 8, 0) == 0);
    CHECK(sp_dbq_pop_batch(q, &out, 0, 0) == 0);
    CHECK(sp_dbq_push(q, NULL) == 1);
    sp_dbq_destroy(q);
}

/* Producers keep pushing while the consumer is stopped: every push must be
 * either consumed exactly once or counted as dropped, never lost. */
struct stop_producer {
    struct sp_dbq *q;
    uint64_t pushed;
};

static void *stop_push(void *arg)
{
    struct stop_producer *p = arg;

    for (uint64_t i = 0; i < 5000; i++) {
        struct sp_dbq_op op = share_op(i);
        if (sp_dbq_push(p->q, &op) == 0) {
            p->pushed++;
        }
    }
    return NULL;
}

static void test_stop_while_pushing(void)
{
    struct sp_dbq *q = NULL;
    struct sp_dbq_op ops[16];
    struct stop_producer a = {0};
    struct stop_producer b = {0};
    pthread_t ta;
    pthread_t tb;
    uint64_t consumed = 0;

    CHECK(sp_dbq_init(&q, 64, 8, 1) == 0);
    a.q = q;
    b.q = q;
    CHECK(pthread_create(&ta, NULL, stop_push, &a) == 0);
    CHECK(pthread_create(&tb, NULL, stop_push, &b) == 0);
    usleep(2000);
    sp_dbq_stop(q);
    for (;;) {
        size_t n = sp_dbq_pop_batch(q, ops, 16, 5);
        consumed += n;
        if (n == 0 && sp_dbq_depth(q) == 0) {
            break;
        }
    }
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    CHECK(consumed == a.pushed + b.pushed);
    CHECK(sp_dbq_dropped(q) == 10000 - consumed);
    sp_dbq_destroy(q);
}

int main(void)
{
    test_fifo_and_drop();
    test_batch_window();
    test_full_batch_no_wait();
    test_stop_drain();
    test_concurrent();
    test_invalid_args();
    test_stop_while_pushing();
    if (failures != 0) {
        fprintf(stderr, "dbq tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("dbq tests: all passed\n");
    return 0;
}
