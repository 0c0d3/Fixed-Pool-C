#include "zmq_sub.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <zmq.h>

static void *zmq_thread(void *arg)
{
    struct sp_zmq_sub *sub = arg;
    void *ctx = NULL;
    void *sock = NULL;

    ctx = zmq_ctx_new();
    if (ctx == NULL) {
        return NULL;
    }
    sock = zmq_socket(ctx, ZMQ_SUB);
    if (sock == NULL) {
        zmq_ctx_term(ctx);
        return NULL;
    }
    {
        int linger = 0;
        (void)zmq_setsockopt(sock, ZMQ_LINGER, &linger, sizeof(linger));
        (void)zmq_setsockopt(sock, ZMQ_RCVTIMEO, &(int){500}, sizeof(int));
    }
    if (zmq_connect(sock, sub->endpoint) != 0) {
        SP_LOGW(sub->log, "zmq: cannot connect to %s: %s", sub->endpoint,
                zmq_strerror(errno));
        zmq_close(sock);
        zmq_ctx_term(ctx);
        return NULL;
    }
    if (zmq_setsockopt(sock, ZMQ_SUBSCRIBE, "hashblock", 9) != 0) {
        SP_LOGW(sub->log, "zmq: subscribe failed: %s", zmq_strerror(errno));
    } else {
        SP_LOGI(sub->log, "zmq: subscribed to hashblock on %s", sub->endpoint);
    }

    while (!__atomic_load_n(&sub->stop, __ATOMIC_RELAXED)) {
        zmq_msg_t msg;
        int rc;

        zmq_msg_init(&msg);
        rc = zmq_msg_recv(&msg, sock, 0);
        if (rc < 0) {
            zmq_msg_close(&msg);
            if (errno == EAGAIN || errno == EINTR) {
                continue;
            }
            SP_LOGW(sub->log, "zmq: recv failed: %s", zmq_strerror(errno));
            break;
        }
        {
            size_t len = zmq_msg_size(&msg);
            const void *data = zmq_msg_data(&msg);
            int is_block = len >= 9 && memcmp(data, "hashblock", 9) == 0;
            zmq_msg_close(&msg);
            if (is_block && sub->on_block != NULL) {
                sub->on_block(sub->arg);
            }
        }
        /* drain remaining frames of a multipart message */
        {
            int more = 0;
            size_t more_size = sizeof(more);
            while (zmq_getsockopt(sock, ZMQ_RCVMORE, &more, &more_size) == 0 && more) {
                zmq_msg_t extra;
                zmq_msg_init(&extra);
                if (zmq_msg_recv(&extra, sock, 0) < 0) {
                    zmq_msg_close(&extra);
                    break;
                }
                zmq_msg_close(&extra);
            }
        }
    }
    zmq_close(sock);
    zmq_ctx_term(ctx);
    return NULL;
}

int sp_zmq_start(struct sp_zmq_sub *sub, const char *endpoint, void (*on_block)(void *),
                 void *arg, struct sp_logger *log)
{
    if (sub == NULL || endpoint == NULL || endpoint[0] == '\0') {
        return -1;
    }
    memset(sub, 0, sizeof(*sub));
    sub->on_block = on_block;
    sub->arg = arg;
    sub->log = log;
    snprintf(sub->endpoint, sizeof(sub->endpoint), "%s", endpoint);
    if (pthread_create(&sub->thread, NULL, zmq_thread, sub) != 0) {
        return -1;
    }
    sub->started = 1;
    return 0;
}

void sp_zmq_stop(struct sp_zmq_sub *sub)
{
    if (sub == NULL || !sub->started) {
        return;
    }
    __atomic_store_n(&sub->stop, 1, __ATOMIC_RELAXED);
    pthread_join(sub->thread, NULL);
    sub->started = 0;
}
