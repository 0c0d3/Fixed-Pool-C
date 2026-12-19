/* Regression test: an SV2 session that goes idle after SetupConnection must
 * be closed by the server after the coin's connection timeout.
 *
 * Before the fix sp_sv2_session_run() had no deadline at all: it only polled
 * the socket, so SO_RCVTIMEO could never fire and the session (thread + fd)
 * stayed alive forever. The Go V2 server sets a pre-setup deadline and a
 * ReadTimeout for exactly this reason (internal/stratum/v2/server.go).
 */
#include "stratum.h"
#include "sv2.h"
#include "sv2_noise.h"

#include <poll.h>
#include <pthread.h>
#include <sodium.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

struct srv_arg {
    int fd;
    int wake_fd;
    struct sp_pool *pool;
    int rc;
};

static void *server_thread(void *p)
{
    struct srv_arg *a = p;

    a->rc = sp_sv2_session_run(a->fd, a->pool, a->wake_fd);
    close(a->fd);
    return NULL;
}

int main(void)
{
    struct sp_pool pool;
    struct sp_coin coin;
    struct sp_logger log;
    struct sp_sv2_keys keys;
    struct sp_sv2_noise noise;
    struct srv_arg arg;
    pthread_t th;
    char err[256];
    char keydir[160];
    int sv[2];
    uint8_t buf[512];
    size_t len = 0;
    int failures = 0;
    int closed = 0;

    memset(&pool, 0, sizeof(pool));
    memset(&coin, 0, sizeof(coin));
    memset(&noise, 0, sizeof(noise));
    if (sp_logger_init(&log, SP_LOG_ERROR, 0) != 0) {
        fprintf(stderr, "FAIL: logger init\n");
        return 1;
    }
    snprintf(keydir, sizeof(keydir), "/tmp/opencode/sv2-timeout-keys-%d",
             (int)getpid());
    if (sp_sv2_keys_load(keydir, &keys, &log, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL: key load: %s\n", err);
        sp_logger_destroy(&log);
        return 1;
    }
    snprintf(coin.symbol, sizeof(coin.symbol), "TST");
    coin.conn_timeout_s = 2;
    pool.coin = &coin;
    pool.log = &log;
    pool.sv2_keys = keys;
    pool.sv2_keys_ok = 1;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        fprintf(stderr, "FAIL: socketpair\n");
        sp_logger_destroy(&log);
        return 1;
    }
    arg.fd = sv[0];
    arg.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    arg.pool = &pool;
    arg.rc = -1;
    if (arg.wake_fd < 0 || pthread_create(&th, NULL, server_thread, &arg) != 0) {
        fprintf(stderr, "FAIL: pthread_create\n");
        close(sv[0]);
        close(sv[1]);
        if (arg.wake_fd >= 0) {
            close(arg.wake_fd);
        }
        sp_logger_destroy(&log);
        return 1;
    }

    if (sp_sv2_noise_client(sv[1], NULL, &noise, NULL, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL: client handshake: %s\n", err);
        failures++;
    } else {
        struct sp_sv2_setup_connection sc;

        memset(&sc, 0, sizeof(sc));
        sc.protocol = SP_SV2_PROTOCOL_MINING;
        sc.min_version = SP_SV2_PROTOCOL_VERSION;
        sc.max_version = SP_SV2_PROTOCOL_VERSION;
        snprintf(sc.endpoint, sizeof(sc.endpoint), "127.0.0.1");
        snprintf(sc.vendor, sizeof(sc.vendor), "t");
        snprintf(sc.hardware, sizeof(sc.hardware), "cpu");
        snprintf(sc.firmware, sizeof(sc.firmware), "1");
        snprintf(sc.device, sizeof(sc.device), "dev");
        if (sp_sv2_encode_setup_connection(buf, sizeof(buf), &len, &sc) != 0 ||
            sp_sv2_noise_write_frame(&noise, buf, len) != 0 ||
            sp_sv2_noise_read_frame(&noise, buf, sizeof(buf), &len, err,
                                    sizeof(err)) != 0) {
            fprintf(stderr, "FAIL: setup exchange: %s\n", err);
            failures++;
        } else {
            /* Setup done: now stay silent. The server must close us. */
            struct pollfd pfd = {.fd = sv[1], .events = POLLIN};
            int pr = poll(&pfd, 1, 8000);

            if (pr > 0 &&
                sp_sv2_noise_read_frame(&noise, buf, sizeof(buf), &len, err,
                                        sizeof(err)) != 0) {
                closed = 1;
            }
            if (!closed) {
                fprintf(stderr,
                        "FAIL: idle SV2 session still open after 8s "
                        "(conn_timeout_s=2)\n");
                failures++;
            }
        }
    }

    if (!closed) {
        pool.shutdown = 1;
        shutdown(sv[1], SHUT_RDWR);
    }
    close(sv[1]);
    pthread_join(th, NULL);
    close(arg.wake_fd);
    sodium_memzero(&keys, sizeof(keys));
    sp_logger_destroy(&log);
    if (failures == 0) {
        printf("OK sv2 idle timeout\n");
    }
    return failures == 0 ? 0 : 1;
}
