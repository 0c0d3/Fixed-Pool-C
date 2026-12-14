#ifndef SP_ZMQ_SUB_H
#define SP_ZMQ_SUB_H

#include <pthread.h>
#include <stddef.h>

#include "config.h"
#include "log.h"

struct sp_zmq_sub {
    pthread_t thread;
    int stop;
    char endpoint[SP_MAX_HOST];
    void (*on_block)(void *);
    void *arg;
    struct sp_logger *log;
    int started;
};

/* Subscribe to ZMQ "hashblock" on endpoint and call on_block(arg) for each
 * new block. Returns 0 on success. */
int sp_zmq_start(struct sp_zmq_sub *sub, const char *endpoint, void (*on_block)(void *),
                 void *arg, struct sp_logger *log);
void sp_zmq_stop(struct sp_zmq_sub *sub);

#endif /* SP_ZMQ_SUB_H */
