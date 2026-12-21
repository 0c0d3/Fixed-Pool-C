#include "zmq_sub.h"

#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <zmq.h>

#include "crypto.h"

/* Receive timeout: bounds how long the receive loop takes to notice a stop
 * or reconnect request. The stop path also calls zmq_ctx_shutdown, so this is
 * only a fallback; a callback already running (RPC) can still delay the join. */
#define SP_ZMQ_RCVTIMEO_MS 200
#define SP_ZMQ_RETRY_MIN_MS 250
#define SP_ZMQ_RETRY_MAX_MS 5000

static int supported_endpoint(const char *endpoint)
{
    return endpoint != NULL &&
           (strncmp(endpoint, "tcp://", 6) == 0 ||
            strncmp(endpoint, "ipc://", 6) == 0);
}

/* Sleep in short slices so a stop request is honoured quickly. */
static void sleep_ms(struct sp_zmq_sub *sub, int ms)
{
    while (ms > 0 && !atomic_load_explicit(&sub->stop, memory_order_relaxed)) {
        struct timespec ts;
        int slice = ms > 50 ? 50 : ms;

        ts.tv_sec = 0;
        ts.tv_nsec = (long)slice * 1000000L;
        nanosleep(&ts, NULL);
        ms -= slice;
    }
}

static void publish_ctx(struct sp_zmq_sub *sub, void *ctx)
{
    pthread_mutex_lock(&sub->ctx_lock);
    sub->ctx = ctx;
    pthread_mutex_unlock(&sub->ctx_lock);
}

static void unpublish_ctx(struct sp_zmq_sub *sub, void *ctx)
{
    pthread_mutex_lock(&sub->ctx_lock);
    if (sub->ctx == ctx) {
        sub->ctx = NULL;
    }
    pthread_mutex_unlock(&sub->ctx_lock);
}

/* Read one complete multipart message. A DGB/Bitcoin hashblock message is
 * [topic "hashblock"][32-byte block hash][4-byte little-endian sequence].
 * Every frame is drained even for foreign or malformed topics: leaving a
 * frame behind would desynchronise the next receive.
 *
 * Returns 0 when a message was drained, 1 on receive timeout, -1 on a
 * transport error (the caller reconnects). */
static int recv_message(struct sp_zmq_sub *sub, void *sock)
{
    zmq_msg_t frame;
    int index = 0;
    int is_block = 0;
    int have_body = 0;
    uint8_t body[32];
    uint32_t seq = 0;

    for (;;) {
        size_t more_size = sizeof(int);
        int more = 0;
        int rc;

        zmq_msg_init(&frame);
        rc = zmq_msg_recv(&frame, sock, 0);
        if (rc < 0) {
            int e = errno;

            zmq_msg_close(&frame);
            if (index == 0 && (e == EAGAIN || e == EINTR)) {
                return 1;
            }
            /* ETERM means the context was shut down (stop path); any other
             * error means the socket is unusable. Both reconnect/exit. */
            return -1;
        }
        {
            size_t len = zmq_msg_size(&frame);
            const void *data = zmq_msg_data(&frame);

            if (index == 0) {
                is_block = len == 9 && memcmp(data, "hashblock", 9) == 0;
            } else if (index == 1 && len == 32) {
                memcpy(body, data, sizeof(body));
                have_body = 1;
            } else if (index == 2 && len == 4) {
                memcpy(&seq, data, sizeof(seq)); /* little-endian on the wire */
            }
        }
        zmq_msg_close(&frame);
        index++;
        if (zmq_getsockopt(sock, ZMQ_RCVMORE, &more, &more_size) != 0 || !more) {
            break;
        }
    }
    if (is_block && have_body) {
        uint8_t display[32];
        char hex[65];

        /* The payload is the hash in internal (little-endian) order; reverse
         * it so the log matches getblockhash / the dashboard. */
        for (size_t i = 0; i < sizeof(display); i++) {
            display[i] = body[sizeof(body) - 1 - i];
        }
        sp_hex_encode(display, sizeof(display), hex);
        atomic_fetch_add_explicit(&sub->received, 1, memory_order_relaxed);
        SP_LOGD(sub->log, "zmq: hashblock hash=%s seq=%u", hex, (unsigned)seq);
        if (sub->on_block != NULL) {
            sub->on_block(sub->arg);
        }
    } else if (is_block) {
        SP_LOGW(sub->log, "zmq: malformed hashblock message (missing 32-byte payload)");
    }
    return 0;
}

static void *zmq_thread(void *arg)
{
    struct sp_zmq_sub *sub = arg;
    int backoff_ms = SP_ZMQ_RETRY_MIN_MS;
    int warned = 0;

    while (!atomic_load_explicit(&sub->stop, memory_order_relaxed)) {
        void *ctx = zmq_ctx_new();
        void *sock;
        int ready = 0;

        if (ctx == NULL) {
            SP_LOGW(sub->log, "zmq: cannot create context: %s", zmq_strerror(errno));
            sleep_ms(sub, backoff_ms);
            backoff_ms = backoff_ms * 2 > SP_ZMQ_RETRY_MAX_MS
                             ? SP_ZMQ_RETRY_MAX_MS
                             : backoff_ms * 2;
            continue;
        }
        sock = zmq_socket(ctx, ZMQ_SUB);
        if (sock == NULL) {
            SP_LOGW(sub->log, "zmq: cannot create SUB socket: %s", zmq_strerror(errno));
            zmq_ctx_term(ctx);
            sleep_ms(sub, backoff_ms);
            backoff_ms = backoff_ms * 2 > SP_ZMQ_RETRY_MAX_MS
                             ? SP_ZMQ_RETRY_MAX_MS
                             : backoff_ms * 2;
            continue;
        }
        {
            int linger = 0;
            int timeout = SP_ZMQ_RCVTIMEO_MS;

            (void)zmq_setsockopt(sock, ZMQ_LINGER, &linger, sizeof(linger));
            (void)zmq_setsockopt(sock, ZMQ_RCVTIMEO, &timeout, sizeof(timeout));
        }
        publish_ctx(sub, ctx);
        if (zmq_connect(sock, sub->endpoint) != 0) {
            if (atomic_load_explicit(&sub->stop, memory_order_relaxed)) {
                /* Shutdown raced the connect: no "retrying" noise. */
            } else if (!warned) {
                SP_LOGW(sub->log, "zmq: cannot connect to %s: %s (retrying)",
                        sub->endpoint, zmq_strerror(errno));
                warned = 1;
            } else {
                SP_LOGD(sub->log, "zmq: connect to %s still failing: %s",
                        sub->endpoint, zmq_strerror(errno));
            }
        } else if (zmq_setsockopt(sock, ZMQ_SUBSCRIBE, "hashblock", 9) != 0) {
            if (!atomic_load_explicit(&sub->stop, memory_order_relaxed)) {
                SP_LOGW(sub->log, "zmq: subscribe failed on %s: %s (retrying)",
                        sub->endpoint, zmq_strerror(errno));
            }
        } else {
            SP_LOGI(sub->log, "zmq: subscribed to hashblock on %s", sub->endpoint);
            warned = 0;
            backoff_ms = SP_ZMQ_RETRY_MIN_MS;
            ready = 1;
        }
        while (ready && !atomic_load_explicit(&sub->stop, memory_order_relaxed)) {
            int rc = recv_message(sub, sock);

            if (rc < 0) {
                if (!atomic_load_explicit(&sub->stop, memory_order_relaxed)) {
                    SP_LOGW(sub->log, "zmq: receive failed on %s: %s; reconnecting",
                            sub->endpoint, zmq_strerror(errno));
                }
                break;
            }
        }
        unpublish_ctx(sub, ctx);
        zmq_close(sock);
        zmq_ctx_term(ctx);
        if (atomic_load_explicit(&sub->stop, memory_order_relaxed)) {
            break;
        }
        if (ready) {
            atomic_fetch_add_explicit(&sub->reconnects, 1, memory_order_relaxed);
        }
        sleep_ms(sub, backoff_ms);
        backoff_ms = backoff_ms * 2 > SP_ZMQ_RETRY_MAX_MS
                         ? SP_ZMQ_RETRY_MAX_MS
                         : backoff_ms * 2;
    }
    return NULL;
}

int sp_zmq_start(struct sp_zmq_sub *sub, const char *endpoint, void (*on_block)(void *),
                 void *arg, struct sp_logger *log)
{
    if (sub == NULL || endpoint == NULL || endpoint[0] == '\0') {
        return -1;
    }
    if (!supported_endpoint(endpoint)) {
        if (log != NULL) {
            SP_LOGW(log, "zmq: unsupported endpoint '%s' (use tcp:// or ipc://)",
                    endpoint);
        }
        return -1;
    }
    memset(sub, 0, sizeof(*sub));
    atomic_init(&sub->stop, 0);
    atomic_init(&sub->received, 0);
    atomic_init(&sub->reconnects, 0);
    sub->on_block = on_block;
    sub->arg = arg;
    sub->log = log;
    snprintf(sub->endpoint, sizeof(sub->endpoint), "%s", endpoint);
    if (pthread_mutex_init(&sub->ctx_lock, NULL) != 0) {
        return -1;
    }
    if (pthread_create(&sub->thread, NULL, zmq_thread, sub) != 0) {
        pthread_mutex_destroy(&sub->ctx_lock);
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
    atomic_store_explicit(&sub->stop, 1, memory_order_relaxed);
    /* Wake zmq_msg_recv immediately instead of waiting for the 200 ms
     * timeout. zmq_ctx_shutdown is the documented cross-thread way to do
     * this; the subscription thread owns zmq_ctx_term afterwards. The join
     * below still waits for a callback already inside sp_pool_refresh_job(),
     * so shutdown can take up to the RPC timeout, not just 200 ms. */
    pthread_mutex_lock(&sub->ctx_lock);
    if (sub->ctx != NULL) {
        zmq_ctx_shutdown(sub->ctx);
    }
    pthread_mutex_unlock(&sub->ctx_lock);
    pthread_join(sub->thread, NULL);
    SP_LOGD(sub->log, "zmq: stopped %s received=%lu reconnects=%lu",
            sub->endpoint,
            (unsigned long)atomic_load_explicit(&sub->received, memory_order_relaxed),
            (unsigned long)atomic_load_explicit(&sub->reconnects,
                                                memory_order_relaxed));
    sub->started = 0;
    pthread_mutex_destroy(&sub->ctx_lock);
}
