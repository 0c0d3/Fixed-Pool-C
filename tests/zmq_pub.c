/* Minimal ZMQ hashblock publisher for tests (no pyzmq dependency).
 *
 *   ./build/zmq_pub tcp://127.0.0.1:28332 [interval_ms]
 *
 * Publishes [hashblock][32-byte hash][4-byte sequence] until SIGTERM/SIGINT.
 * Used by tests/tsan_stress.py to exercise the pool's ZMQ callback thread
 * under ThreadSanitizer. The payload hash is synthetic (sequence number).
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <zmq.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

int main(int argc, char **argv)
{
    const char *endpoint = argc > 1 ? argv[1] : "tcp://127.0.0.1:28332";
    int interval_ms = argc > 2 ? atoi(argv[2]) : 1000;
    void *ctx;
    void *pub;
    uint32_t seq = 0;
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);

    ctx = zmq_ctx_new();
    if (ctx == NULL) {
        fprintf(stderr, "zmq_pub: context failed\n");
        return 1;
    }
    pub = zmq_socket(ctx, ZMQ_PUB);
    if (pub == NULL) {
        fprintf(stderr, "zmq_pub: socket failed\n");
        zmq_ctx_term(ctx);
        return 1;
    }
    if (zmq_bind(pub, endpoint) != 0) {
        fprintf(stderr, "zmq_pub: cannot bind %s: %s\n", endpoint,
                zmq_strerror(errno));
        zmq_close(pub);
        zmq_ctx_term(ctx);
        return 1;
    }
    printf("zmq_pub: publishing on %s\n", endpoint);
    fflush(stdout);
    if (interval_ms <= 0) {
        /* Test-controlled mode: publish one hashblock per stdin line. */
        char line[128];

        while (!g_stop && fgets(line, sizeof(line), stdin) != NULL) {
            uint8_t body[32] = {0};

            memcpy(body, &seq, sizeof(seq));
            (void)zmq_send(pub, "hashblock", 9, ZMQ_SNDMORE);
            (void)zmq_send(pub, body, sizeof(body), ZMQ_SNDMORE);
            (void)zmq_send(pub, &seq, sizeof(seq), 0);
            seq++;
        }
    } else {
        while (!g_stop) {
            uint8_t body[32] = {0};

            memcpy(body, &seq, sizeof(seq));
            (void)zmq_send(pub, "hashblock", 9, ZMQ_SNDMORE);
            (void)zmq_send(pub, body, sizeof(body), ZMQ_SNDMORE);
            (void)zmq_send(pub, &seq, sizeof(seq), 0);
            seq++;
            usleep((useconds_t)interval_ms * 1000);
        }
    }
    zmq_close(pub);
    zmq_ctx_term(ctx);
    return 0;
}
