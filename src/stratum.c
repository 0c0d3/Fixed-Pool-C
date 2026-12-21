#include "stratum.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include <openssl/crypto.h>

#include "db.h"
#include "blocksubmit.h"
#include "timing.h"

/* Zero-cost when SP_TIMING is not defined: the timestamp variable and every
 * probe disappear in the release build. */
#ifdef SP_TIMING
#define TM_T0() uint64_t _tm0 = sp_tm_now_ns(); uint64_t _tmlast = _tm0
#define TM_MARK(slot)                                                          \
    do {                                                                       \
        uint64_t _tnow = sp_tm_now_ns();                                       \
        sp_tm_add((slot), _tnow - _tmlast);                                     \
        _tmlast = _tnow;                                                       \
    } while (0)
#define TM_END(slot) sp_tm_add((slot), sp_tm_now_ns() - _tm0)
#else
#define TM_T0() ((void)0)
#define TM_MARK(slot) ((void)0)
#define TM_END(slot) ((void)0)
#endif
#include "eventloop.h"
#include "tls.h"
#include "vardiff.h"

struct sp_v1_loop;

/* Outbound buffer cap per session. A peer that stops reading is
 * disconnected after this much unconsumed output (backpressure policy:
 * bounded memory, no blocking of the loop, never silent). */
#define SP_SESSION_OUT_MAX (64 * 1024)

enum sp_watch_kind {
    SP_WATCH_LISTEN = 1,
    SP_WATCH_SESSION,
    SP_WATCH_WAKE,
};

struct sp_loop_watch {
    int kind;
    void *obj;
};

struct sp_session {
    int fd;
    int tls;
    void *tls_session; /* owned by the session thread */
    atomic_int tls_ready;
    struct sp_pool *pool;
    pthread_mutex_t write_lock;
    pthread_t owner; /* TLS: the only thread allowed to touch the SSL object */
    int in_loop; /* immutable: handled by the epoll loop, not a thread */
    struct sp_v1_loop *loop;
    struct sp_session *loop_prev;
    struct sp_session *loop_next;
    struct sp_loop_watch watch;
    uint32_t ev_mask; /* events currently registered in the loop */
    char *out;        /* pending output, protected by write_lock */
    size_t out_len;
    size_t out_off;
    size_t out_cap;

    atomic_int subscribed;
    atomic_int authorized;
    int version_rolling; /* session thread only */
    uint32_t version_mask; /* session thread only */
    uint64_t id;
    char en1_hex[SP_EN1_SIZE * 2 + 1];
    uint8_t en1[SP_EN1_SIZE];
    size_t en2_size; /* session thread only after subscribe */
    char worker[SP_MAX_WORKER]; /* protected by pool->sessions_lock */
    char useragent[256]; /* protected by pool->sessions_lock */
    char ip[64]; /* immutable after creation */
    double difficulty; /* protected by pool->sessions_lock */
    int difficulty_overridden; /* session thread only */
    struct sp_vardiff_state vardiff; /* session thread only */
    /* Recent difficulties, oldest first: in-flight shares keep being accepted
       at a difficulty that was valid within SP_DIFF_GRACE_SEC, even across
       several retargets during the ramp-up. */
    struct {
        double diff;
        time_t at;
    } diff_hist[8];
    int diff_hist_n;
    unsigned rate_dropped; /* messages dropped by the ramp-up rate guard */
    time_t rate_bump_last;
    time_t connected_at; /* immutable */
    atomic_llong last_activity; /* monotonic seconds */
    atomic_ullong accepted;
    atomic_ullong rejected;
    int invalid_count; /* session thread only */
    time_t rate_window; /* session thread only */
    unsigned rate_count; /* session thread only */

    char line[SP_MAX_LINE + 1];
    size_t line_len;
    time_t line_started; /* monotonic, for slowloris protection */
    atomic_int closing;
    struct sp_share_cache share_cache; /* session thread only */
    struct sp_dup_notify_state dup_notify; /* session thread only */
    /* Hot-path caches, private to the thread that runs this session. */
    struct sp_job job_cache;
    uint64_t job_cache_seq;
    int job_cache_valid;
    struct sp_target target_cache;
    double target_cache_diff;
    int target_cache_valid;
    int wake_fd; /* thread-owned sessions: wakes poll() for queued output */
    int sv2;     /* Stratum V2 session: jobs are pulled by the session thread */

    int refs; /* protected by pool->sessions_lock */
    int unlinked; /* protected by pool->sessions_lock */
    struct sp_session *next;
};

/* One edge-triggered epoll loop for plain Stratum V1 TCP: it accepts, reads,
 * writes and runs the protocol for every session it owns. TLS and SV2 keep
 * their thread-per-connection path (see docs/EHS-DESIGN.md). */
struct sp_v1_loop {
    struct sp_pool *pool;
    struct sp_ev_loop *ev;
    int listen_fd;
    pthread_t tid;
    struct sp_session *sessions;
    size_t session_count;
    struct sp_loop_watch listen_watch;
    struct sp_loop_watch wake_watch;
    int idx;
    int accept_retry; /* accept hit EMFILE/ENFILE: retry from the timer path */
    time_t last_timer;
};

struct listen_ctx {
    struct sp_pool *pool;
    int fd;
    int kind; /* 0 = V1 TCP, 1 = V1 TLS, 2 = Stratum V2 */
};

#define SP_LISTEN_V1 0
#define SP_LISTEN_TLS 1
#define SP_LISTEN_SV2 2

/* Process-wide so extranonce1 is unique across coins/ports. */
static uint64_t g_session_counter;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0) {
        return -1;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static time_t mono_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void session_set_timeouts(int fd, int recv_s, int send_s)
{
    struct timeval tv;

    tv.tv_sec = recv_s;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tv.tv_sec = send_s;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static void peer_ip(int fd, char *out, size_t cap)
{
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    void *addr = NULL;

    out[0] = '\0';
    if (getpeername(fd, (struct sockaddr *)&ss, &slen) != 0) {
        snprintf(out, cap, "unknown");
        return;
    }
    if (ss.ss_family == AF_INET) {
        addr = &((struct sockaddr_in *)&ss)->sin_addr;
    } else if (ss.ss_family == AF_INET6) {
        addr = &((struct sockaddr_in6 *)&ss)->sin6_addr;
    }
    if (addr == NULL || inet_ntop(ss.ss_family, addr, out, (socklen_t)cap) == NULL) {
        snprintf(out, cap, "unknown");
    }
}

/* ------------------------------------------------------------------ */
/* Session I/O                                                         */
/* ------------------------------------------------------------------ */

static void loop_flush(struct sp_v1_loop *L, struct sp_session *s);

/* Append pending output for a loop-owned session. Caller holds write_lock.
 * Returns 0 or -1 when the backpressure cap would be exceeded. */
static int session_out_append_locked(struct sp_session *s, const char *a,
                                     size_t alen, const char *b, size_t blen)
{
    size_t pending = s->out_len - s->out_off;
    size_t need = alen + blen;
    size_t cap;

    if (pending + need > SP_SESSION_OUT_MAX) {
        return -1;
    }
    if (s->out_off > 0 &&
        (s->out_off + pending + need > s->out_cap || s->out_off >= 4096)) {
        memmove(s->out, s->out + s->out_off, pending);
        s->out_len = pending;
        s->out_off = 0;
    }
    if (s->out_len + need > s->out_cap) {
        char *grown;

        cap = s->out_cap != 0 ? s->out_cap : 4096;
        while (cap < s->out_len + need) {
            cap *= 2;
        }
        if (cap > SP_SESSION_OUT_MAX) {
            cap = SP_SESSION_OUT_MAX;
        }
        grown = realloc(s->out, cap);
        if (grown == NULL) {
            return -1;
        }
        s->out = grown;
        s->out_cap = cap;
    }
    if (alen != 0) {
        memcpy(s->out + s->out_len, a, alen);
        s->out_len += alen;
    }
    if (blen != 0) {
        memcpy(s->out + s->out_len, b, blen);
        s->out_len += blen;
    }
    return 0;
}

/* A peer that stops reading: bounded memory, disconnect, never silent. */
static void session_output_overflow(struct sp_session *s)
{
    static _Atomic long long last_warn;
    long long now = (long long)time(NULL);
    long long prev = atomic_load_explicit(&last_warn, memory_order_relaxed);

    atomic_fetch_add_explicit(&s->pool->slow_peer_drops, 1,
                              memory_order_relaxed);
    if (now != prev &&
        atomic_compare_exchange_strong(&last_warn, &prev, now)) {
        SP_LOGW(s->pool->log,
                "slow peer ip=%s: output cap %d KiB exceeded, disconnecting",
                s->ip, SP_SESSION_OUT_MAX / 1024);
    }
    atomic_store(&s->closing, 1);
}

/* Non-blocking write path for loop sessions: queue and try to send now when
 * running in the loop thread, otherwise let the loop flush on wakeup. */
static int session_loop_write(struct sp_session *s, const char *a, size_t alen,
                              const char *b, size_t blen)
{
    int rc;

    pthread_mutex_lock(&s->write_lock);
    rc = session_out_append_locked(s, a, alen, b, blen);
    pthread_mutex_unlock(&s->write_lock);
    if (rc != 0) {
        session_output_overflow(s);
        return -1;
    }
    if (pthread_equal(pthread_self(), s->loop->tid)) {
        loop_flush(s->loop, s);
    } else {
        sp_ev_wake(s->loop->ev);
    }
    return 0;
}

/* TLS output is written only by the session thread (OpenSSL SSL objects are
 * not thread safe). Other threads queue into the same bounded buffer the
 * epoll path uses; the owner flushes it at the top of its loop. */
static void session_flush_tls(struct sp_session *s)
{
    pthread_mutex_lock(&s->write_lock);
    while (s->out_len > s->out_off && !atomic_load(&s->closing)) {
        ssize_t n = sp_tls_write(s->tls_session, s->out + s->out_off,
                                 s->out_len - s->out_off);

        if (n > 0) {
            s->out_off += (size_t)n;
            continue;
        }
        if (n == -2) {
            break; /* would block: retried on the next loop iteration */
        }
        atomic_store(&s->closing, 1);
        break;
    }
    if (s->out_off == s->out_len) {
        s->out_off = 0;
        s->out_len = 0;
    }
    pthread_mutex_unlock(&s->write_lock);
}

static void session_wake(struct sp_session *s)
{
    uint64_t one = 1;

    if (s->wake_fd >= 0) {
        /* EAGAIN just means a wakeup is already pending. */
        ssize_t rc = write(s->wake_fd, &one, sizeof(one));
        (void)rc;
    }
}

static void session_wake_drain(struct sp_session *s)
{
    uint64_t v;

    if (s->wake_fd >= 0) {
        while (read(s->wake_fd, &v, sizeof(v)) > 0) {
        }
    }
}

static int session_raw_write(struct sp_session *s, const char *a, size_t alen,
                             const char *b, size_t blen)
{
    /* A peer that stops reading must not pin this writer (the job broadcaster
     * calls it for every session) or the shutdown path forever. */
    const time_t stall_limit = 30;
    time_t last_progress = time(NULL);

    if (s->fd < 0) {
        return 0; /* fuzz / mock: discard */
    }
    if (s->in_loop) {
        return session_loop_write(s, a, alen, b, blen);
    }
    if (s->tls) {
        int rc;

        pthread_mutex_lock(&s->write_lock);
        rc = session_out_append_locked(s, a, alen, b, blen);
        pthread_mutex_unlock(&s->write_lock);
        if (rc != 0) {
            session_output_overflow(s);
            return -1;
        }
        if (pthread_equal(pthread_self(), s->owner)) {
            session_flush_tls(s);
        } else {
            /* The owner flushes at the top of its poll loop; wake it now
             * instead of waiting up to the poll timeout. */
            session_wake(s);
        }
        return 0;
    }
    pthread_mutex_lock(&s->write_lock);
    {
        struct iovec iov[2] = {
            {.iov_base = (void *)a, .iov_len = alen},
            {.iov_base = (void *)b, .iov_len = blen},
        };
        struct msghdr mh;
        size_t total = alen + blen;
        size_t done = 0;

        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = iov;
        mh.msg_iovlen = 2;
        while (done < total) {
            ssize_t n = sendmsg(s->fd, &mh, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    struct pollfd pfd = {.fd = s->fd, .events = POLLOUT};
                    if (poll(&pfd, 1, 5000) <= 0 ||
                        time(NULL) - last_progress > stall_limit) {
                        atomic_store(&s->closing, 1);
                        pthread_mutex_unlock(&s->write_lock);
                        return -1;
                    }
                    continue;
                }
                atomic_store(&s->closing, 1);
                pthread_mutex_unlock(&s->write_lock);
                return -1;
            }
            if (n == 0) {
                atomic_store(&s->closing, 1);
                pthread_mutex_unlock(&s->write_lock);
                return -1;
            }
            done += (size_t)n;
            last_progress = time(NULL);
            {
                size_t adv = (size_t)n;
                for (int k = 0; k < 2 && adv > 0; k++) {
                    if (adv >= iov[k].iov_len) {
                        adv -= iov[k].iov_len;
                        iov[k].iov_len = 0;
                    } else {
                        iov[k].iov_base = (char *)iov[k].iov_base + adv;
                        iov[k].iov_len -= adv;
                        adv = 0;
                    }
                }
            }
        }
    }
    pthread_mutex_unlock(&s->write_lock);
    return 0;
}

static void session_send_json(struct sp_session *s, json_object *obj)
{
    const char *str;
    size_t len;

    if (s == NULL || obj == NULL) {
        return;
    }
    str = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    if (str == NULL) {
        return;
    }
    len = strlen(str);
    if (len > 65536) {
        atomic_store(&s->closing, 1);
        return;
    }
    (void)session_raw_write(s, str, len, "\n", 1);
}

static void send_response(struct sp_session *s, json_object *id, json_object *result,
                          json_object *error)
{
    json_object *resp = json_object_new_object();

    if (resp == NULL) {
        return;
    }
    TM_T0();
    json_object_object_add(resp, "id",
                           id != NULL ? json_object_get(id) : json_object_new_null());
    json_object_object_add(resp, "result",
                           result != NULL ? json_object_get(result)
                                          : json_object_new_null());
    json_object_object_add(resp, "error",
                           error != NULL ? json_object_get(error)
                                         : json_object_new_null());
    TM_MARK(SP_TM_RESP_BUILD);
    session_send_json(s, resp);
    TM_MARK(SP_TM_RESP_WRITE);
    json_object_put(resp);
}

static void send_error(struct sp_session *s, json_object *id, int code,
                       const char *message)
{
    json_object *err = json_object_new_array();

    if (err == NULL) {
        return;
    }
    json_object_array_add(err, json_object_new_int(code));
    json_object_array_add(err, json_object_new_string(message));
    json_object_array_add(err, json_object_new_null());
    send_response(s, id, NULL, err);
    json_object_put(err);
}

static void send_result_bool(struct sp_session *s, json_object *id, int value)
{
    json_object *b = json_object_new_boolean(value);

    send_response(s, id, b, NULL);
    json_object_put(b);
}

/* Serialize the mining.notify line for a job (without the trailing newline).
 * The line is identical for every subscribed session, so a broadcast builds
 * it once and writes it to each connection. Caller frees. */
static char *notify_line(const struct sp_job *j, int clean, size_t *len_out)
{
    json_object *msg = json_object_new_object();
    json_object *params = json_object_new_array();
    json_object *branches = json_object_new_array();
    char hexbuf[9];
    char *line = NULL;

    *len_out = 0;
    if (msg == NULL || params == NULL || branches == NULL) {
        json_object_put(msg);
        json_object_put(params);
        json_object_put(branches);
        return NULL;
    }
    json_object_object_add(msg, "id", json_object_new_null());
    json_object_object_add(msg, "method", json_object_new_string("mining.notify"));
    json_object_array_add(params, json_object_new_string(j->id));
    json_object_array_add(params, json_object_new_string(j->prevhash_hex));
    json_object_array_add(params, json_object_new_string(j->coinb1_hex));
    json_object_array_add(params, json_object_new_string(j->coinb2_hex));
    for (size_t i = 0; i < j->merkle_count; i++) {
        json_object_array_add(branches, json_object_new_string(j->merkle_hex[i]));
    }
    json_object_array_add(params, branches);
    snprintf(hexbuf, sizeof(hexbuf), "%08x", j->version);
    json_object_array_add(params, json_object_new_string(hexbuf));
    snprintf(hexbuf, sizeof(hexbuf), "%08x", j->nbits);
    json_object_array_add(params, json_object_new_string(hexbuf));
    snprintf(hexbuf, sizeof(hexbuf), "%08x", j->ntime);
    json_object_array_add(params, json_object_new_string(hexbuf));
    json_object_array_add(params, json_object_new_boolean(clean ? 1 : 0));
    json_object_object_add(msg, "params", params);
    {
        const char *str =
            json_object_to_json_string_ext(msg, JSON_C_TO_STRING_PLAIN);

        if (str != NULL && strlen(str) <= 65536) {
            line = strdup(str);
            if (line != NULL) {
                *len_out = strlen(line);
            }
        }
    }
    json_object_put(msg);
    return line;
}

static void send_notify(struct sp_session *s, const struct sp_job *j, int clean)
{
    size_t len = 0;
    char *line;

    TM_T0();
    line = notify_line(j, clean, &len);
    TM_MARK(SP_TM_NOTIFY_BUILD);
    if (line != NULL) {
        (void)session_raw_write(s, line, len, "\n", 1);
        free(line);
    }
    TM_MARK(SP_TM_NOTIFY_WRITE);
}

/* Fingerprint of a replayed share for the bounded nudge: the same job id and
 * nonce is the same cached share even when the firmware varies nothing else
 * that we care about. */
static uint64_t dup_notify_key(const char *job_id, const char *nonce)
{
    uint64_t h = 1469598103934665603ULL;

    for (const char *p = job_id; *p != '\0'; p++) {
        h ^= (uint8_t)*p;
        h *= 1099511628211ULL;
    }
    h ^= 0xff; /* separator: ("ab","c") must differ from ("a","bc") */
    h *= 1099511628211ULL;
    for (const char *p = nonce; *p != '\0'; p++) {
        h ^= (uint8_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

int sp_dup_notify_should_send(struct sp_dup_notify_state *st, const char *job_id,
                             const char *nonce, time_t now)
{
    uint64_t key;

    if (st == NULL || job_id == NULL || nonce == NULL) {
        return 0;
    }
    key = dup_notify_key(job_id, nonce);
    for (size_t i = 0; i < st->count && i < SP_DUP_NOTIFY_RING; i++) {
        if (st->keys[i] == key) {
            return 0;
        }
    }
    /* A backwards clock jump yields a negative difference: keep suppressing
     * rather than flooding nudges. */
    if (st->sent && now - st->last_sent < SP_DUP_NOTIFY_COOLDOWN) {
        return 0;
    }
    st->keys[st->next] = key;
    st->next = (st->next + 1) % SP_DUP_NOTIFY_RING;
    if (st->count < SP_DUP_NOTIFY_RING) {
        st->count++;
    }
    st->last_sent = now;
    st->sent = 1;
    return 1;
}

/* Shares found with a previous (lower) difficulty right after a change are
   accepted during this window: miners keep hashing in-flight work. */
#define SP_DIFF_GRACE_SEC 60
/* Rate-limit grace: during the initial ramp-up, exceeding the message rate
 * raises the difficulty instead of killing the session (an ASIC on a tiny
 * starting difficulty produces millions of shares per second). */
#define SP_RATE_GRACE_SEC 120
#define SP_RATE_BUMP_FACTOR 64.0

static void note_difficulty_change(struct sp_session *s, double old_diff, double new_diff)
{
    if (old_diff > 0 && new_diff != old_diff) {
        if (s->diff_hist_n == (int)(sizeof(s->diff_hist) / sizeof(s->diff_hist[0]))) {
            memmove(&s->diff_hist[0], &s->diff_hist[1],
                    (sizeof(s->diff_hist) / sizeof(s->diff_hist[0]) - 1) *
                        sizeof(s->diff_hist[0]));
            s->diff_hist_n--;
        }
        s->diff_hist[s->diff_hist_n].diff = old_diff;
        s->diff_hist[s->diff_hist_n].at = time(NULL);
        s->diff_hist_n++;
    }
}

/* Lowest difficulty still inside the grace window (in-flight shares). */
static double difficulty_with_grace(struct sp_session *s, double current)
{
    time_t now = time(NULL);
    double best = current;

    for (int i = 0; i < s->diff_hist_n; i++) {
        if (s->diff_hist[i].diff > 0 && s->diff_hist[i].diff < best &&
            now - s->diff_hist[i].at <= SP_DIFF_GRACE_SEC) {
            best = s->diff_hist[i].diff;
        }
    }
    return best;
}

static void send_set_difficulty(struct sp_session *s, double diff)
{
    json_object *msg = json_object_new_object();
    json_object *params = json_object_new_array();

    if (msg == NULL || params == NULL) {
        json_object_put(msg);
        json_object_put(params);
        return;
    }
    json_object_object_add(msg, "id", json_object_new_null());
    json_object_object_add(msg, "method",
                           json_object_new_string("mining.set_difficulty"));
    json_object_array_add(params, json_object_new_double(diff));
    json_object_object_add(msg, "params", params);
    session_send_json(s, msg);
    json_object_put(msg);
}

/* QW-10: many firmwares only apply a new difficulty when the next job
 * arrives. Follow every set_difficulty with the current job (clean=false, so
 * in-flight work is not discarded). */
static void send_difficulty_update(struct sp_session *s, double diff)
{
    struct sp_job j;

    send_set_difficulty(s, diff);
    if (sp_job_manager_snapshot(&s->pool->job, &j) == 0) {
        send_notify(s, &j, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Pool helpers                                                        */
/* ------------------------------------------------------------------ */

void sp_pool_stat_inc(struct sp_pool *pool, int which)
{
    _Atomic uint64_t *counter;

    switch (which) {
    case 0:
        counter = &pool->accepted;
        break;
    case 1:
        counter = &pool->rejected;
        break;
    case 2:
        counter = &pool->stale;
        break;
    case 3:
        counter = &pool->low_difficulty;
        break;
    case 4:
        counter = &pool->invalid;
        break;
    case 5:
        counter = &pool->duplicates;
        break;
    default:
        return;
    }
    /* Counters are read by the API; a relaxed add is enough (the value is a
     * statistic, not a synchronisation point). This removes one global lock
     * acquisition from every share. */
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
}

static int pool_is_banned(struct sp_pool *pool, const char *ip)
{
    int banned = 0;
    time_t now = time(NULL);
    size_t n;

    pthread_mutex_lock(&pool->sessions_lock);
    /* ban_count keeps growing so the insertion ring keeps rotating; only the
     * first SP_MAX_BANS slots exist. Read it under the lock: pool_ban writes it
     * under the same lock. */
    n = pool->ban_count < SP_MAX_BANS ? pool->ban_count : SP_MAX_BANS;
    for (size_t i = 0; i < n; i++) {
        if (pool->bans[i].until > now && strcmp(pool->bans[i].ip, ip) == 0) {
            banned = 1;
            break;
        }
    }
    pthread_mutex_unlock(&pool->sessions_lock);
    return banned;
}

static void pool_ban(struct sp_pool *pool, const char *ip, int seconds)
{
    time_t now = time(NULL);

    pthread_mutex_lock(&pool->sessions_lock);
    /* Use the running total for the slot: capping ban_count at SP_MAX_BANS
     * made every later ban overwrite slot 0. */
    size_t slot = pool->ban_count % SP_MAX_BANS;
    snprintf(pool->bans[slot].ip, sizeof(pool->bans[slot].ip), "%s", ip);
    pool->bans[slot].until = now + seconds;
    pool->ban_count++;
    pthread_mutex_unlock(&pool->sessions_lock);
}

static void session_free(struct sp_session *s);

/* Caller holds sessions_lock. Returns 1 when the session must be freed. */
static int session_drop_ref_locked(struct sp_pool *pool, struct sp_session *s)
{
    s->refs--;
    if (s->refs == 0) {
        pool->live_sessions--;
        pthread_cond_broadcast(&pool->shutdown_cond);
        return 1;
    }
    return 0;
}

/* Session thread exit: unlink from the pool and drop the owner reference. */
static void session_unlink_and_release(struct sp_pool *pool, struct sp_session *s)
{
    int free_it;
    struct sp_session **pp = &pool->sessions;

    pthread_mutex_lock(&pool->sessions_lock);
    while (*pp != NULL && *pp != s) {
        pp = &(*pp)->next;
    }
    if (*pp == s) {
        *pp = s->next;
        pool->session_count--;
    }
    s->unlinked = 1;
    free_it = session_drop_ref_locked(pool, s);
    pthread_mutex_unlock(&pool->sessions_lock);
    if (free_it) {
        session_free(s);
    }
}

/* Drop a temporary reference taken by the broadcaster. */
static void session_put_ref(struct sp_pool *pool, struct sp_session *s)
{
    int free_it;

    pthread_mutex_lock(&pool->sessions_lock);
    free_it = session_drop_ref_locked(pool, s);
    pthread_mutex_unlock(&pool->sessions_lock);
    if (free_it) {
        session_free(s);
    }
}

/* ------------------------------------------------------------------ */
/* Protocol handling                                                   */
/* ------------------------------------------------------------------ */

static int password_difficulty(struct sp_session *s, const char *password, double *out)
{
    const char *p = password;
    int found = 0;

    if (password == NULL || !s->pool->coin->allow_miner_override) {
        return 0;
    }
    /* Same grammar as the Go pool: "d=1024", "x;d=1024" or "x,d=1024",
     * accepted range [0.001, 1e9]. */
    while (p != NULL && *p != '\0') {
        const char *seg = p;
        const char *end = strpbrk(p, ";,");
        size_t len = end != NULL ? (size_t)(end - p) : strlen(p);

        while (len > 0 && isspace((unsigned char)seg[0])) {
            seg++;
            len--;
        }
        while (len > 0 && isspace((unsigned char)seg[len - 1])) {
            len--;
        }
        if (len > 2 && seg[0] == 'd') {
            const char *q = seg + 1;
            while (q < seg + len && isspace((unsigned char)*q)) {
                q++;
            }
            if (q < seg + len && *q == '=') {
                char tmp[64];
                size_t n;
                q++;
                while (q < seg + len && isspace((unsigned char)*q)) {
                    q++;
                }
                n = (size_t)(seg + len - q);
                if (n > 0 && n < sizeof(tmp)) {
                    char *ep = NULL;
                    double d;
                    memcpy(tmp, q, n);
                    tmp[n] = '\0';
                    errno = 0;
                    d = strtod(tmp, &ep);
                    if (errno == 0 && ep != tmp && *ep == '\0' && d >= 0.001 &&
                        d <= 1e9) {
                        *out = d;
                        found = 1;
                    }
                }
            }
        }
        if (end == NULL) {
            break;
        }
        p = end + 1;
    }
    return found;
}

static void handle_subscribe(struct sp_session *s, json_object *id, json_object *params)
{
    json_object *result = json_object_new_array();
    json_object *methods = json_object_new_array();
    json_object *entry1 = json_object_new_array();
    json_object *entry2 = json_object_new_array();
    char subid[32];
    char en1_hex[SP_EN1_SIZE * 2 + 1];
    size_t en2_size;
    double difficulty;
    const char *ua = NULL;

    if (result == NULL || methods == NULL || entry1 == NULL || entry2 == NULL) {
        goto oom;
    }
    if (params != NULL && json_object_array_length(params) > 0) {
        json_object *v = json_object_array_get_idx(params, 0);
        if (v != NULL && json_object_is_type(v, json_type_string)) {
            ua = json_object_get_string(v);
        }
    }
    pthread_mutex_lock(&s->pool->sessions_lock);
    if (!atomic_load(&s->subscribed)) {
        uint32_t v = (uint32_t)(s->id & 0xffffffffu);
        s->en1[0] = (uint8_t)(v >> 24);
        s->en1[1] = (uint8_t)(v >> 16);
        s->en1[2] = (uint8_t)(v >> 8);
        s->en1[3] = (uint8_t)v;
        sp_hex_encode(s->en1, sizeof(s->en1), s->en1_hex);
        s->en2_size = (size_t)s->pool->coin->extranonce2_size;
        atomic_store(&s->subscribed, 1);
    }
    snprintf(en1_hex, sizeof(en1_hex), "%s", s->en1_hex);
    en2_size = s->en2_size;
    difficulty = s->difficulty;
    if (ua != NULL) {
        snprintf(s->useragent, sizeof(s->useragent), "%s", ua);
    }
    pthread_mutex_unlock(&s->pool->sessions_lock);

    snprintf(subid, sizeof(subid), "%016llx", (unsigned long long)s->id);
    json_object_array_add(entry1, json_object_new_string("mining.set_difficulty"));
    json_object_array_add(entry1, json_object_new_string(subid));
    json_object_array_add(entry2, json_object_new_string("mining.notify"));
    json_object_array_add(entry2, json_object_new_string(subid));
    json_object_array_add(methods, entry1);
    json_object_array_add(methods, entry2);
    json_object_array_add(result, methods);
    json_object_array_add(result, json_object_new_string(en1_hex));
    json_object_array_add(result, json_object_new_int((int)en2_size));
    send_response(s, id, result, NULL);
    json_object_put(result);
    send_set_difficulty(s, difficulty);
    {
        struct sp_job j;
        if (sp_job_manager_snapshot(&s->pool->job, &j) == 0) {
            send_notify(s, &j, 1);
        }
    }
    return;

oom:
    json_object_put(result);
    json_object_put(methods);
    json_object_put(entry1);
    json_object_put(entry2);
    send_error(s, id, 20, "Internal error");
}

static void handle_authorize(struct sp_session *s, json_object *id, json_object *params)
{
    json_object *worker;
    const char *name;
    char wname[SP_MAX_WORKER];
    double override_diff = 0;
    int have_override = 0;
    double difficulty;
    int overridden;

    if (params == NULL || json_object_array_length(params) < 1) {
        send_error(s, id, -32602, "Invalid params");
        return;
    }
    worker = json_object_array_get_idx(params, 0);
    if (worker == NULL || !json_object_is_type(worker, json_type_string)) {
        send_error(s, id, -32602, "Invalid params");
        return;
    }
    name = json_object_get_string(worker);
    if (name[0] == '\0' || strlen(name) >= sizeof(wname)) {
        send_result_bool(s, id, 0);
        return;
    }
    snprintf(wname, sizeof(wname), "%s", name);
    if (json_object_array_length(params) >= 2) {
        json_object *pw = json_object_array_get_idx(params, 1);
        if (pw != NULL && json_object_is_type(pw, json_type_string)) {
            have_override = password_difficulty(s, json_object_get_string(pw),
                                              &override_diff);
        }
    }
    pthread_mutex_lock(&s->pool->sessions_lock);
    snprintf(s->worker, sizeof(s->worker), "%s", wname);
    atomic_store(&s->authorized, 1);
    if (have_override) {
        note_difficulty_change(s, s->difficulty, override_diff);
        s->difficulty = override_diff;
        s->difficulty_overridden = 1;
    }
    difficulty = s->difficulty;
    overridden = s->difficulty_overridden;
    pthread_mutex_unlock(&s->pool->sessions_lock);

    send_result_bool(s, id, 1);
    if (overridden) {
        send_difficulty_update(s, difficulty);
    }
}

/* Canonical classification shared by the API cache and the DB reconciler:
 * confirmed when the node's hash at that height matches the recorded one,
 * orphaned once the height is buried by a different block, unknown (NULL)
 * while the node has not reached that height yet. */
const char *sp_block_status_from_node(const char *node_hash,
                                      const char *recorded_hash, uint64_t tip,
                                      uint64_t height)
{
    if (node_hash == NULL || recorded_hash == NULL || recorded_hash[0] == '\0') {
        return NULL;
    }
    if (strcasecmp(node_hash, recorded_hash) == 0) {
        return "confirmed";
    }
    if (tip >= height) {
        return "orphaned";
    }
    return NULL;
}

/* One-second bucket accumulation for the rolling windows (PR-05). */
void sp_share_buckets_add(struct sp_share_bucket *buckets, size_t count,
                          time_t now, double difficulty)
{
    struct sp_share_bucket *bk;

    if (buckets == NULL || count == 0) {
        return;
    }
    bk = &buckets[(size_t)now % count];
    if (bk->when != now) {
        bk->when = now;
        bk->difficulty = 0;
        bk->count = 0;
    }
    bk->difficulty += difficulty;
    bk->count++;
}

void sp_share_buckets_sum(const struct sp_share_bucket *buckets, size_t count,
                          time_t now, double window, double *diff_out,
                          uint64_t *n_out)
{
    double diff = 0;
    uint64_t n = 0;

    if (diff_out != NULL) {
        *diff_out = 0;
    }
    if (n_out != NULL) {
        *n_out = 0;
    }
    if (buckets == NULL || count == 0 || window <= 0) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        time_t age;

        if (buckets[i].when == 0) {
            continue;
        }
        age = now - buckets[i].when;
        if (age < 0 || (double)age > window) {
            continue;
        }
        diff += buckets[i].difficulty;
        n += buckets[i].count;
    }
    if (diff_out != NULL) {
        *diff_out = diff;
    }
    if (n_out != NULL) {
        *n_out = n;
    }
}

void sp_pool_note_share_sample(struct sp_pool *pool, const char *worker,
                               double difficulty, double actual_difficulty)
{
    time_t now = time(NULL);

    pthread_mutex_lock(&pool->stats_lock);
    {
        struct sp_share_sample *sample =
            &pool->share_samples[pool->share_sample_next];

        sample->when = now;
        sample->difficulty = difficulty;
        sample->actual_difficulty = actual_difficulty;
        if (worker != NULL) {
            memcpy(sample->worker, worker, sizeof(sample->worker));
            sample->worker[sizeof(sample->worker) - 1] = '\0';
        } else {
            sample->worker[0] = '\0';
        }
        pool->share_sample_next = (pool->share_sample_next + 1) % SP_SHARE_SAMPLES;
        if (pool->share_sample_count < SP_SHARE_SAMPLES) {
            pool->share_sample_count++;
        }
        sp_share_buckets_add(pool->share_buckets, SP_SHARE_WINDOW_SEC, now,
                             difficulty);
    }
    pthread_mutex_unlock(&pool->stats_lock);
}

void sp_pool_node_info(struct sp_pool *pool, struct sp_node_info *out)
{
    struct sp_node_info cached;
    struct sp_rpc_client rpc;
    int fresh;

    if (pool == NULL || out == NULL) {
        return;
    }
    sp_pool_rpc_copy(pool, &rpc);
    pthread_mutex_lock(&pool->node_info_lock);
    cached = pool->node_info;
    fresh = cached.valid && time(NULL) - cached.fetched < 7;
    pthread_mutex_unlock(&pool->node_info_lock);
    if (fresh || !pool->rpc_ok || rpc.host[0] == '\0') {
        *out = cached;
        return;
    }

    {
        struct sp_node_info ni = cached; /* keep the previous value on failure */
        char err[256];
        struct json_object *res = sp_rpc_call(&rpc, "getmininginfo", "[]", err,
                                              sizeof(err));
        if (res != NULL) {
            struct json_object *v = NULL;
            if (json_object_object_get_ex(res, "networkhashps", &v)) {
                ni.networkhashps = json_object_get_double(v);
            }
            if (json_object_object_get_ex(res, "difficulty", &v)) {
                ni.difficulty = json_object_get_double(v);
            }
            if (json_object_object_get_ex(res, "blocks", &v)) {
                ni.blocks = (uint64_t)json_object_get_int64(v);
            }
            json_object_put(res);
        }
        res = sp_rpc_call(&rpc, "getnetworkinfo", "[]", err, sizeof(err));
        if (res != NULL) {
            struct json_object *v = NULL;
            if (json_object_object_get_ex(res, "subversion", &v) &&
                json_object_get_string(v) != NULL) {
                snprintf(ni.subversion, sizeof(ni.subversion), "%s",
                         json_object_get_string(v));
            }
            if (json_object_object_get_ex(res, "connections", &v)) {
                ni.connections = json_object_get_int(v);
            }
            json_object_put(res);
        }
        ni.valid = 1;
        ni.fetched = time(NULL);
        pthread_mutex_lock(&pool->node_info_lock);
        pool->node_info = ni;
        pthread_mutex_unlock(&pool->node_info_lock);
        *out = ni;
    }
}

void sp_pool_note_best(struct sp_pool *pool, double difficulty,
                      const uint8_t hash[SP_SHA256_LEN])
{
    pthread_mutex_lock(&pool->stats_lock);
    if (difficulty > pool->best_difficulty) {
        pool->best_difficulty = difficulty;
        memcpy(pool->best_hash, hash, SP_SHA256_LEN);
    }
    pthread_mutex_unlock(&pool->stats_lock);
}

void sp_pool_note_block(struct sp_pool *pool, uint64_t height, const char *hash_hex,
                       const char *miner, double difficulty, int submitted)
{
    pthread_mutex_lock(&pool->stats_lock);
    {
        struct sp_block_record *b = &pool->blocks[pool->block_next];
        memset(b, 0, sizeof(*b));
        b->height = height;
        snprintf(b->hash, sizeof(b->hash), "%s", hash_hex);
        snprintf(b->miner, sizeof(b->miner), "%s", miner);
        b->difficulty = difficulty;
        b->found = time(NULL);
        b->submitted = submitted;
        pool->block_next = (pool->block_next + 1) % SP_BLOCK_HISTORY;
        if (pool->block_count < SP_BLOCK_HISTORY) {
            pool->block_count++;
        }
        pool->blocks_found++;
    }
    pthread_mutex_unlock(&pool->stats_lock);
}

void sp_pool_block_mark(struct sp_pool *pool, const char *hash_hex, int submitted)
{
    if (pool == NULL || hash_hex == NULL) {
        return;
    }
    pthread_mutex_lock(&pool->stats_lock);
    for (size_t i = 0; i < pool->block_count && i < SP_BLOCK_HISTORY; i++) {
        if (strcmp(pool->blocks[i].hash, hash_hex) == 0) {
            pool->blocks[i].submitted = submitted;
            break;
        }
    }
    pthread_mutex_unlock(&pool->stats_lock);
}

/* Reward column units: the panel expects coin units. XEC has 2 decimals,
 * every other supported coin 8. */
static double block_reward_units(const char *symbol, uint64_t coinbase_value)
{
    if (symbol != NULL && strncmp(symbol, "XEC", 3) == 0) {
        return (double)coinbase_value / 100.0;
    }
    return (double)coinbase_value / 1e8;
}

void sp_pool_submit_block(struct sp_pool *pool, struct sp_block_candidate *cand,
                          const char *worker)
{
    if (pool == NULL || cand == NULL) {
        if (cand != NULL) {
            sp_block_candidate_free(cand);
        }
        return;
    }
    sp_pool_note_block(pool, cand->height, cand->hash, worker,
                       cand->network_difficulty, 0);
    if (pool->db != NULL) {
        struct sp_db_block_forensics fx;

        (void)sp_db_record_block(pool->db, pool->coin->pool_id, pool->coin->symbol,
                                 cand->height, cand->network_difficulty, worker,
                                 "pending",
                                 block_reward_units(pool->coin->symbol,
                                                    cand->coinbase_value),
                                 cand->hash);
        /* Persist the template context immediately: if the process dies
         * before submitblock answers, the row still says which prevhash /
         * ntime / template the block was built on. */
        memset(&fx, 0, sizeof(fx));
        fx.prevhash = cand->prevhash;
        fx.ntime = cand->ntime;
        fx.template_id = cand->template_id;
        fx.found_at = cand->found_at;
        (void)sp_db_update_block_forensics(pool->db, pool->coin->pool_id,
                                           cand->hash, &fx);
    }
    if (pool->block_submit != NULL && !pool->test_mode) {
        sp_blocksubmit_enqueue(pool->block_submit, cand, worker);
    } else {
        /* No pipeline (test mode or disabled): keep the find recorded. */
        sp_block_candidate_free(cand);
    }
}

static void record_block(struct sp_pool *pool, const struct sp_job *j,
                         const struct sp_share_result *r, int submitted,
                         const char *worker)
{
    char hash_hex[65];
    struct sp_target t;

    sp_hash_to_target(r->hash, &t);
    sp_hex_encode(t.be, SP_SHA256_LEN, hash_hex);
    sp_pool_note_block(pool, j->height, hash_hex, worker, j->network_difficulty,
                       submitted);
}

static void handle_submit(struct sp_session *s, json_object *id, json_object *params)
{
    struct sp_job *jp = &s->job_cache;
    struct sp_share_result r;
    struct sp_target share_target;
    const char *worker;
    const char *job_id;
    const char *en2;
    const char *ntime;
    const char *nonce;
    const char *vbits = NULL;
    char my_worker[SP_MAX_WORKER];
    char my_useragent[256];
    double my_difficulty;
    size_t my_en2_size;
    uint8_t my_en1[SP_EN1_SIZE];
    int my_version_rolling;
    uint32_t my_mask;
    int authorized;
    int subscribed;
    int rc;

    TM_T0();
    pthread_mutex_lock(&s->pool->sessions_lock);
    memcpy(my_worker, s->worker, sizeof(my_worker));
    my_worker[sizeof(my_worker) - 1] = '\0';
    memcpy(my_useragent, s->useragent, sizeof(my_useragent));
    my_useragent[sizeof(my_useragent) - 1] = '\0';
    my_difficulty = s->difficulty;
    my_en2_size = s->en2_size;
    memcpy(my_en1, s->en1, sizeof(my_en1));
    my_version_rolling = s->version_rolling;
    my_mask = s->version_mask;
    authorized = atomic_load(&s->authorized);
    subscribed = atomic_load(&s->subscribed);
    pthread_mutex_unlock(&s->pool->sessions_lock);
    TM_MARK(SP_TM_SHARE_LOCK);
    /* In-flight shares may still carry a difficulty from before a recent
     * retarget; accept the lowest one still inside the grace window. */
    my_difficulty = difficulty_with_grace(s, my_difficulty);

    if (!subscribed || !authorized) {
        send_error(s, id, 24, "Unauthorized worker");
        sp_pool_stat_inc(s->pool, 1);
        return;
    }
    if (params == NULL || json_object_array_length(params) < 5 ||
        json_object_array_length(params) > 6) {
        send_error(s, id, -32602, "Invalid params");
        return;
    }
    /* The five mandatory fields must be strings; the optional version_bits
     * (6th) is ignored when it is not a string, like the Go pool. */
    for (size_t i = 0; i < 5; i++) {
        json_object *v = json_object_array_get_idx(params, i);
        if (v == NULL || !json_object_is_type(v, json_type_string)) {
            send_error(s, id, -32602, "Invalid params");
            return;
        }
    }
    worker = json_object_get_string(json_object_array_get_idx(params, 0));
    job_id = json_object_get_string(json_object_array_get_idx(params, 1));
    en2 = json_object_get_string(json_object_array_get_idx(params, 2));
    ntime = json_object_get_string(json_object_array_get_idx(params, 3));
    nonce = json_object_get_string(json_object_array_get_idx(params, 4));
    if (json_object_array_length(params) == 6) {
        json_object *v = json_object_array_get_idx(params, 5);
        if (v != NULL && json_object_is_type(v, json_type_string)) {
            vbits = json_object_get_string(v);
        }
    }

    if (strcmp(worker, my_worker) != 0) {
        __atomic_add_fetch(&s->rejected, 1, __ATOMIC_RELAXED);
        sp_pool_stat_inc(s->pool, 1);
        send_error(s, id, 24, "Unauthorized worker");
        return;
    }
    if (sp_job_manager_snapshot_cached(&s->pool->job, &s->job_cache,
                                       &s->job_cache_seq, &s->job_cache_valid) != 0) {
        send_error(s, id, 21, "Job not found");
        sp_pool_stat_inc(s->pool, 2);
        return;
    }
    TM_MARK(SP_TM_SHARE_JOB);
    if (!s->target_cache_valid || s->target_cache_diff != my_difficulty) {
        if (sp_difficulty_to_target(my_difficulty, &s->target_cache) != 0) {
            send_error(s, id, 20, "Invalid difficulty");
            return;
        }
        s->target_cache_diff = my_difficulty;
        s->target_cache_valid = 1;
    }
    share_target = s->target_cache;
    TM_MARK(SP_TM_SHARE_TARGET);
    rc = sp_share_validate_cached(jp, &share_target, my_en1, sizeof(my_en1),
                                  job_id, en2, ntime, nonce, vbits, my_en2_size,
                                  my_version_rolling && s->pool->coin->version_rolling,
                                  (my_version_rolling && s->pool->coin->version_rolling)
                                      ? my_mask
                                      : 0,
                                  &s->share_cache, &r);
    TM_MARK(SP_TM_SHARE_VALIDATE);
    if (rc != 0) {
        __atomic_add_fetch(&s->rejected, 1, __ATOMIC_RELAXED);
        SP_LOGW(s->pool->log,
                "share rejected coin=%s worker=%s job=%s rc=%d reason=%s diff=%.9g",
                s->pool->coin->symbol, my_worker, job_id, rc, r.reason, my_difficulty);
        if (rc == 21) {
            sp_pool_stat_inc(s->pool, 2);
        } else if (rc == 23) {
            sp_pool_stat_inc(s->pool, 3);
        } else {
            sp_pool_stat_inc(s->pool, 4);
        }
        if (sp_share_error_counts_for_ban(rc)) {
            s->invalid_count++;
        }
        if (s->pool->coin->banning_enabled &&
            s->invalid_count >= s->pool->coin->invalid_shares_threshold) {
            pool_ban(s->pool, s->ip, s->pool->coin->ban_duration_s);
            atomic_store(&s->closing, 1);
        }
        send_error(s, id, rc, r.reason);
        return;
    }
    {
        int dup;
        pthread_mutex_lock(&s->pool->dups_lock);
        dup = sp_dup_check_and_add_ex(&s->pool->dups, my_en1, sizeof(my_en1), job_id,
                                      &r);
        pthread_mutex_unlock(&s->pool->dups_lock);
        if (dup) {
            __atomic_add_fetch(&s->rejected, 1, __ATOMIC_RELAXED);
            sp_pool_stat_inc(s->pool, 5);
            SP_LOGW(s->pool->log,
                    "share duplicate coin=%s session=%llu id=%s worker=%s job=%s nonce=%s (acked, not credited)",
                    s->pool->coin->symbol, (unsigned long long)s->id,
                    id != NULL ? json_object_to_json_string_ext(
                                     id, JSON_C_TO_STRING_PLAIN)
                               : "null",
                    my_worker, job_id, nonce);
            /* Same as the Go pool: acknowledge duplicates so miners that retry
               on error stop resubmitting, but never credit them twice. */
            send_result_bool(s, id, 1);
            /* Mitigation for stuck firmware that keeps replaying one cached
               share: follow the ack with fresh work (clean job), but bounded.
               Repeating it on every duplicate is self-defeating: a clean
               restart of the same job makes a deterministic ASIC scan
               re-find the same share at the same nonce forever. Send at most
               one nudge per share fingerprint and per cooldown, and shift
               ntime when the job is the same so the scan space changes. */
            {
                struct sp_job cur;
                if (sp_job_manager_snapshot(&s->pool->job, &cur) == 0 &&
                    sp_dup_notify_should_send(&s->dup_notify, job_id, nonce,
                                              time(NULL))) {
                    if (strcmp(cur.id, job_id) == 0 && cur.ntime < UINT32_MAX) {
                        cur.ntime++;
                    }
                    send_notify(s, &cur, 1);
                }
            }
            return;
        }
    }
    TM_MARK(SP_TM_SHARE_DUP);

    __atomic_add_fetch(&s->accepted, 1, __ATOMIC_RELAXED);
    send_result_bool(s, id, 1);
    TM_MARK(SP_TM_SHARE_ACK);
    sp_pool_stat_inc(s->pool, 0);
    SP_LOGD(s->pool->log,
            "share accepted coin=%s worker=%s height=%llu job=%s diff=%.9g actual=%.9g",
            s->pool->coin->symbol, my_worker, (unsigned long long)jp->height, jp->id,
            my_difficulty, r.actual_difficulty);
    sp_pool_note_best(s->pool, r.actual_difficulty, r.hash);
    sp_pool_note_share_sample(s->pool, my_worker, my_difficulty,
                              r.actual_difficulty);
    if (!s->difficulty_overridden) {
        struct sp_vardiff_result vr;
        if (sp_vardiff_on_share(&s->vardiff, time(NULL), 0, &vr) == 1 && vr.changed) {
            pthread_mutex_lock(&s->pool->sessions_lock);
            note_difficulty_change(s, s->difficulty, vr.new_diff);
            s->difficulty = vr.new_diff;
            pthread_mutex_unlock(&s->pool->sessions_lock);
            send_difficulty_update(s, vr.new_diff);
            SP_LOGI(s->pool->log,
                    "vardiff session=%llu old=%.9g new=%.9g interval=%.2fs",
                    (unsigned long long)s->id, vr.old_diff, vr.new_diff, vr.interval);
        }
    }
    TM_MARK(SP_TM_SHARE_STATS);

    {
        char hash_hex[65];
        struct sp_target t;
        sp_hash_to_target(r.hash, &t);
        sp_hex_encode(t.be, SP_SHA256_LEN, hash_hex);
        if (s->pool->db != NULL) {
            sp_db_record_share(s->pool->db, s->pool->coin->pool_id,
                               s->pool->coin->symbol, jp->height, my_difficulty,
                               r.actual_difficulty, jp->network_difficulty, my_worker,
                               my_worker, my_useragent, s->ip, "stratum", hash_hex);
        }
        if (r.is_block) {
            struct sp_block_candidate cand;
            char berr[256];

            if (sp_job_build_block(&s->pool->job, jp, my_en1, sizeof(my_en1),
                                   r.en2, r.en2_len, r.ntime, r.nonce, r.version,
                                   &cand, berr, sizeof(berr)) == 0) {
                SP_LOGI(s->pool->log,
                        "block found coin=%s height=%llu hash=%s worker=%s: queued",
                        s->pool->coin->symbol, (unsigned long long)cand.height,
                        cand.hash, my_worker);
                sp_pool_submit_block(s->pool, &cand, my_worker);
            } else {
                /* Even when the template is gone, keep the find visible. */
                SP_LOGE(s->pool->log,
                        "block found but not assemblable coin=%s height=%llu worker=%s: %s",
                        s->pool->coin->symbol, (unsigned long long)jp->height,
                        my_worker, berr);
                record_block(s->pool, jp, &r, 0, my_worker);
                if (s->pool->db != NULL) {
                    sp_db_record_block(s->pool->db, s->pool->coin->pool_id,
                                       s->pool->coin->symbol, jp->height,
                                       jp->network_difficulty, my_worker, "failed",
                                       0.0, hash_hex);
                }
            }
        }
    }
    TM_MARK(SP_TM_SHARE_DB);
    TM_END(SP_TM_SHARE_TOTAL);
}

static void handle_configure(struct sp_session *s, json_object *id, json_object *params)
{
    json_object *result = json_object_new_object();
    int wants_vr = 0;
    uint32_t requested = 0;
    int have_request = 0;

    if (result == NULL) {
        return;
    }
    if (params != NULL && json_object_array_length(params) >= 1) {
        json_object *exts = json_object_array_get_idx(params, 0);
        if (exts != NULL && json_object_is_type(exts, json_type_array)) {
            for (size_t i = 0; i < json_object_array_length(exts); i++) {
                json_object *e = json_object_array_get_idx(exts, i);
                const char *name;

                if (e == NULL || !json_object_is_type(e, json_type_string)) {
                    continue;
                }
                name = json_object_get_string(e);
                if (strcmp(name, "version-rolling") == 0) {
                    wants_vr = 1;
                } else if (strcmp(name, "subscribe-extranonce") == 0) {
                    /* Acked like mining.extranonce.subscribe; this pool has no
                     * dynamic extranonce to announce mid-session. */
                    json_object_object_add(result, name, json_object_new_boolean(1));
                } else {
                    /* BIP310: every requested extension gets an answer key;
                     * unsupported ones (minimum-difficulty included) are false. */
                    json_object_object_add(result, name, json_object_new_boolean(0));
                }
            }
        }
    }
    if (params != NULL && json_object_array_length(params) >= 2) {
        json_object *opts = json_object_array_get_idx(params, 1);
        json_object *mask = NULL;
        if (opts != NULL && json_object_is_type(opts, json_type_object) &&
            json_object_object_get_ex(opts, "version-rolling.mask", &mask) &&
            json_object_is_type(mask, json_type_string)) {
            const char *ms = json_object_get_string(mask);
            const char *digits = ms;
            char *endp = NULL;
            unsigned long v;

            if (digits != NULL && digits[0] == '0' &&
                (digits[1] == 'x' || digits[1] == 'X')) {
                digits += 2;
            }
            if (digits != NULL && *digits != '\0') {
                int hex_ok = 1;

                /* Reject sign/whitespace: strtoul("-1") wraps on 32-bit long. */
                for (const char *p = digits; *p != '\0'; p++) {
                    if (!isxdigit((unsigned char)*p)) {
                        hex_ok = 0;
                        break;
                    }
                }
                errno = 0;
                v = hex_ok ? strtoul(digits, &endp, 16) : 0;
                if (hex_ok && errno == 0 && endp != digits && *endp == '\0' &&
                    v <= 0xffffffffUL) {
                    requested = (uint32_t)v;
                    have_request = 1;
                }
            }
        }
    }
    if (wants_vr && s->pool->coin->version_rolling) {
        char mask[9];
        uint32_t effective = s->pool->coin->version_mask;
        struct sp_job base;
        if (have_request) {
            effective &= requested;
        }
        /* Never advertise a bit the daemon already fixed in the template
         * version (DigiByte v9.26.3 sets 0x00800000, inside the BIP320 mask).
         * A miner rolling such a bit either drops a consensus-required bit or
         * corrupts its ASICBoost work space. The Go reference does mask &^=
         * baseVersion for the same reason. No fallback: an empty mask means
         * "nothing is free to roll", which is the honest answer. */
        if (sp_job_manager_snapshot(&s->pool->job, &base) == 0) {
            effective &= ~base.version;
        }
        s->version_rolling = 1;
        s->version_mask = effective;
        snprintf(mask, sizeof(mask), "%08x", effective);
        json_object_object_add(result, "version-rolling",
                               json_object_new_boolean(1));
        json_object_object_add(result, "version-rolling.mask",
                               json_object_new_string(mask));
        /* Honest count: the effective mask can have fewer than 2 bits (miner
         * request, or bits already fixed by the daemon version). */
        json_object_object_add(result, "version-rolling.min-bit-count",
                               json_object_new_int(__builtin_popcount(effective)));
    } else {
        json_object_object_add(result, "version-rolling",
                               json_object_new_boolean(0));
    }
    send_response(s, id, result, NULL);
    json_object_put(result);
}

static void handle_suggest_difficulty(struct sp_session *s, json_object *id,
                                      json_object *params)
{
    if (params != NULL && json_object_array_length(params) >= 1 &&
        s->pool->coin->allow_miner_override) {
        json_object *v = json_object_array_get_idx(params, 0);
        /* Miners send the suggested difficulty as either a JSON int or a
         * double (e.g. [1024] vs [1024.0]); accept both. */
        if (v != NULL && (json_object_is_type(v, json_type_double) ||
                          json_object_is_type(v, json_type_int))) {
            double d = json_object_get_double(v);
            if (d >= s->pool->coin->vardiff_min && d <= s->pool->coin->vardiff_max) {
                pthread_mutex_lock(&s->pool->sessions_lock);
                note_difficulty_change(s, s->difficulty, d);
                s->difficulty = d;
                s->difficulty_overridden = 1;
                pthread_mutex_unlock(&s->pool->sessions_lock);
                send_difficulty_update(s, d);
            }
        }
    }
    send_result_bool(s, id, 1);
}

static void session_handle_message(struct sp_session *s, json_object *req, const char *raw,
                                   size_t raw_len)
{
    json_object *id = NULL;
    json_object *method = NULL;
    json_object *params = NULL;
    const char *m;

    (void)raw;
    (void)raw_len;

    if (!json_object_is_type(req, json_type_object)) {
        send_error(s, NULL, -32600, "Invalid request");
        s->invalid_count++;
        return;
    }
    (void)json_object_object_get_ex(req, "id", &id);
    if (!json_object_object_get_ex(req, "method", &method) ||
        !json_object_is_type(method, json_type_string)) {
        send_error(s, id, -32600, "Invalid request");
        s->invalid_count++;
        return;
    }
    (void)json_object_object_get_ex(req, "params", &params);
    if (params != NULL && !json_object_is_type(params, json_type_array) &&
        !json_object_is_type(params, json_type_object)) {
        send_error(s, id, -32602, "Invalid params");
        return;
    }
    m = json_object_get_string(method);

    if (strcmp(m, "mining.subscribe") == 0) {
        handle_subscribe(s, id, params);
    } else if (strcmp(m, "mining.authorize") == 0) {
        handle_authorize(s, id, params);
    } else if (strcmp(m, "mining.submit") == 0) {
        handle_submit(s, id, params);
    } else if (strcmp(m, "mining.configure") == 0) {
        handle_configure(s, id, params);
    } else if (strcmp(m, "mining.suggest_difficulty") == 0) {
        handle_suggest_difficulty(s, id, params);
    } else if (strcmp(m, "mining.extranonce.subscribe") == 0) {
        send_result_bool(s, id, 1);
    } else if (strcmp(m, "mining.ping") == 0) {
        /* Keepalive some miners send; the Go reference answers "pong". */
        json_object *pong = json_object_new_string("pong");
        send_response(s, id, pong, NULL);
        json_object_put(pong);
    } else if (strcmp(m, "mining.get_transactions") == 0) {
        json_object *empty = json_object_new_array();
        send_response(s, id, empty, NULL);
        json_object_put(empty);
    } else {
        send_error(s, id, -32601, "Method not found");
    }
}

static void session_handle_line(struct sp_session *s, const char *line, size_t len)
{
    json_tokener *tok;
    json_object *req = NULL;
    enum json_tokener_error jerr;
    size_t end = 0;

    /* rate limit: inbound messages per second per session (configurable;
     * the default 100 caps one session at 100 shares/s, which at diff 65536
     * is ~28.6 PH/s) */
    {
        time_t now = time(NULL);
        int limit = s->pool->coin->rate_limit > 0 ? s->pool->coin->rate_limit : 100;

        if (now != s->rate_window) {
            s->rate_window = now;
            s->rate_count = 0;
        }
        if (++s->rate_count > (unsigned)limit) {
            /* QW-03: during the ramp-up, a fast miner must not be
             * disconnected. Bump the difficulty (at most once per second) and
             * drop the excess message; the miner keeps the connection and
             * converges in seconds instead of dying at the first burst. */
            int ramp = !s->difficulty_overridden &&
                       s->pool->coin->vardiff_enabled &&
                       now - s->connected_at <= SP_RATE_GRACE_SEC;
            if (ramp) {
                if (now != s->rate_bump_last) {
                    struct sp_vardiff_result vr;

                    s->rate_bump_last = now;
                    if (sp_vardiff_force(&s->vardiff, now, SP_RATE_BUMP_FACTOR,
                                         &vr) == 1 &&
                        vr.changed) {
                        pthread_mutex_lock(&s->pool->sessions_lock);
                        note_difficulty_change(s, s->difficulty, vr.new_diff);
                        s->difficulty = vr.new_diff;
                        pthread_mutex_unlock(&s->pool->sessions_lock);
                        send_difficulty_update(s, vr.new_diff);
                        SP_LOGW(s->pool->log,
                                "rate limit ramp-up coin=%s session=%llu: difficulty %.9g -> %.9g",
                                s->pool->coin->symbol, (unsigned long long)s->id,
                                vr.old_diff, vr.new_diff);
                    }
                }
                s->rate_dropped++;
                return;
            }
            send_error(s, NULL, 20, "Rate limit exceeded");
            atomic_store(&s->closing, 1);
            return;
        }
    }

    tok = json_tokener_new();
    if (tok == NULL) {
        return;
    }
    json_tokener_set_flags(tok, JSON_TOKENER_STRICT);
    req = json_tokener_parse_ex(tok, line, (int)len);
    jerr = json_tokener_get_error(tok);
    end = json_tokener_get_parse_end(tok);
    if (jerr != json_tokener_success || req == NULL) {
        send_error(s, NULL, -32700, "Parse error");
        s->invalid_count++;
        if (s->pool->coin->banning_enabled &&
            s->invalid_count >= s->pool->coin->invalid_shares_threshold) {
            pool_ban(s->pool, s->ip, s->pool->coin->ban_duration_s);
            atomic_store(&s->closing, 1);
        }
    } else {
        int trailing_ok = 1;
        for (size_t i = end; i < len; i++) {
            if (!isspace((unsigned char)line[i])) {
                trailing_ok = 0;
                break;
            }
        }
        if (!trailing_ok) {
            send_error(s, NULL, -32700, "Parse error");
            s->invalid_count++;
        } else {
            session_handle_message(s, req, line, len);
        }
        json_object_put(req);
    }
    json_tokener_free(tok);
}

static void session_feed(struct sp_session *s, const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (atomic_load(&s->closing) && s->line_len == 0) {
            /* keep draining until the peer closes; nothing to parse */
            continue;
        }
        if (c == '\n') {
            size_t n = s->line_len;
            if (n > 0 && s->line[n - 1] == '\r') {
                n--;
            }
            if (n == 0) {
                /* Empty message: the Go reference read loop skips it instead
                 * of treating it as a parse error. Miners send bare newlines
                 * as keepalives and must not be banned for that. */
                s->line_len = 0;
                continue;
            }
            s->line[n] = '\0';
            session_handle_line(s, s->line, n);
            s->line_len = 0;
            continue;
        }
        if (s->line_len == 0) {
            s->line_started = mono_now();
        }
        if (s->line_len >= SP_MAX_LINE) {
            send_error(s, NULL, -32600, "Line too long");
            atomic_store(&s->closing, 1);
            s->line_len = 0;
            continue;
        }
        s->line[s->line_len++] = c;
    }
}

/* ------------------------------------------------------------------ */
/* Session lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void session_free(struct sp_session *s)
{
    if (s == NULL) {
        return;
    }
    if (s->tls && s->tls_session != NULL) {
        sp_tls_session_close(s->tls_session);
    }
    if (s->fd >= 0) {
        close(s->fd);
    }
    if (s->wake_fd >= 0) {
        close(s->wake_fd);
    }
    free(s->out);
    pthread_mutex_destroy(&s->write_lock);
    free(s);
}

static void session_mark_activity(struct sp_session *s)
{
    __atomic_store_n(&s->last_activity, (long long)mono_now(), __ATOMIC_RELAXED);
}

static long long session_last_activity(struct sp_session *s)
{
    return __atomic_load_n(&s->last_activity, __ATOMIC_RELAXED);
}

static int pool_try_add_session(struct sp_pool *pool, struct sp_session *s);

/* Create and register a session for an accepted fd. Returns NULL on failure
 * (the fd is closed). in_loop sessions are owned by an epoll loop; the rest
 * run on their own thread. */
static struct sp_session *session_new(struct sp_pool *pool, int fd, int tls,
                                      int in_loop, int sv2)
{
    struct sp_session *s;
    char ip[64];
    int one = 1;

    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    peer_ip(fd, ip, sizeof(ip));
    if (pool_is_banned(pool, ip)) {
        close(fd);
        return NULL;
    }
    s = calloc(1, sizeof(*s));
    if (s == NULL) {
        close(fd);
        return NULL;
    }
    s->fd = fd;
    s->tls = tls;
    s->pool = pool;
    s->in_loop = in_loop;
    s->sv2 = sv2;
    s->wake_fd = -1;
    if (!in_loop) {
        /* Thread-owned sessions poll with a timeout: a wakeup fd turns a
         * queued mining.notify (or any cross-thread write) into an immediate
         * wakeup instead of waiting for the next poll timeout. */
        s->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }
    s->connected_at = time(NULL);
    s->difficulty = pool->coin->initial_difficulty;
    s->version_mask = pool->coin->version_mask;
    s->en2_size = (size_t)pool->coin->extranonce2_size;
    sp_vardiff_init(&s->vardiff, pool->coin->vardiff_enabled,
                    pool->coin->vardiff_min, pool->coin->vardiff_max,
                    pool->coin->vardiff_target_time,
                    pool->coin->vardiff_retarget_time,
                    pool->coin->initial_difficulty);
    s->id = __atomic_add_fetch(&g_session_counter, 1, __ATOMIC_RELAXED);
    snprintf(s->ip, sizeof(s->ip), "%s", ip);
    session_mark_activity(s);
    sp_share_cache_init(&s->share_cache);
    if (pthread_mutex_init(&s->write_lock, NULL) != 0) {
        /* write_lock was never initialized: do not run session_free
         * (it would destroy an uninitialized mutex). No TLS session
         * exists yet either, but the wake eventfd was already created. */
        if (s->wake_fd >= 0) {
            close(s->wake_fd);
        }
        close(fd);
        free(s);
        return NULL;
    }
    if (!in_loop) {
        session_set_timeouts(fd, 60, 10);
    }
    if (pool_try_add_session(pool, s) != 0) {
        session_free(s);
        return NULL;
    }
    return s;
}

/* ------------------------------------------------------------------ */
/* Epoll loop (plain Stratum V1)                                       */
/* ------------------------------------------------------------------ */

static void loop_set_events(struct sp_v1_loop *L, struct sp_session *s,
                            int want_write)
{
    uint32_t mask = EPOLLIN | EPOLLET | EPOLLRDHUP;

    if (want_write) {
        mask |= EPOLLOUT;
    }
    if (mask == s->ev_mask) {
        return;
    }
    if (sp_ev_mod(L->ev, s->fd, mask, &s->watch) == 0) {
        s->ev_mask = mask;
    }
}

static void loop_flush(struct sp_v1_loop *L, struct sp_session *s)
{
    int want;

    pthread_mutex_lock(&s->write_lock);
    while (s->out_len > s->out_off) {
        ssize_t n = send(s->fd, s->out + s->out_off, s->out_len - s->out_off,
                         MSG_NOSIGNAL);

        if (n > 0) {
            s->out_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        atomic_store(&s->closing, 1);
        break;
    }
    if (s->out_off == s->out_len) {
        s->out_off = 0;
        s->out_len = 0;
    }
    want = s->out_len > s->out_off;
    pthread_mutex_unlock(&s->write_lock);
    loop_set_events(L, s, want);
}

static void loop_session_close(struct sp_v1_loop *L, struct sp_session *s)
{
    if (s->loop_prev != NULL) {
        s->loop_prev->loop_next = s->loop_next;
    } else {
        L->sessions = s->loop_next;
    }
    if (s->loop_next != NULL) {
        s->loop_next->loop_prev = s->loop_prev;
    }
    s->loop_prev = NULL;
    s->loop_next = NULL;
    if (L->session_count > 0) {
        L->session_count--;
    }
    loop_flush(L, s); /* best effort: deliver the last response */
    sp_ev_del(L->ev, s->fd);
    s->ev_mask = 0;
    session_unlink_and_release(L->pool, s);
}

static void loop_session_read(struct sp_v1_loop *L, struct sp_session *s)
{
    char buf[8192];

    (void)L;
    for (;;) {
        ssize_t n = recv(s->fd, buf, sizeof(buf), 0);

        if (n > 0) {
            session_mark_activity(s);
            session_feed(s, buf, (size_t)n);
            if (atomic_load(&s->closing)) {
                return;
            }
            continue;
        }
        if (n == 0) {
            atomic_store(&s->closing, 1);
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }
        atomic_store(&s->closing, 1);
        return;
    }
}

static void loop_accept(struct sp_v1_loop *L)
{
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t slen = sizeof(ss);
        int fd = accept4(L->listen_fd, (struct sockaddr *)&ss, &slen,
                         SOCK_CLOEXEC | SOCK_NONBLOCK);
        struct sp_session *s;

        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS ||
                errno == ENOMEM) {
                /* Out of descriptors/memory: the pending connection stays in
                 * the backlog. With edge-triggered epoll there is no new edge
                 * for it, so the timer path retries rather than stalling the
                 * listener forever. */
                L->accept_retry = 1;
            } else {
                L->accept_retry = 0; /* EAGAIN: backlog drained */
            }
            break;
        }
        s = session_new(L->pool, fd, 0, 1, 0);
        if (s == NULL) {
            continue;
        }
        s->loop = L;
        s->watch.kind = SP_WATCH_SESSION;
        s->watch.obj = s;
        s->loop_next = L->sessions;
        if (L->sessions != NULL) {
            L->sessions->loop_prev = s;
        }
        L->sessions = s;
        L->session_count++;
        if (sp_ev_add(L->ev, s->fd, EPOLLIN | EPOLLET | EPOLLRDHUP,
                      &s->watch) != 0) {
            loop_session_close(L, s);
            continue;
        }
        s->ev_mask = EPOLLIN | EPOLLET | EPOLLRDHUP;
        {
            size_t cnt;

            pthread_mutex_lock(&L->pool->sessions_lock);
            cnt = L->pool->session_count;
            pthread_mutex_unlock(&L->pool->sessions_lock);
            SP_LOGI(L->pool->log, "connection coin=%s ip=%s tls=0 sessions=%zu",
                    L->pool->coin->symbol, s->ip, cnt);
        }
    }
}

static void loop_timers(struct sp_v1_loop *L)
{
    time_t now = mono_now();
    struct sp_session *s = L->sessions;

    while (s != NULL) {
        struct sp_session *next = s->loop_next;
        int idle = L->pool->coin->conn_timeout_s > 0 &&
                   now - (time_t)session_last_activity(s) >=
                       L->pool->coin->conn_timeout_s;
        int slow = s->line_len > 0 && now - s->line_started > 30;

        if (slow) {
            SP_LOGW(L->pool->log, "dropping slow client ip=%s (partial line >30s)",
                    s->ip);
        }
        if (atomic_load(&s->closing) || idle || slow) {
            loop_session_close(L, s);
        }
        s = next;
    }
}

static void *v1_loop_thread(void *arg)
{
    struct sp_v1_loop *L = arg;

    L->listen_watch.kind = SP_WATCH_LISTEN;
    L->listen_watch.obj = L;
    L->wake_watch.kind = SP_WATCH_WAKE;
    L->wake_watch.obj = L;
    if (sp_ev_add(L->ev, L->listen_fd, EPOLLIN | EPOLLET, &L->listen_watch) != 0 ||
        sp_ev_add(L->ev, sp_ev_wake_fd(L->ev), EPOLLIN | EPOLLET,
                  &L->wake_watch) != 0) {
        return NULL;
    }
    L->last_timer = mono_now();
    while (!__atomic_load_n(&L->pool->shutdown, __ATOMIC_RELAXED)) {
        int n = sp_ev_wait(L->ev, 250);

        if (n < 0) {
            break;
        }
        for (int i = 0; i < n; i++) {
            struct sp_loop_watch *w = sp_ev_ptr(L->ev, i);
            uint32_t evs = sp_ev_events(L->ev, i);
            struct sp_session *s;

            if (w == NULL) {
                continue;
            }
            if (w->kind == SP_WATCH_LISTEN) {
                loop_accept(L);
                continue;
            }
            if (w->kind == SP_WATCH_WAKE) {
                sp_ev_drain_wake(L->ev);
                for (s = L->sessions; s != NULL; s = s->loop_next) {
                    loop_flush(L, s);
                }
                continue;
            }
            s = w->obj;
            if ((evs & (EPOLLERR | EPOLLHUP)) != 0) {
                atomic_store(&s->closing, 1);
            }
            if ((evs & EPOLLOUT) != 0) {
                loop_flush(L, s);
            }
            if ((evs & (EPOLLIN | EPOLLRDHUP)) != 0) {
                loop_session_read(L, s);
            }
            if (atomic_load(&s->closing)) {
                loop_session_close(L, s);
            }
        }
        {
            time_t now = mono_now();

            if (now != L->last_timer) {
                L->last_timer = now;
                if (L->accept_retry) {
                    loop_accept(L);
                }
                loop_timers(L);
            }
        }
    }
    while (L->sessions != NULL) {
        struct sp_session *s = L->sessions;

        atomic_store(&s->closing, 1);
        loop_session_close(L, s);
    }
    sp_ev_del(L->ev, L->listen_fd);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Session thread (TLS / Stratum V2)                                   */
/* ------------------------------------------------------------------ */

static void *session_thread(void *arg)
{
    struct sp_session *s = arg;
    struct sp_pool *pool = s->pool;
    char buf[4096];
    char err[256];
    int tls_ok = !s->tls;

    s->owner = pthread_self();
    session_mark_activity(s);
    if (s->tls) {
        void *tls_session = NULL;
        /* Handshake gets its own short timeout (tls.c also enforces a deadline). */
        session_set_timeouts(s->fd, 10, 10);
        if (sp_tls_accept(pool->tls_ctx, s->fd, &tls_session, err, sizeof(err)) != 0) {
            SP_LOGW(pool->log, "TLS handshake failed from %s: %s", s->ip, err);
            atomic_store(&s->closing, 1);
        } else {
            s->tls_session = tls_session;
            tls_ok = 1;
            atomic_store_explicit(&s->tls_ready, 1, memory_order_release);
        }
        session_set_timeouts(s->fd, 60, 10);
    }

    while (tls_ok && !atomic_load(&s->closing) &&
           !__atomic_load_n(&pool->shutdown, __ATOMIC_RELAXED)) {
        struct pollfd pfd[2] = {
            {.fd = s->fd, .events = POLLIN},
            {.fd = s->wake_fd, .events = POLLIN},
        };
        nfds_t nfds = s->wake_fd >= 0 ? 2 : 1;
        ssize_t n;

        /* Flush output queued by other threads (job broadcaster) and poll with
         * a timeout only as a safety net: a queued mining.notify writes the
         * wake fd, so it is flushed immediately. */
        if (s->tls) {
            session_flush_tls(s);
        }
        if (poll(pfd, nfds, s->tls ? 1000 : 5000) < 0 && errno != EINTR) {
            break;
        }
        if (nfds == 2 && (pfd[1].revents & POLLIN) != 0) {
            session_wake_drain(s);
            continue; /* flush at the top of the loop */
        }
        if (atomic_load(&s->closing) ||
            __atomic_load_n(&pool->shutdown, __ATOMIC_RELAXED)) {
            break;
        }
        /* Idle and slowloris deadlines (monotonic clock). */
        {
            time_t now = mono_now();
            if (pool->coin->conn_timeout_s > 0 &&
                now - (time_t)session_last_activity(s) >= pool->coin->conn_timeout_s) {
                break;
            }
            if (s->line_len > 0 && now - s->line_started > 30) {
                SP_LOGW(pool->log, "dropping slow client ip=%s (partial line >30s)",
                        s->ip);
                break;
            }
        }
        if ((pfd[0].revents & POLLIN) == 0 &&
            !(s->tls && s->tls_session != NULL &&
              sp_tls_pending(s->tls_session) > 0)) {
            continue;
        }
        for (;;) {
            if (s->tls) {
                n = sp_tls_read(s->tls_session, buf, sizeof(buf), err, sizeof(err));
            } else {
                n = recv(s->fd, buf, sizeof(buf), 0);
            }
            if (n > 0) {
                session_mark_activity(s);
                session_feed(s, buf, (size_t)n);
                /* SSL_read may leave decrypted bytes buffered while the socket
                 * has no new edge: keep reading them before polling again. */
                if (s->tls && sp_tls_pending(s->tls_session) > 0 &&
                    !atomic_load(&s->closing)) {
                    continue;
                }
                break;
            }
            if (n == -2) {
                break; /* TLS would block; poll again */
            }
            if (!s->tls && errno == EINTR) {
                continue;
            }
            if (!s->tls && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            }
            atomic_store(&s->closing, 1);
            break;
        }
    }

    session_unlink_and_release(pool, s);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Listener                                                            */
/* ------------------------------------------------------------------ */

static int create_listener(const char *host, uint16_t port, int reuseport,
                           char *err, size_t errcap)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char portstr[8];
    int fd = -1;
    int rc;
    int one = 1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    snprintf(portstr, sizeof(portstr), "%u", (unsigned)port);
    rc = getaddrinfo(host[0] != '\0' ? host : NULL, portstr, &hints, &res);
    if (rc != 0) {
        snprintf(err, errcap, "resolve listen address: %.60s", gai_strerror(rc));
        return -1;
    }
    for (ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (reuseport) {
            /* Several epoll loops accept on the same port; the kernel
             * distributes connections (hash of the 4-tuple). */
            (void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
        }
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 128) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, errcap, "cannot listen on %s:%u", host, (unsigned)port);
        return -1;
    }
    if (set_nonblock(fd) != 0) {
        close(fd);
        snprintf(err, errcap, "cannot set listener nonblocking");
        return -1;
    }
    return fd;
}

static void *sv2_session_thread(void *arg)
{
    struct sp_session *s = arg;

    (void)sp_sv2_session_run(s->fd, s->pool, s->wake_fd);
    session_unlink_and_release(s->pool, s);
    return NULL;
}

static void *listen_thread(void *arg)
{
    struct listen_ctx *ctx = arg;
    struct sp_pool *pool = ctx->pool;
    int lfd = ctx->fd;
    int kind = ctx->kind;
    int tls = kind == SP_LISTEN_TLS;

    free(ctx);
    while (!__atomic_load_n(&pool->shutdown, __ATOMIC_RELAXED)) {
        struct pollfd pfd = {.fd = lfd, .events = POLLIN};
        int pr = poll(&pfd, 1, 500);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue;
        }
        for (;;) {
            struct sockaddr_storage ss;
            socklen_t slen = sizeof(ss);
            int fd = accept4(lfd, (struct sockaddr *)&ss, &slen,
                             SOCK_CLOEXEC);
            struct sp_session *s;

            if (fd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            s = session_new(pool, fd, tls, 0, kind == SP_LISTEN_SV2);
            if (s == NULL) {
                continue;
            }
            {
                /* The session thread owns the last reference once it starts:
                 * copy everything we still need (the log line below) before
                 * handing it over, or it can free the session under us. */
                char ip[64];

                snprintf(ip, sizeof(ip), "%s", s->ip);
                {
                    pthread_attr_t attr;
                    pthread_t tid;
                    int created;
                    pthread_attr_init(&attr);
                    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                    created = pthread_create(&tid, &attr,
                                             kind == SP_LISTEN_SV2 ? sv2_session_thread
                                                                   : session_thread,
                                             s);
                    pthread_attr_destroy(&attr);
                    if (created != 0) {
                        session_unlink_and_release(pool, s);
                        continue;
                    }
                }
                {
                    size_t cnt;
                    pthread_mutex_lock(&pool->sessions_lock);
                    cnt = pool->session_count;
                    pthread_mutex_unlock(&pool->sessions_lock);
                    SP_LOGI(pool->log, "connection coin=%s ip=%s tls=%d sessions=%zu",
                            pool->coin->symbol, ip, tls, cnt);
                }
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Pool lifecycle                                                      */
/* ------------------------------------------------------------------ */

static int pool_try_add_session(struct sp_pool *pool, struct sp_session *s)
{
    int rc = -1;
    size_t same_ip = 0;

    pthread_mutex_lock(&pool->sessions_lock);
    if (pool->session_count < (size_t)pool->coin->max_connections) {
        for (struct sp_session *it = pool->sessions; it != NULL; it = it->next) {
            if (strcmp(it->ip, s->ip) == 0) {
                same_ip++;
            }
        }
        if (same_ip < (size_t)pool->coin->max_connections_per_ip) {
            s->refs = 1;
            s->unlinked = 0;
            s->next = pool->sessions;
            pool->sessions = s;
            pool->session_count++;
            pool->live_sessions++;
            rc = 0;
        }
    }
    pthread_mutex_unlock(&pool->sessions_lock);
    return rc;
}

/* Preferred order: lowest priority number first, then highest weight, then
 * configuration order. The first entry is the primary node. */
static void pool_nodes_init(struct sp_pool *pool)
{
    struct sp_node *nodes = pool->coin->nodes;

    pool->node_count = 0;
    pool->active_node = -1;
    for (size_t i = 0; i < pool->coin->node_count; i++) {
        char err[256];

        if (sp_rpc_init(&pool->rpc_nodes[i], &nodes[i], pool->log, err,
                        sizeof(err)) != 0) {
            SP_LOGW(pool->log, "node %s unusable: %s", nodes[i].id, err);
            continue;
        }
        pool->node_order[pool->node_count++] = (int)i;
    }
    for (size_t i = 1; i < pool->node_count; i++) {
        int key = pool->node_order[i];
        size_t k = i;

        while (k > 0) {
            int prev = pool->node_order[k - 1];
            struct sp_node *a = &nodes[prev];
            struct sp_node *b = &nodes[key];
            int before = a->priority < b->priority ||
                         (a->priority == b->priority && a->weight > b->weight) ||
                         (a->priority == b->priority && a->weight == b->weight &&
                          prev < key);
            if (before) {
                break;
            }
            pool->node_order[k] = prev;
            k--;
        }
        pool->node_order[k] = key;
    }
    if (pool->node_count > 0) {
        pool->active_node = pool->node_order[0];
        pool->rpc = pool->rpc_nodes[pool->active_node];
        SP_LOGI(pool->log, "node order coin=%s primary=%s nodes=%zu",
                pool->coin->symbol, nodes[pool->active_node].id, pool->node_count);
    }
}

void sp_pool_rpc_copy(struct sp_pool *pool, struct sp_rpc_client *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (pool == NULL) {
        return;
    }
    pthread_mutex_lock(&pool->rpc_lock);
    if (pool->active_node >= 0 && (size_t)pool->active_node < SP_MAX_NODES) {
        *out = pool->rpc_nodes[pool->active_node];
    } else {
        *out = pool->rpc;
    }
    pthread_mutex_unlock(&pool->rpc_lock);
}

static int node_backoff(const struct sp_node_state *st)
{
    int backoff = 30;

    for (int i = 1; i < st->failures && backoff < 600; i++) {
        backoff *= 2;
    }
    return backoff > 600 ? 600 : backoff;
}

/* Record a transport failure for node_index (or the active node when < 0) and
 * rotate to the next healthy node. Returns 1 when the active node changed. */
int sp_pool_node_failed(struct sp_pool *pool, int node_index, const char *reason)
{
    int switched = 0;
    int old = -1;
    int next = -1;
    time_t now;

    if (pool == NULL) {
        return 0;
    }
    now = time(NULL);
    pthread_mutex_lock(&pool->rpc_lock);
    if (node_index < 0) {
        node_index = pool->active_node;
    }
    if (node_index >= 0 && (size_t)node_index < SP_MAX_NODES) {
        struct sp_node_state *st = &pool->node_state[node_index];

        st->failures++;
        st->last_error = now;
    }
    if (node_index == pool->active_node && pool->node_count > 1) {
        size_t pos = 0;

        old = pool->active_node;
        for (size_t i = 0; i < pool->node_count; i++) {
            if (pool->node_order[i] == node_index) {
                pos = i;
                break;
            }
        }
        for (size_t k = 1; k < pool->node_count; k++) {
            int cand = pool->node_order[(pos + k) % pool->node_count];
            struct sp_node_state *cs = &pool->node_state[cand];

            if (cs->failures == 0 || now - cs->last_error >= node_backoff(cs)) {
                next = cand;
                break;
            }
        }
        if (next < 0) {
            next = pool->node_order[(pos + 1) % pool->node_count];
        }
        if (next != pool->active_node) {
            pool->active_node = next;
            pool->rpc = pool->rpc_nodes[next];
            pool->node_switches++;
            switched = 1;
        }
    }
    pthread_mutex_unlock(&pool->rpc_lock);
    if (switched) {
        SP_LOGW(pool->log, "node failover coin=%s: %s -> %s (%s)",
                pool->coin->symbol, pool->coin->nodes[old].id,
                pool->coin->nodes[next].id, reason != NULL ? reason : "error");
    }
    return switched;
}

void sp_pool_node_ok(struct sp_pool *pool, int node_index)
{
    if (pool == NULL || node_index < 0 || (size_t)node_index >= SP_MAX_NODES) {
        return;
    }
    pthread_mutex_lock(&pool->rpc_lock);
    pool->node_state[node_index].failures = 0;
    pool->node_state[node_index].last_ok = time(NULL);
    pthread_mutex_unlock(&pool->rpc_lock);
}

/* Return to the primary node once it has been down long enough that a retry
 * is worthwhile. A failed retry simply fails over again on the next refresh. */
void sp_pool_node_rebalance(struct sp_pool *pool)
{
    int primary;
    int active;
    time_t last_error;
    time_t now;

    if (pool == NULL || pool->node_count < 2) {
        return;
    }
    now = time(NULL);
    pthread_mutex_lock(&pool->rpc_lock);
    primary = pool->node_order[0];
    active = pool->active_node;
    last_error = pool->node_state[primary].last_error;
    if (active != primary && (last_error == 0 || now - last_error >= 120)) {
        pool->active_node = primary;
        pool->rpc = pool->rpc_nodes[primary];
        pool->node_switches++;
        pthread_mutex_unlock(&pool->rpc_lock);
        SP_LOGI(pool->log, "node rebalance coin=%s: retrying primary %s",
                pool->coin->symbol, pool->coin->nodes[primary].id);
        return;
    }
    pthread_mutex_unlock(&pool->rpc_lock);
}

int sp_pool_init(struct sp_pool *pool, struct sp_config *cfg, struct sp_coin *coin,
                 struct sp_logger *log, struct sp_db *db, char *err, size_t errcap)
{
    if (pool == NULL || cfg == NULL || coin == NULL || log == NULL) {
        return -1;
    }
    memset(pool, 0, sizeof(*pool));
    pool->cfg = cfg;
    pool->coin = coin;
    pool->log = log;
    pool->db = db;
    pool->tls_listen_fd = -1;
    pool->sv2_listen_fd = -1;
    pool->started = time(NULL);
    if (pthread_mutex_init(&pool->sessions_lock, NULL) != 0) {
        return -1;
    }
    if (pthread_mutex_init(&pool->stats_lock, NULL) != 0) {
        goto fail_sessions;
    }
    if (pthread_mutex_init(&pool->shutdown_lock, NULL) != 0) {
        goto fail_stats;
    }
    if (pthread_cond_init(&pool->shutdown_cond, NULL) != 0) {
        goto fail_shutdown_lock;
    }
    if (pthread_mutex_init(&pool->dups_lock, NULL) != 0) {
        goto fail_cond;
    }
    if (pthread_mutex_init(&pool->node_info_lock, NULL) != 0) {
        goto fail_dups;
    }
    if (pthread_mutex_init(&pool->rpc_lock, NULL) != 0) {
        goto fail_node_info;
    }
    if (pthread_mutex_init(&pool->block_cache_lock, NULL) != 0) {
        goto fail_rpc_lock;
    }
    sp_dup_init(&pool->dups);
    if (sp_job_manager_init(&pool->job, coin, log) != 0) {
        snprintf(err, errcap, "job manager init failed");
        goto fail_block_cache;
    }
    if (coin->test_template.enabled) {
        pool->test_mode = 1;
        if (sp_job_manager_load_static(&pool->job) != 0) {
            snprintf(err, errcap, "invalid test template");
            sp_job_manager_destroy(&pool->job);
            goto fail_block_cache; /* earlier locks are still initialized */
        }
    } else if (coin->node_count == 0) {
        SP_LOGW(log, "no nodes configured for %s; running without RPC", coin->symbol);
    } else {
        struct sp_rpc_client local;

        pool_nodes_init(pool);
        sp_pool_rpc_copy(pool, &local);
        if (pool->node_count > 0) {
            pool->rpc_ok = 1;
            struct json_object *info =
                sp_rpc_call(&local, "getblockchaininfo", "[]", err, errcap);
            if (info != NULL) {
                struct json_object *blocks = NULL;
                struct json_object *chain = NULL;
                (void)json_object_object_get_ex(info, "blocks", &blocks);
                (void)json_object_object_get_ex(info, "chain", &chain);
                SP_LOGI(log, "node ready coin=%s chain=%s blocks=%lld", coin->symbol,
                        chain != NULL ? json_object_get_string(chain) : "?",
                        blocks != NULL ? (long long)json_object_get_int64(blocks) : -1LL);
                json_object_put(info);
            } else {
                SP_LOGW(log, "getblockchaininfo failed coin=%s: %s", coin->symbol, err);
            }
            if (sp_job_manager_refresh(&pool->job, &local, err, errcap) != 0) {
                SP_LOGW(log, "initial getblocktemplate failed for %s: %s", coin->symbol,
                        err);
                /* Keep running: API still useful, stratum waits for a job. */
            }
        } else {
            SP_LOGW(log, "no usable node for %s; running without RPC", coin->symbol);
        }
    }
    if (coin->stratum_v2_port != 0) {
        if (sp_sv2_keys_load(cfg->global.stratum_v2_key_dir, &pool->sv2_keys, log,
                             err, errcap) != 0) {
            SP_LOGW(log, "Stratum V2 disabled for %s: %s", coin->symbol, err);
        } else {
            pool->sv2_keys_ok = 1;
        }
    }
    return 0;

fail_block_cache:
    pthread_mutex_destroy(&pool->block_cache_lock);
fail_rpc_lock:
    pthread_mutex_destroy(&pool->rpc_lock);
fail_node_info:
    pthread_mutex_destroy(&pool->node_info_lock);
fail_dups:
    pthread_mutex_destroy(&pool->dups_lock);
fail_cond:
    pthread_cond_destroy(&pool->shutdown_cond);
fail_shutdown_lock:
    pthread_mutex_destroy(&pool->shutdown_lock);
fail_stats:
    pthread_mutex_destroy(&pool->stats_lock);
fail_sessions:
    pthread_mutex_destroy(&pool->sessions_lock);
    return -1;
}

static int pool_start_listener(struct sp_pool *pool, uint16_t port, int kind,
                               int *fd_out, pthread_t *thread_out, int bit,
                               const char *what, char *err, size_t errcap)
{
    struct listen_ctx *ctx;
    int fd = create_listener("0.0.0.0", port, 0, err, errcap);

    if (fd < 0) {
        return -1;
    }
    ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        close(fd);
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    ctx->pool = pool;
    ctx->fd = fd;
    ctx->kind = kind;
    if (pthread_create(thread_out, NULL, listen_thread, ctx) != 0) {
        free(ctx);
        close(fd);
        snprintf(err, errcap, "cannot start listener thread");
        return -1;
    }
    *fd_out = fd;
    pool->threads_started |= bit;
    SP_LOGI(pool->log, "%s listening coin=%s port=%u", what, pool->coin->symbol,
            (unsigned)port);
    return 0;
}

/* Start the epoll loops for plain Stratum V1. With ioThreads > 1 every loop
 * binds its own SO_REUSEPORT socket and the kernel spreads connections. */
static int v1_loops_start(struct sp_pool *pool, uint16_t port, char *err,
                         size_t errcap)
{
    size_t n = pool->coin->io_threads > 0 ? (size_t)pool->coin->io_threads : 1;
    int reuseport = n > 1;

    pool->v1_loops = calloc(n, sizeof(*pool->v1_loops));
    if (pool->v1_loops == NULL) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        struct sp_v1_loop *L = &pool->v1_loops[i];

        L->pool = pool;
        L->idx = (int)i;
        L->listen_fd = create_listener("0.0.0.0", port, reuseport, err, errcap);
        if (L->listen_fd < 0) {
            return -1;
        }
        L->ev = sp_ev_loop_new();
        if (L->ev == NULL) {
            snprintf(err, errcap, "cannot create event loop");
            goto fail_current;
        }
        if (pthread_create(&L->tid, NULL, v1_loop_thread, L) != 0) {
            snprintf(err, errcap, "cannot start I/O thread");
            goto fail_current;
        }
        pool->v1_loop_count = i + 1;
        continue;

fail_current:
        /* Loops already started are closed by sp_pool_stop; clean the one
         * that failed here. */
        if (L->ev != NULL) {
            sp_ev_loop_free(L->ev);
            L->ev = NULL;
        }
        if (L->listen_fd >= 0) {
            close(L->listen_fd);
            L->listen_fd = -1;
        }
        return -1;
    }
    SP_LOGI(pool->log, "stratum listening coin=%s port=%u ioThreads=%zu",
            pool->coin->symbol, (unsigned)port, n);
    return 0;
}

int sp_pool_start(struct sp_pool *pool, char *err, size_t errcap)
{
    {
        const char *spool = pool->cfg->global.block_spool_dir;
        char auto_dir[SP_MAX_PATH];
        char berr[256];

        if (spool[0] == '\0') {
            struct stat st;

            if (stat("/var/lib/spiral-pool-c", &st) == 0 &&
                access("/var/lib/spiral-pool-c", W_OK) == 0) {
                snprintf(auto_dir, sizeof(auto_dir),
                         "/var/lib/spiral-pool-c/pending-blocks");
            } else {
                snprintf(auto_dir, sizeof(auto_dir), "/tmp/spiral-pool-c-%s",
                         pool->coin->pool_id);
            }
            spool = auto_dir;
        }
        if (sp_blocksubmit_start(&pool->block_submit, pool, spool, berr,
                                 sizeof(berr)) != 0) {
            SP_LOGW(pool->log, "block submission pipeline disabled: %s", berr);
            pool->block_submit = NULL;
        }
    }
    if (pool->coin->stratum_port != 0) {
        if (v1_loops_start(pool, pool->coin->stratum_port, err, errcap) != 0) {
            return -1;
        }
    }
    if (pool->coin->stratum_tls_port != 0) {
        if (sp_tls_init(&pool->tls_ctx, &pool->coin->tls, pool->log, err, errcap) != 0) {
            return -1;
        }
        if (pool_start_listener(pool, pool->coin->stratum_tls_port, SP_LISTEN_TLS,
                                &pool->tls_listen_fd, &pool->tls_thread, 2,
                                "stratum+ssl", err, errcap) != 0) {
            return -1;
        }
    }
    if (pool->coin->stratum_v2_port != 0) {
        if (!pool->sv2_keys_ok) {
            snprintf(err, errcap,
                     "Stratum V2 port configured but key dir/keys are not available");
            return -1;
        }
        if (pool_start_listener(pool, pool->coin->stratum_v2_port, SP_LISTEN_SV2,
                                &pool->sv2_listen_fd, &pool->sv2_thread, 4,
                                "stratum-v2", err, errcap) != 0) {
            return -1;
        }
    }
    return 0;
}

int sp_pool_stop(struct sp_pool *pool)
{
    int drained;
    size_t live = 0;

    if (pool == NULL) {
        return 1;
    }
    __atomic_store_n(&pool->shutdown, 1, __ATOMIC_RELAXED);

    /* Wake poll()/accept()/epoll_wait() without closing the fd under the
     * listener threads. */
    for (size_t i = 0; i < pool->v1_loop_count; i++) {
        if (pool->v1_loops[i].ev != NULL) {
            sp_ev_wake(pool->v1_loops[i].ev);
        }
    }
    if (pool->tls_listen_fd >= 0) {
        shutdown(pool->tls_listen_fd, SHUT_RDWR);
    }
    if (pool->sv2_listen_fd >= 0) {
        shutdown(pool->sv2_listen_fd, SHUT_RDWR);
    }
    for (size_t i = 0; i < pool->v1_loop_count; i++) {
        struct sp_v1_loop *L = &pool->v1_loops[i];

        pthread_join(L->tid, NULL);
        if (L->ev != NULL) {
            sp_ev_loop_free(L->ev);
            L->ev = NULL;
        }
        if (L->listen_fd >= 0) {
            close(L->listen_fd);
            L->listen_fd = -1;
        }
    }
    pool->v1_loop_count = 0;
    if (pool->threads_started & 2) {
        pthread_join(pool->tls_thread, NULL);
        pool->threads_started &= ~2;
    }
    if (pool->threads_started & 4) {
        pthread_join(pool->sv2_thread, NULL);
        pool->threads_started &= ~4;
    }
    if (pool->tls_listen_fd >= 0) {
        close(pool->tls_listen_fd);
        pool->tls_listen_fd = -1;
    }
    if (pool->sv2_listen_fd >= 0) {
        close(pool->sv2_listen_fd);
        pool->sv2_listen_fd = -1;
    }

    /* Wake blocked session threads and wait for every reference to drop. */
    pthread_mutex_lock(&pool->sessions_lock);
    for (struct sp_session *s = pool->sessions; s != NULL; s = s->next) {
        shutdown(s->fd, SHUT_RDWR);
    }
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 120; /* bounded by RPC/DB timeouts */
        while (pool->live_sessions > 0) {
            if (pthread_cond_timedwait(&pool->shutdown_cond, &pool->sessions_lock, &ts) !=
                0) {
                break;
            }
        }
        drained = pool->live_sessions == 0;
        live = pool->live_sessions;
    }
    pthread_mutex_unlock(&pool->sessions_lock);
    if (!drained) {
        SP_LOGE(pool->log, "shutdown: %zu session(s) still live after 120s", live);
    }
    if (pool->block_submit != NULL) {
        sp_blocksubmit_stop(pool->block_submit);
        pool->block_submit = NULL;
    }
    return drained;
}

void sp_pool_destroy(struct sp_pool *pool)
{
    int busy;
    size_t live;

    if (pool == NULL) {
        return;
    }
    pthread_mutex_lock(&pool->sessions_lock);
    live = pool->live_sessions;
    pthread_mutex_unlock(&pool->sessions_lock);
    busy = live > 0;
    if (busy) {
        /* Session threads outlived the shutdown grace period: leak the
         * synchronisation objects on purpose instead of destroying them
         * under a live thread (the process is about to exit). */
        if (pool->log != NULL) {
            SP_LOGW(pool->log, "pool destroy with %zu live session(s); leaking sync objects",
                    live);
        }
        return;
    }
    if (pool->tls_ctx != NULL) {
        sp_tls_destroy(pool->tls_ctx);
        pool->tls_ctx = NULL;
    }
    OPENSSL_cleanse(pool->rpc.password, sizeof(pool->rpc.password));
    for (size_t i = 0; i < SP_MAX_NODES; i++) {
        OPENSSL_cleanse(pool->rpc_nodes[i].password,
                        sizeof(pool->rpc_nodes[i].password));
    }
    sp_sv2_keys_wipe(&pool->sv2_keys);
    sp_job_manager_destroy(&pool->job);
    free(pool->v1_loops);
    pool->v1_loops = NULL;
    pthread_mutex_destroy(&pool->block_cache_lock);
    pthread_mutex_destroy(&pool->rpc_lock);
    pthread_mutex_destroy(&pool->dups_lock);
    pthread_mutex_destroy(&pool->node_info_lock);
    pthread_cond_destroy(&pool->shutdown_cond);
    pthread_mutex_destroy(&pool->shutdown_lock);
    pthread_mutex_destroy(&pool->stats_lock);
    pthread_mutex_destroy(&pool->sessions_lock);
}

int sp_pool_refresh_job(struct sp_pool *pool)
{
    char err[256] = "";
    int rc = -1;
    int attempts;

    if (pool == NULL) {
        return -1;
    }
    if (pool->test_mode) {
        sp_pool_broadcast_job(pool, 1);
        return 0;
    }
    /* One retry on another node after a transport failure. */
    attempts = pool->node_count > 1 ? 2 : 1;
    for (int i = 0; i < attempts; i++) {
        struct sp_rpc_client rpc;
        int active;

        sp_pool_rpc_copy(pool, &rpc);
        if (rpc.host[0] == '\0') {
            snprintf(err, sizeof(err), "no RPC node configured");
            break;
        }
        pthread_mutex_lock(&pool->rpc_lock);
        active = pool->active_node;
        pthread_mutex_unlock(&pool->rpc_lock);
        rc = sp_job_manager_refresh(&pool->job, &rpc, err, sizeof(err));
        if (rc >= 0) {
            sp_pool_node_ok(pool, active);
            __atomic_store_n(&pool->gbt_failures, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&pool->job_stale, 0, __ATOMIC_RELAXED);
            pool->rpc_ok = 1;
            /* Only a changed job invalidates the miners' in-flight work. The
             * periodic rebroadcast of an unchanged template must not send
             * clean_jobs=true: miners would drop work they are still hashing
             * on every interval. */
            sp_pool_broadcast_job(pool, rc == 0);
            return 0;
        }
        __atomic_add_fetch(&pool->gbt_failures, 1, __ATOMIC_RELAXED);
        SP_LOGW(pool->log, "job refresh failed coin=%s node=%s: %s",
                pool->coin->symbol,
                active >= 0 ? pool->coin->nodes[active].id : "?", err);
        sp_pool_node_failed(pool, active, err);
    }
    if (__atomic_load_n(&pool->gbt_failures, __ATOMIC_RELAXED) >= 3 &&
        pool->rpc_ok) {
        pool->rpc_ok = 0;
        SP_LOGE(pool->log,
                "watchdog: %s has no usable node after repeated GBT failures",
                pool->coin->symbol);
    }
    return -1;
}

void sp_pool_broadcast_job(struct sp_pool *pool, int clean)
{
    struct sp_job j;
    struct sp_session **snap = NULL;
    size_t n = 0;
    size_t cap;
    size_t line_len = 0;
    char *line;

    if (pool == NULL || sp_job_manager_snapshot(&pool->job, &j) != 0) {
        return;
    }
    TM_T0();
    /* One serialization for every session: the notify line only depends on
     * the job, and a block notify must reach all miners fast. */
    line = notify_line(&j, clean, &line_len);
    pthread_mutex_lock(&pool->sessions_lock);
    cap = pool->session_count;
    if (cap > 0) {
        snap = malloc(cap * sizeof(*snap));
    }
    if (cap > 0 && snap == NULL) {
        pthread_mutex_unlock(&pool->sessions_lock);
        free(line);
        return;
    }
    for (struct sp_session *s = pool->sessions; s != NULL && n < cap; s = s->next) {
        if (atomic_load(&s->closing)) {
            continue;
        }
        if (s->sv2) {
            /* SV2 sessions pull jobs in their own thread: wake the poll now
             * instead of letting it wait for the 1 s timeout. */
            if (s->wake_fd >= 0) {
                s->refs++;
                snap[n++] = s;
            }
            continue;
        }
        if (!atomic_load(&s->subscribed)) {
            continue;
        }
        if (s->tls && !atomic_load_explicit(&s->tls_ready, memory_order_acquire)) {
            continue; /* handshake still in progress */
        }
        s->refs++;
        snap[n++] = s;
    }
    pthread_mutex_unlock(&pool->sessions_lock);

    for (size_t i = 0; i < n; i++) {
        if (snap[i]->sv2) {
            session_wake(snap[i]);
        } else if (line != NULL) {
            (void)session_raw_write(snap[i], line, line_len, "\n", 1);
        }
        session_put_ref(pool, snap[i]);
    }
    free(line);
    free(snap);
    TM_MARK(SP_TM_BROADCAST);
}

void sp_pool_stats_get(struct sp_pool *pool, struct sp_pool_stats *out)
{
    struct sp_job j;

    if (pool == NULL || out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&pool->stats_lock);
    out->accepted = atomic_load_explicit(&pool->accepted, memory_order_relaxed);
    out->rejected = atomic_load_explicit(&pool->rejected, memory_order_relaxed);
    out->stale = atomic_load_explicit(&pool->stale, memory_order_relaxed);
    out->low_difficulty =
        atomic_load_explicit(&pool->low_difficulty, memory_order_relaxed);
    out->invalid = atomic_load_explicit(&pool->invalid, memory_order_relaxed);
    out->duplicates = atomic_load_explicit(&pool->duplicates, memory_order_relaxed);
    out->blocks_found = atomic_load_explicit(&pool->blocks_found, memory_order_relaxed);
    out->best_difficulty = pool->best_difficulty;
    out->started = pool->started;
    {
        time_t now = time(NULL);
        /* Exact windows from the one-second buckets (no ring truncation). */
        sp_share_buckets_sum(pool->share_buckets, SP_SHARE_WINDOW_SEC, now, 60,
                             &out->d1, &out->n1);
        sp_share_buckets_sum(pool->share_buckets, SP_SHARE_WINDOW_SEC, now, 300,
                             &out->d5, &out->n5);
        sp_share_buckets_sum(pool->share_buckets, SP_SHARE_WINDOW_SEC, now, 900,
                             &out->d15, &out->n15);
        /* Best/last values still come from the sample ring. */
        for (size_t i = 0; i < pool->share_sample_count; i++) {
            const struct sp_share_sample *smp = &pool->share_samples[i];
            time_t age = now - smp->when;
            if (age < 0) {
                age = 0;
            }
            if (age <= 900) {
                if (smp->actual_difficulty > out->best_share) {
                    out->best_share = smp->actual_difficulty;
                }
                if (smp->difficulty > out->pool_diff) {
                    out->pool_diff = smp->difficulty;
                }
            }
            if (smp->when > out->last_share) {
                out->last_share = smp->when;
            }
        }
    }
    pthread_mutex_unlock(&pool->stats_lock);
    pthread_mutex_lock(&pool->sessions_lock);
    out->connections = pool->session_count;
    for (struct sp_session *s = pool->sessions; s != NULL; s = s->next) {
        if (atomic_load(&s->authorized)) {
            out->workers++;
        }
    }
    pthread_mutex_unlock(&pool->sessions_lock);
    if (sp_job_manager_snapshot(&pool->job, &j) == 0) {
        out->height = j.height;
        out->network_difficulty = j.network_difficulty;
        snprintf(out->last_job_id, sizeof(out->last_job_id), "%s", j.id);
    }
}

double sp_hashrate_from_window(double difficulty_sum, double window_seconds)
{
    if (!(window_seconds > 0) || !(difficulty_sum > 0)) {
        return 0;
    }
    return difficulty_sum * 4294967296.0 / window_seconds;
}

void sp_pool_stats_hashrate(const struct sp_pool_stats *st, double *hashrate,
                            double *sps)
{
    double hr = 0;
    double rate = 0;

    if (st == NULL) {
        if (hashrate != NULL) {
            *hashrate = 0;
        }
        if (sps != NULL) {
            *sps = 0;
        }
        return;
    }
    /* Prefer the shortest non-empty window: it reacts fastest and every
     * share is weighted by the difficulty it was validated at. */
    if (st->n1 > 0) {
        hr = sp_hashrate_from_window(st->d1, 60);
        rate = (double)st->n1 / 60.0;
    } else if (st->n5 > 0) {
        hr = sp_hashrate_from_window(st->d5, 300);
        rate = (double)st->n5 / 300.0;
    } else if (st->n15 > 0) {
        hr = sp_hashrate_from_window(st->d15, 900);
        rate = (double)st->n15 / 900.0;
    }
    if (hashrate != NULL) {
        *hashrate = hr;
    }
    if (sps != NULL) {
        *sps = rate;
    }
}

struct sp_worker_window {
    char worker[SP_MAX_WORKER];
    double best_share;
    double sum_difficulty;
    uint64_t shares_15m;
    time_t first_when;
    time_t last_when;
};

size_t sp_pool_workers_get(struct sp_pool *pool, struct sp_worker_stat *out, size_t cap)
{
    size_t n = 0;
    struct sp_worker_window windows[256];
    size_t nwin = 0;

    if (pool == NULL || out == NULL) {
        return 0;
    }
    /* Aggregate the share ring first (stats_lock released before sessions_lock
     * to keep a single lock order). */
    pthread_mutex_lock(&pool->stats_lock);
    {
        time_t now = time(NULL);
        for (size_t i = 0; i < pool->share_sample_count; i++) {
            const struct sp_share_sample *smp = &pool->share_samples[i];
            size_t k;
            if (now - smp->when > 900) {
                continue;
            }
            for (k = 0; k < nwin; k++) {
                if (strcmp(windows[k].worker, smp->worker) == 0) {
                    break;
                }
            }
            if (k == nwin) {
                if (nwin >= sizeof(windows) / sizeof(windows[0])) {
                    continue;
                }
                memset(&windows[nwin], 0, sizeof(windows[nwin]));
                snprintf(windows[nwin].worker, sizeof(windows[nwin].worker), "%s",
                         smp->worker);
                nwin++;
            }
            windows[k].shares_15m++;
            windows[k].sum_difficulty += smp->difficulty;
            if (smp->actual_difficulty > windows[k].best_share) {
                windows[k].best_share = smp->actual_difficulty;
            }
            if (windows[k].first_when == 0 || smp->when < windows[k].first_when) {
                windows[k].first_when = smp->when;
            }
            if (smp->when > windows[k].last_when) {
                windows[k].last_when = smp->when;
            }
        }
    }
    pthread_mutex_unlock(&pool->stats_lock);

    pthread_mutex_lock(&pool->sessions_lock);
    for (struct sp_session *s = pool->sessions; s != NULL && n < cap; s = s->next) {
        if (!atomic_load(&s->authorized)) {
            continue;
        }
        struct sp_worker_stat *w = &out[n++];
        memset(w, 0, sizeof(*w));
        w->session_id = s->id;
        snprintf(w->worker, sizeof(w->worker), "%s", s->worker);
        snprintf(w->useragent, sizeof(w->useragent), "%s", s->useragent);
        snprintf(w->ip, sizeof(w->ip), "%s", s->ip);
        w->difficulty = s->difficulty;
        w->accepted = __atomic_load_n(&s->accepted, __ATOMIC_RELAXED);
        w->rejected = __atomic_load_n(&s->rejected, __ATOMIC_RELAXED);
        for (size_t k = 0; k < nwin; k++) {
            if (strcmp(windows[k].worker, s->worker) == 0) {
                w->best_share = windows[k].best_share;
                w->shares_15m = windows[k].shares_15m;
                break;
            }
        }
        w->connected_at = s->connected_at;
        w->last_activity = time(NULL) -
                           (time_t)(mono_now() - (time_t)session_last_activity(s));
    }
    pthread_mutex_unlock(&pool->sessions_lock);

    /* Recent workers that already disconnected (or SV2 channels, which are not
       in pool->sessions) still appear for the 15-minute window. */
    for (size_t k = 0; k < nwin && n < cap; k++) {
        int seen = 0;
        for (size_t i = 0; i < n; i++) {
            if (strcmp(out[i].worker, windows[k].worker) == 0) {
                seen = 1;
                break;
            }
        }
        if (seen) {
            continue;
        }
        struct sp_worker_stat *w = &out[n++];
        memset(w, 0, sizeof(*w));
        /* Same-size copy: snprintf here trips -Wformat-truncation at -O1 even
         * though both buffers are SP_MAX_WORKER. */
        memcpy(w->worker, windows[k].worker, sizeof(w->worker));
        w->worker[sizeof(w->worker) - 1] = '\0';
        w->shares_15m = windows[k].shares_15m;
        w->accepted = windows[k].shares_15m;
        w->best_share = windows[k].best_share;
        w->difficulty = windows[k].shares_15m > 0
                             ? windows[k].sum_difficulty / (double)windows[k].shares_15m
                             : 0;
        {
            /* keep the hashrate estimate bounded: use the active span, between
               60 s and the 15-minute window */
            time_t span = windows[k].last_when - windows[k].first_when;
            if (span < 60) span = 60;
            if (span > 900) span = 900;
            w->connected_at = windows[k].last_when - span;
        }
        w->last_activity = windows[k].last_when;
    }
    return n;
}

size_t sp_pool_blocks_get(struct sp_pool *pool, struct sp_block_record *out, size_t cap)
{
    size_t n = 0;

    if (pool == NULL || out == NULL) {
        return 0;
    }
    pthread_mutex_lock(&pool->stats_lock);
    n = pool->block_count < cap ? pool->block_count : cap;
    for (size_t i = 0; i < n; i++) {
        size_t idx = (pool->block_next + SP_BLOCK_HISTORY - 1 - i) % SP_BLOCK_HISTORY;
        out[i] = pool->blocks[idx];
    }
    pthread_mutex_unlock(&pool->stats_lock);
    return n;
}

/* ------------------------------------------------------------------ */
/* Fuzz harness                                                        */
/* ------------------------------------------------------------------ */

static uint64_t xorshift64(uint64_t *state)
{
    uint64_t x = *state;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void fuzz_reset_session(struct sp_session *s)
{
    s->line_len = 0;
    atomic_store(&s->closing, 0);
    atomic_store(&s->subscribed, 0);
    atomic_store(&s->authorized, 0);
    s->version_rolling = 0;
    s->worker[0] = '\0';
    s->invalid_count = 0;
    s->rate_count = 0;
}

int sp_stratum_fuzz(struct sp_pool *pool, unsigned iterations, uint64_t seed)
{
    static const char *corpus[] = {
        "{\"id\":1,\"method\":\"mining.subscribe\",\"params\":[\"fuzz/1.0\"]}",
        "{\"id\":2,\"method\":\"mining.authorize\",\"params\":[\"worker.1\",\"x\"]}",
        "{\"id\":3,\"method\":\"mining.submit\",\"params\":[\"worker.1\",\"job\","
        "\"0000000000000000\",\"65b00000\",\"00000000\"]}",
        "{\"id\":4,\"method\":\"mining.configure\",\"params\":[[\"version-rolling\"],"
        "{\"version-rolling.mask\":\"1fffe000\"}]}",
        "{\"id\":5,\"method\":\"mining.suggest_difficulty\",\"params\":[0.001]}",
        "{\"id\":6,\"method\":\"mining.extranonce.subscribe\",\"params\":[]}",
        "{\"id\":7,\"method\":\"mining.submit\",\"params\":[\"w\",\"j\",\"aa\",\"bb\",\"cc\","
        "\"dd\"]}",
        "[]",
        "{}",
        "null",
        "{\"id\":\"x\",\"method\":123}",
        "{\"id\":1,\"method\":\"mining.configure\",\"params\":[[\"version-rolling\"],"
        "{\"version-rolling.mask\":\"ffffffff\"}]}",
        "{\"id\":2,\"method\":\"mining.submit\",\"params\":[\"w\",\"j\","
        "\"0011223344556677\",\"65b00000\",\"00000000\",\"1fffe000\"]}",
        "{\"id\":3,\"method\":\"mining.authorize\",\"params\":[\"\",\"d=0\"]}",
        "{\"id\":4,\"method\":\"mining.authorize\",\"params\":[\"w\","
        "\"d=999999999999999999999999999\"]}",
        "{\"id\":\"a\\u0000b\",\"method\":\"mining.subscribe\"}",
        "{\"id\":5,\"method\":\"mining.subscribe\",\"params\":[\"\\ud83d\\ude00\"]}",
        "{\"id\":6,\"method\":\"mining.submit\",\"params\":[]}",
        "{\"id\":7,\"method\":\"mining.submit\",\"params\":[1,2,3,4,5]}",
        "{\"id\":\"\\\"\",\"method\":\"mining.get_transactions\"}",
        "{\"id\":8,\"method\":\"mining.extranonce.subscribe\",\"params\":{}}",
        "{\"id\":9,\"method\":\"unknown.method\",\"params\":[[]]}",
        "{\"id\":1e309,\"method\":\"mining.subscribe\"}",
    };
    struct sp_session *s;
    uint64_t rng = seed != 0 ? seed : 0x9e3779b97f4a7c15ULL;

    if (pool == NULL) {
        return -1;
    }
    s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return -1;
    }
    s->fd = -1;
    s->pool = pool;
    s->id = 1;
    s->difficulty = pool->coin->initial_difficulty;
    s->en2_size = (size_t)pool->coin->extranonce2_size;
    memcpy(s->en1, "\xde\xad\xbe\xef", 4);
    snprintf(s->en1_hex, sizeof(s->en1_hex), "deadbeef");
    snprintf(s->worker, sizeof(s->worker), "worker.1");
    snprintf(s->ip, sizeof(s->ip), "127.0.0.1");
    atomic_store(&s->authorized, 1);
    atomic_store(&s->subscribed, 1);
    s->rate_window = time(NULL);
    s->version_mask = pool->coin->version_mask;
    session_mark_activity(s);
    if (pthread_mutex_init(&s->write_lock, NULL) != 0) {
        free(s);
        return -1;
    }

    for (unsigned it = 0; it < iterations; it++) {
        char buf[SP_MAX_LINE + 96];
        size_t len = 0;
        uint64_t r = xorshift64(&rng);
        unsigned mode = (unsigned)(r % 100);

        if (mode < 30) {
            len = (size_t)(xorshift64(&rng) % 256);
            for (size_t i = 0; i < len; i++) {
                buf[i] = (char)(xorshift64(&rng) & 0xff);
            }
        } else if (mode < 60) {
            const char *base = corpus[xorshift64(&rng) % (sizeof(corpus) / sizeof(corpus[0]))];
            len = strlen(base);
            if (len >= sizeof(buf)) {
                len = sizeof(buf) - 1;
            }
            memcpy(buf, base, len);
            unsigned muts = (unsigned)(xorshift64(&rng) % 8);
            for (unsigned m = 0; m < muts && len > 0; m++) {
                size_t pos = (size_t)(xorshift64(&rng) % len);
                unsigned op = (unsigned)(xorshift64(&rng) % 3);
                if (op == 0) {
                    buf[pos] = (char)(xorshift64(&rng) & 0xff);
                } else if (op == 1 && len < sizeof(buf) - 1) {
                    memmove(buf + pos + 1, buf + pos, len - pos);
                    buf[pos] = (char)(xorshift64(&rng) & 0xff);
                    len++;
                } else if (len > 1) {
                    memmove(buf + pos, buf + pos + 1, len - pos - 1);
                    len--;
                }
            }
        } else if (mode < 80) {
            len = (size_t)(xorshift64(&rng) % 512);
            for (size_t i = 0; i < len; i++) {
                static const char alphabet[] =
                    "{}[]\",:0123456789abcdefABCDEF \\t\\r\\n-+.eE";
                buf[i] = alphabet[xorshift64(&rng) % (sizeof(alphabet) - 1)];
            }
        } else if (mode < 90) {
            len = SP_MAX_LINE + (size_t)(xorshift64(&rng) % 64);
            if (len > sizeof(buf) - 1) {
                len = sizeof(buf) - 1;
            }
            for (size_t i = 0; i < len; i++) {
                buf[i] = (char)('a' + (xorshift64(&rng) % 26));
            }
        } else {
            int n = snprintf(buf, sizeof(buf),
                             "{\"id\":%llu,\"method\":\"mining.submit\",\"params\":"
                             "[\"worker.1\",\"%s\",\"%016llx\",\"%08llx\",\"%08llx\"]}",
                             (unsigned long long)(xorshift64(&rng) & 0xffff),
                             pool->job.has_job ? pool->job.current.id : "job",
                             (unsigned long long)(xorshift64(&rng) & 0xffffffffffffffffULL),
                             (unsigned long long)(pool->job.has_job
                                                      ? pool->job.current.ntime
                                                      : 0),
                             (unsigned long long)(xorshift64(&rng) & 0xffffffff));
            /* snprintf returns the would-be length: never feed a truncated
             * (larger than buf) length into session_feed. */
            len = (n > 0 && (size_t)n < sizeof(buf)) ? (size_t)n : 0;
        }
        if (len < sizeof(buf) - 1) {
            buf[len++] = '\n';
        }
        session_feed(s, buf, len);
        if (atomic_load(&s->closing)) {
            fuzz_reset_session(s);
        }
    }
    pthread_mutex_destroy(&s->write_lock);
    free(s);
    return 0;
}
