#ifndef SP_ZMQ_SUB_H
#define SP_ZMQ_SUB_H

#include <pthread.h>
#include <stddef.h>

#include "config.h"
#include "log.h"

/* One ZMQ "hashblock" subscription. The callback runs on the ZMQ thread:
 * it must be thread-safe and must not touch `sub` or its owner after
 * sp_zmq_stop has been called (sp_zmq_stop joins the thread first). */
struct sp_zmq_sub {
    pthread_t thread;
    _Atomic int stop;
    _Atomic unsigned long received; /* hashblock notifications delivered */
    _Atomic unsigned long reconnects; /* socket re-creations after an error */
    char endpoint[SP_MAX_HOST];
    void (*on_block)(void *);
    void *arg;
    struct sp_logger *log;
    int started;
    /* Current ZMQ context, published so sp_zmq_stop can wake a blocking
     * receive from the main thread (zmq_ctx_shutdown is thread-safe). */
    pthread_mutex_t ctx_lock;
    void *ctx;
};

/* Subscribe to ZMQ "hashblock" on endpoint and call on_block(arg) for each
 * new block. Returns 0 on success. The endpoint must be tcp:// or ipc://. */
int sp_zmq_start(struct sp_zmq_sub *sub, const char *endpoint, void (*on_block)(void *),
                 void *arg, struct sp_logger *log);

/* Stops and joins the subscription thread. The callback is guaranteed not to
 * be running when this returns, so the caller may then free arg. */
void sp_zmq_stop(struct sp_zmq_sub *sub);

#endif /* SP_ZMQ_SUB_H */
