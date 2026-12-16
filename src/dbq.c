#include "dbq.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct sp_dbq {
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
    struct sp_dbq_op *ring;
    size_t cap;
    size_t head;
    size_t tail;
    size_t count;
    size_t batch_max;
    int batch_ms;
    int stopped;
    uint64_t dropped;
};

static void deadline_after(struct timespec *ts, int ms)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static int deadline_passed(const struct timespec *ts)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec > ts->tv_sec ||
           (now.tv_sec == ts->tv_sec && now.tv_nsec >= ts->tv_nsec);
}

int sp_dbq_init(struct sp_dbq **out, size_t capacity, size_t batch_max,
                int batch_ms)
{
    struct sp_dbq *q;
    pthread_condattr_t attr;

    if (out == NULL || capacity == 0 || batch_max == 0 || batch_ms < 0) {
        return -1;
    }
    *out = NULL;
    q = calloc(1, sizeof(*q));
    if (q == NULL) {
        return -1;
    }
    q->ring = calloc(capacity, sizeof(*q->ring));
    if (q->ring == NULL) {
        free(q);
        return -1;
    }
    q->cap = capacity;
    q->batch_max = batch_max;
    q->batch_ms = batch_ms;
    if (pthread_mutex_init(&q->lock, NULL) != 0) {
        free(q->ring);
        free(q);
        return -1;
    }
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (pthread_cond_init(&q->not_empty, &attr) != 0) {
        pthread_condattr_destroy(&attr);
        pthread_mutex_destroy(&q->lock);
        free(q->ring);
        free(q);
        return -1;
    }
    if (pthread_cond_init(&q->not_full, &attr) != 0) {
        pthread_cond_destroy(&q->not_empty);
        pthread_condattr_destroy(&attr);
        pthread_mutex_destroy(&q->lock);
        free(q->ring);
        free(q);
        return -1;
    }
    pthread_condattr_destroy(&attr);
    *out = q;
    return 0;
}

void sp_dbq_destroy(struct sp_dbq *q)
{
    if (q == NULL) {
        return;
    }
    pthread_cond_destroy(&q->not_empty);
    pthread_cond_destroy(&q->not_full);
    pthread_mutex_destroy(&q->lock);
    free(q->ring);
    free(q);
}

int sp_dbq_push(struct sp_dbq *q, const struct sp_dbq_op *op)
{
    int dropped = 0;

    if (q == NULL || op == NULL) {
        return 1;
    }
    pthread_mutex_lock(&q->lock);
    if (q->stopped || q->count == q->cap) {
        q->dropped++;
        dropped = 1;
    } else {
        q->ring[q->tail] = *op;
        q->tail = (q->tail + 1) % q->cap;
        q->count++;
        pthread_cond_signal(&q->not_empty);
    }
    pthread_mutex_unlock(&q->lock);
    return dropped;
}

size_t sp_dbq_pop_batch(struct sp_dbq *q, struct sp_dbq_op *out, size_t max,
                        int idle_timeout_ms)
{
    struct timespec deadline;
    struct timespec batch_deadline;
    size_t n = 0;

    if (q == NULL || out == NULL || max == 0) {
        return 0;
    }
    pthread_mutex_lock(&q->lock);
    if (max > q->batch_max) {
        max = q->batch_max;
    }
    deadline_after(&deadline, idle_timeout_ms);
    while (q->count == 0 && !q->stopped && !deadline_passed(&deadline)) {
        pthread_cond_timedwait(&q->not_empty, &q->lock, &deadline);
    }
    if (q->count == 0) {
        pthread_mutex_unlock(&q->lock);
        return 0;
    }
    deadline_after(&batch_deadline, q->batch_ms);
    for (;;) {
        while (n < max && q->count == 0 && !q->stopped &&
               !deadline_passed(&batch_deadline)) {
            pthread_cond_timedwait(&q->not_empty, &q->lock, &batch_deadline);
        }
        if (q->count == 0 || n >= max) {
            break;
        }
        out[n++] = q->ring[q->head];
        q->head = (q->head + 1) % q->cap;
        q->count--;
        pthread_cond_signal(&q->not_full);
    }
    pthread_mutex_unlock(&q->lock);
    return n;
}

void sp_dbq_stop(struct sp_dbq *q)
{
    if (q == NULL) {
        return;
    }
    pthread_mutex_lock(&q->lock);
    q->stopped = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}

int sp_dbq_stopped(struct sp_dbq *q)
{
    int stopped;

    if (q == NULL) {
        return 1;
    }
    pthread_mutex_lock(&q->lock);
    stopped = q->stopped;
    pthread_mutex_unlock(&q->lock);
    return stopped;
}

size_t sp_dbq_depth(struct sp_dbq *q)
{
    size_t depth;

    if (q == NULL) {
        return 0;
    }
    pthread_mutex_lock(&q->lock);
    depth = q->count;
    pthread_mutex_unlock(&q->lock);
    return depth;
}

size_t sp_dbq_capacity(struct sp_dbq *q)
{
    size_t cap;

    if (q == NULL) {
        return 0;
    }
    pthread_mutex_lock(&q->lock);
    cap = q->cap;
    pthread_mutex_unlock(&q->lock);
    return cap;
}

uint64_t sp_dbq_dropped(struct sp_dbq *q)
{
    uint64_t dropped;

    if (q == NULL) {
        return 0;
    }
    pthread_mutex_lock(&q->lock);
    dropped = q->dropped;
    pthread_mutex_unlock(&q->lock);
    return dropped;
}
