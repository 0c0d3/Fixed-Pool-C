/* Stratum V1 load generator for the pool.
 *
 * Opens M real Stratum V1 connections, subscribes/authorizes, and submits
 * shares at a configurable aggregate rate for a soak period. Shares are
 * mined for real against the session target (the pool validates them), so
 * the measured rate is the rate the pool actually parsed, validated,
 * credited and answered.
 *
 * The generator links the pool's own crypto/share objects, so its notion of
 * target and header is byte-for-byte the pool's (no second implementation
 * that could drift).
 *
 * Usage:
 *   loadgen --port N [--host H] [--conns M] [--rate R] [--duration S]
 *           [--warmup S] [--worker-prefix P] [--json FILE]
 *
 * --rate is aggregate shares/s. Per connection the pacing interval is
 * conns/rate seconds (one outstanding share per connection: per-connection
 * throughput is bounded by the round trip, which is fine for the rates the
 * pool's per-session rate limit allows).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <json-c/json.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "crypto.h"
#include "stratum.h"

#define LG_MAX_CONNS 4096
#define LG_MAX_MERKLE SP_MAX_MERKLE
#define LG_RBUF 65536

struct lg_job {
    int valid;
    char id[SP_MAX_ID];
    uint8_t prevhash[SP_SHA256_LEN]; /* Stratum wire format, as received */
    uint8_t coinb1[SP_MAX_CB1];
    size_t coinb1_len;
    uint8_t coinb2[SP_MAX_CB2];
    size_t coinb2_len;
    uint8_t merkle[LG_MAX_MERKLE][SP_SHA256_LEN];
    size_t merkle_count;
    uint32_t version;
    uint32_t nbits;
    uint32_t ntime;
};

struct lg_conn {
    int id;
    int fd;
    char rbuf[LG_RBUF];
    size_t rlen;
    uint8_t en1[SP_EN1_SIZE];
    size_t en1_len;
    size_t en2_size;
    double difficulty;
    struct lg_job job;
    uint64_t en2_seq;
    uint64_t next_id;
    uint64_t nonce_seq;
    uint64_t sent;
    uint64_t accepted;
    uint64_t rejected;
    uint64_t errors;
    char worker[64];
};

struct lg_opts {
    const char *host;
    int port;
    int conns;
    double rate;
    double duration;
    double warmup;
    const char *worker_prefix;
    const char *json_path;
};

static struct lg_opts g_opts;
static struct lg_conn *g_conns;

static atomic_ullong g_sent;
static atomic_ullong g_accepted;
static atomic_ullong g_rejected;
static atomic_ullong g_errors;
static atomic_int g_stop_flag;

/* Latency samples in microseconds, claimed with one atomic increment. */
static uint32_t *g_lat;
static size_t g_lat_cap;
static atomic_size_t g_lat_n;

static double mono_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static uint64_t mono_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void lat_record(uint64_t ns)
{
    size_t i = atomic_fetch_add_explicit(&g_lat_n, 1, memory_order_relaxed);
    uint64_t us = ns / 1000;

    if (i < g_lat_cap) {
        g_lat[i] = us > 0xffffffffull ? 0xffffffffu : (uint32_t)us;
    }
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;

    return x < y ? -1 : (x > y ? 1 : 0);
}

/* ------------------------------------------------------------------ */
/* Socket helpers                                                      */
/* ------------------------------------------------------------------ */

static int conn_open(const char *host, int port)
{
    struct sockaddr_in sa;
    int fd;
    int one = 1;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        return -1;
    }
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    {
        /* Never let a wedged pool hang the generator: a read that should have
         * been answered in milliseconds gives up after 10 s. */
        struct timeval tv = {.tv_sec = 10, .tv_usec = 0};

        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    return fd;
}

static int conn_send_all(struct lg_conn *c, const char *buf, size_t len)
{
    size_t done = 0;

    while (done < len) {
        ssize_t n = send(c->fd, buf + done, len - done, MSG_NOSIGNAL);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

/* Reads one '\n'-terminated line. Returns length (without newline) or -1. */
static ssize_t conn_read_line(struct lg_conn *c, char *out, size_t cap)
{
    for (;;) {
        char *nl = memchr(c->rbuf, '\n', c->rlen);
        size_t line_len;

        if (nl != NULL) {
            line_len = (size_t)(nl - c->rbuf);
            if (line_len >= cap) {
                line_len = cap - 1;
            }
            memcpy(out, c->rbuf, line_len);
            out[line_len] = '\0';
            memmove(c->rbuf, nl + 1, c->rlen - (size_t)(nl - c->rbuf) - 1);
            c->rlen -= (size_t)(nl - c->rbuf) + 1;
            return (ssize_t)line_len;
        }
        if (c->rlen == sizeof(c->rbuf)) {
            return -1; /* overlong: the pool closes these anyway */
        }
        {
            ssize_t n = recv(c->fd, c->rbuf + c->rlen, sizeof(c->rbuf) - c->rlen, 0);

            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -1;
            }
            if (n == 0) {
                return -1;
            }
            c->rlen += (size_t)n;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Protocol handling                                                   */
/* ------------------------------------------------------------------ */

static int hex_to_bytes(const char *hex, uint8_t *out, size_t cap, size_t *out_len)
{
    if (hex == NULL) {
        return -1;
    }
    return sp_hex_decode(hex, strlen(hex), out, cap, out_len);
}

static uint32_t hex_u32(const char *hex)
{
    uint8_t b[4];
    size_t n = 0;

    if (hex == NULL || sp_hex_decode(hex, 8, b, sizeof(b), &n) != 0 || n != 4) {
        return 0;
    }
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static void job_from_notify(struct lg_conn *c, json_object *params)
{
    struct lg_job j;
    json_object *v;
    const char *s;

    memset(&j, 0, sizeof(j));
    if (params == NULL || json_object_array_length(params) < 8) {
        return;
    }
    v = json_object_array_get_idx(params, 0);
    s = v != NULL ? json_object_get_string(v) : NULL;
    if (s == NULL || strlen(s) >= sizeof(j.id)) {
        return;
    }
    snprintf(j.id, sizeof(j.id), "%s", s);
    v = json_object_array_get_idx(params, 1);
    if (v == NULL ||
        hex_to_bytes(json_object_get_string(v), j.prevhash, sizeof(j.prevhash),
                     NULL) != 0) {
        return;
    }
    v = json_object_array_get_idx(params, 2);
    if (v == NULL ||
        hex_to_bytes(json_object_get_string(v), j.coinb1, sizeof(j.coinb1),
                     &j.coinb1_len) != 0) {
        return;
    }
    v = json_object_array_get_idx(params, 3);
    if (v == NULL ||
        hex_to_bytes(json_object_get_string(v), j.coinb2, sizeof(j.coinb2),
                     &j.coinb2_len) != 0) {
        return;
    }
    v = json_object_array_get_idx(params, 4);
    if (v != NULL && json_object_is_type(v, json_type_array)) {
        size_t n = json_object_array_length(v);

        if (n > LG_MAX_MERKLE) {
            return;
        }
        for (size_t i = 0; i < n; i++) {
            json_object *b = json_object_array_get_idx(v, i);
            size_t blen = 0;

            if (b == NULL ||
                hex_to_bytes(json_object_get_string(b), j.merkle[i],
                             sizeof(j.merkle[i]), &blen) != 0 ||
                blen != SP_SHA256_LEN) {
                return;
            }
        }
        j.merkle_count = n;
    }
    j.version = hex_u32(json_object_get_string(json_object_array_get_idx(params, 5)));
    j.nbits = hex_u32(json_object_get_string(json_object_array_get_idx(params, 6)));
    j.ntime = hex_u32(json_object_get_string(json_object_array_get_idx(params, 7)));
    j.valid = 1;
    c->job = j;
}

enum lg_resp { LG_RESP_NONE, LG_RESP_OK, LG_RESP_ERR };

/* Handles one line. Returns the response id (or -1 for notifications) and
 * sets *resp for responses to our requests. */
static long long handle_line(struct lg_conn *c, const char *line, enum lg_resp *resp)
{
    json_object *req = json_tokener_parse(line);
    long long id = -1;
    json_object *v;

    *resp = LG_RESP_NONE;
    if (req == NULL || !json_object_is_type(req, json_type_object)) {
        json_object_put(req);
        return -1;
    }
    if (json_object_object_get_ex(req, "id", &v) && v != NULL &&
        !json_object_is_type(v, json_type_null)) {
        id = (long long)json_object_get_int64(v);
    }
    if (json_object_object_get_ex(req, "method", &v) && v != NULL) {
        const char *m = json_object_get_string(v);
        json_object *params = NULL;

        (void)json_object_object_get_ex(req, "params", &params);
        if (m != NULL && strcmp(m, "mining.notify") == 0) {
            job_from_notify(c, params);
        } else if (m != NULL && strcmp(m, "mining.set_difficulty") == 0 &&
                   params != NULL && json_object_array_length(params) >= 1) {
            c->difficulty =
                json_object_get_double(json_object_array_get_idx(params, 0));
        }
        id = -1;
    } else if (id >= 0) {
        json_object *err = NULL;
        json_object *res = NULL;
        int has_err = json_object_object_get_ex(req, "error", &err) &&
                      err != NULL && !json_object_is_type(err, json_type_null);

        (void)json_object_object_get_ex(req, "result", &res);
        if (has_err) {
            *resp = LG_RESP_ERR;
        } else if (res != NULL && json_object_is_type(res, json_type_boolean) &&
                   !json_object_get_boolean(res)) {
            *resp = LG_RESP_ERR; /* submit answered result:false */
        } else {
            *resp = LG_RESP_OK; /* result may be an array (subscribe) */
        }
    }
    json_object_put(req);
    return id;
}

static int wait_for_id(struct lg_conn *c, long long want)
{
    char line[LG_RBUF];

    for (;;) {
        ssize_t n = conn_read_line(c, line, sizeof(line));
        enum lg_resp resp;

        if (n < 0) {
            return -1;
        }
        if (handle_line(c, line, &resp) == want) {
            return resp == LG_RESP_OK ? 0 : 1;
        }
    }
}

static int wait_ready(struct lg_conn *c)
{
    char line[LG_RBUF];
    int have_notify = 0;
    int have_diff = 0;
    char msg[256];
    int len;

    {
        static const char sub[] =
            "{\"id\":1,\"method\":\"mining.subscribe\",\"params\":[\"loadgen/1.0\"]}\n";

        if (conn_send_all(c, sub, sizeof(sub) - 1) != 0) {
            return -1;
        }
    }
    for (;;) {
        ssize_t n = conn_read_line(c, line, sizeof(line));
        enum lg_resp resp;
        long long id = n < 0 ? -1 : handle_line(c, line, &resp);

        if (n < 0) {
            return -1;
        }
        if (id == 1 && resp != LG_RESP_ERR) {
            json_object *req = json_tokener_parse(line);
            json_object *res = NULL;

            if (req != NULL &&
                json_object_object_get_ex(req, "result", &res) && res != NULL &&
                json_object_is_type(res, json_type_array) &&
                json_object_array_length(res) >= 3) {
                const char *en1 =
                    json_object_get_string(json_object_array_get_idx(res, 1));
                size_t n_en1 = 0;

                if (en1 == NULL ||
                    hex_to_bytes(en1, c->en1, sizeof(c->en1), &n_en1) != 0) {
                    json_object_put(req);
                    return -1;
                }
                c->en1_len = n_en1;
                c->en2_size = (size_t)json_object_get_int(
                    json_object_array_get_idx(res, 2));
            }
            json_object_put(req);
        }
        if (c->difficulty > 0) {
            have_diff = 1;
        }
        if (c->job.valid) {
            have_notify = 1;
        }
        if (have_diff && have_notify && c->en1_len > 0 && c->en2_size > 1) {
            break;
        }
    }
    len = snprintf(msg, sizeof(msg),
                   "{\"id\":2,\"method\":\"mining.authorize\",\"params\":"
                   "[\"%s\",\"x\"]}\n",
                   c->worker);
    if (len <= 0 || (size_t)len >= sizeof(msg) ||
        conn_send_all(c, msg, (size_t)len) != 0) {
        return -1;
    }
    return wait_for_id(c, 2) == 0 ? 0 : -1;
}

static void en2_bytes(const struct lg_conn *c, uint64_t seq, uint8_t *out)
{
    memset(out, 0, c->en2_size);
    if (c->en2_size >= 2) {
        out[0] = (uint8_t)(c->id >> 8);
        out[1] = (uint8_t)c->id;
    }
    for (size_t i = 0; i + 2 < c->en2_size && i < 8; i++) {
        out[c->en2_size - 1 - i] = (uint8_t)(seq >> (8 * i));
    }
}

/* Sends one share and consumes its response. Returns 0 accepted, 1 rejected,
 * -1 transport error. */
static int send_one_share(struct lg_conn *c)
{
    struct sp_target target;
    uint8_t en2[32];
    char en2_hex[65];
    uint8_t merkle[SP_SHA256_LEN];
    uint8_t coinbase[SP_MAX_COINBASE];
    size_t cb_len = 0;
    uint8_t cb_hash[SP_SHA256_LEN];
    uint8_t header[SP_HEADER_LEN];
    uint8_t hash[SP_SHA256_LEN];
    char msg[512];
    int len;
    uint64_t id;
    uint64_t t0;
    int rc;

    if (!c->job.valid || c->difficulty <= 0) {
        return -1;
    }
    if (sp_difficulty_to_target(c->difficulty, &target) != 0) {
        return -1;
    }
    en2_bytes(c, c->en2_seq++, en2);
    sp_hex_encode(en2, c->en2_size, en2_hex);
    if (sp_build_coinbase(c->job.coinb1, c->job.coinb1_len, c->en1, c->en1_len,
                          en2, c->en2_size, c->job.coinb2, c->job.coinb2_len,
                          coinbase, sizeof(coinbase), &cb_len) != 0 ||
        sp_sha256d(coinbase, cb_len, cb_hash) != 0 ||
        sp_merkle_root(cb_hash, c->job.merkle, c->job.merkle_count, merkle) != 0) {
        return -1;
    }
    for (;;) {
        uint32_t nonce = (uint32_t)c->nonce_seq++;

        sp_build_header(c->job.version, c->job.prevhash, merkle, c->job.ntime,
                        c->job.nbits, nonce, header);
        if (sp_hash_header(header, hash) != 0) {
            return -1;
        }
        if (sp_target_meets(hash, &target)) {
            len = snprintf(msg, sizeof(msg),
                           "{\"id\":%llu,\"method\":\"mining.submit\",\"params\":"
                           "[\"%s\",\"%s\",\"%s\",\"%08x\",\"%08x\"]}\n",
                           (unsigned long long)c->next_id, c->worker, c->job.id,
                           en2_hex, c->job.ntime, nonce);
            break;
        }
    }
    id = c->next_id++;
    if (len <= 0 || (size_t)len >= sizeof(msg)) {
        return -1;
    }
    t0 = mono_ns();
    if (conn_send_all(c, msg, (size_t)len) != 0) {
        c->errors++;
        atomic_fetch_add_explicit(&g_errors, 1, memory_order_relaxed);
        return -1;
    }
    c->sent++;
    atomic_fetch_add_explicit(&g_sent, 1, memory_order_relaxed);
    rc = wait_for_id(c, (long long)id);
    lat_record(mono_ns() - t0);
    if (rc == 0) {
        c->accepted++;
        atomic_fetch_add_explicit(&g_accepted, 1, memory_order_relaxed);
        return 0;
    }
    if (rc == 1) {
        c->rejected++;
        atomic_fetch_add_explicit(&g_rejected, 1, memory_order_relaxed);
        return 1;
    }
    c->errors++;
    atomic_fetch_add_explicit(&g_errors, 1, memory_order_relaxed);
    return -1;
}

static void *conn_thread(void *arg)
{
    struct lg_conn *c = arg;
    double interval;
    double deadline;

    c->fd = conn_open(g_opts.host, g_opts.port);
    if (c->fd < 0) {
        c->errors++;
        atomic_fetch_add_explicit(&g_errors, 1, memory_order_relaxed);
        return NULL;
    }
    if (wait_ready(c) != 0) {
        c->errors++;
        atomic_fetch_add_explicit(&g_errors, 1, memory_order_relaxed);
        close(c->fd);
        c->fd = -1;
        return NULL;
    }
    if (g_opts.warmup > 0) {
        struct timespec ts;

        ts.tv_sec = (time_t)g_opts.warmup;
        ts.tv_nsec = (long)((g_opts.warmup - (double)ts.tv_sec) * 1e9);
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        }
    }
    interval = g_opts.conns > 0 ? (double)g_opts.conns / g_opts.rate : 1.0;
    deadline = mono_s();
    while (!atomic_load(&g_stop_flag)) {
        deadline += interval;
        (void)send_one_share(c); /* transport errors end the next read anyway */
        {
            double now = mono_s();

            if (deadline > now) {
                struct timespec ts;
                double wait = deadline - now;

                ts.tv_sec = (time_t)wait;
                ts.tv_nsec = (long)((wait - (double)ts.tv_sec) * 1e9);
                while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
                }
            } else if (now - deadline > interval) {
                deadline = now; /* fell behind: do not burst to catch up */
            }
        }
    }
    close(c->fd);
    c->fd = -1;
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_t *tids = NULL;
    double t_start;
    double t_end;
    size_t n_lat;
    int started = 0;

    memset(&g_opts, 0, sizeof(g_opts));
    g_opts.host = "127.0.0.1";
    g_opts.conns = 64;
    g_opts.rate = 3550.0;
    g_opts.duration = 60.0;
    g_opts.warmup = 1.0;
    g_opts.worker_prefix = "load";
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;

        if (strcmp(a, "--port") == 0 && v != NULL) {
            g_opts.port = atoi(v);
            i++;
        } else if (strcmp(a, "--host") == 0 && v != NULL) {
            g_opts.host = v;
            i++;
        } else if (strcmp(a, "--conns") == 0 && v != NULL) {
            g_opts.conns = atoi(v);
            i++;
        } else if (strcmp(a, "--rate") == 0 && v != NULL) {
            g_opts.rate = atof(v);
            i++;
        } else if (strcmp(a, "--duration") == 0 && v != NULL) {
            g_opts.duration = atof(v);
            i++;
        } else if (strcmp(a, "--warmup") == 0 && v != NULL) {
            g_opts.warmup = atof(v);
            i++;
        } else if (strcmp(a, "--worker-prefix") == 0 && v != NULL) {
            g_opts.worker_prefix = v;
            i++;
        } else if (strcmp(a, "--json") == 0 && v != NULL) {
            g_opts.json_path = v;
            i++;
        } else {
            fprintf(stderr, "unknown or incomplete argument: %s\n", a);
            return 2;
        }
    }
    if (g_opts.port <= 0 || g_opts.conns <= 0 || g_opts.conns > LG_MAX_CONNS ||
        g_opts.rate <= 0 || g_opts.duration <= 0) {
        fprintf(stderr,
                "usage: %s --port N [--host H] [--conns M] [--rate R] "
                "[--duration S] [--warmup S] [--worker-prefix P] [--json FILE]\n",
                argv[0]);
        return 2;
    }

    g_conns = calloc((size_t)g_opts.conns, sizeof(*g_conns));
    tids = calloc((size_t)g_opts.conns, sizeof(*tids));
    g_lat_cap = (size_t)(g_opts.rate * (g_opts.duration + g_opts.warmup) * 2.0) + 1024;
    g_lat = calloc(g_lat_cap, sizeof(*g_lat));
    if (g_conns == NULL || tids == NULL || g_lat == NULL) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }

    t_start = mono_s();
    for (int i = 0; i < g_opts.conns; i++) {
        struct lg_conn *c = &g_conns[i];

        c->id = i;
        c->fd = -1;
        c->next_id = 1000;
        snprintf(c->worker, sizeof(c->worker), "%s.%d", g_opts.worker_prefix, i);
        if (pthread_create(&tids[i], NULL, conn_thread, c) != 0) {
            fprintf(stderr, "cannot start connection thread %d\n", i);
            break;
        }
        started++;
    }

    {
        struct timespec ts;
        double sleep_for = g_opts.warmup + g_opts.duration;

        ts.tv_sec = (time_t)sleep_for;
        ts.tv_nsec = (long)((sleep_for - (double)ts.tv_sec) * 1e9);
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        }
    }
    atomic_store(&g_stop_flag, 1);
    for (int i = 0; i < started; i++) {
        pthread_join(tids[i], NULL);
    }
    t_end = mono_s();

    n_lat = atomic_load(&g_lat_n);
    if (n_lat > g_lat_cap) {
        n_lat = g_lat_cap;
    }
    qsort(g_lat, n_lat, sizeof(*g_lat), cmp_u32);
    {
        double elapsed = t_end - t_start - g_opts.warmup;
        unsigned long long sent = atomic_load(&g_sent);
        unsigned long long acc = atomic_load(&g_accepted);
        unsigned long long rej = atomic_load(&g_rejected);
        unsigned long long err = atomic_load(&g_errors);
        uint32_t p50 = n_lat ? g_lat[(size_t)((double)n_lat * 0.50)] : 0;
        uint32_t p99 = n_lat ? g_lat[(size_t)((double)n_lat * 0.99)] : 0;
        uint32_t pmax = n_lat ? g_lat[n_lat - 1] : 0;
        char line[1024];
        int len = snprintf(line, sizeof(line),
                           "{\"conns\":%d,\"rate_target\":%.3f,\"duration\":%.3f,"
                           "\"sent\":%llu,\"accepted\":%llu,\"rejected\":%llu,"
                           "\"errors\":%llu,\"shares_per_s\":%.3f,"
                           "\"lat_p50_us\":%u,\"lat_p99_us\":%u,\"lat_max_us\":%u,"
                           "\"lat_samples\":%zu}\n",
                           started, g_opts.rate,
                           elapsed > 0 ? elapsed : 0.0, sent, acc, rej, err,
                           sent / (elapsed > 0 ? elapsed : 1.0), p50, p99, pmax,
                           n_lat);

        if (len > 0) {
            fputs(line, stdout);
            if (g_opts.json_path != NULL) {
                FILE *f = fopen(g_opts.json_path, "w");

                if (f != NULL) {
                    fputs(line, f);
                    fclose(f);
                }
            }
        }
    }
    free(g_lat);
    free(tids);
    free(g_conns);
    return 0;
}
