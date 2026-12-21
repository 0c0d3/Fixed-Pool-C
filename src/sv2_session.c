#include "stratum.h"

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <sodium.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "db.h"
#include "share.h"
#include "sv2.h"
#include "sv2_noise.h"
#include "vardiff.h"

#define SP_SV2_MAX_CHANNELS 10
#define SP_SV2_MAX_JOBS 32
#define SP_SV2_SESSION_MAX_MSG (256u * 1024u)
#define SP_SV2_STD_EXTRANONCE 12
#define SP_SV2_EXT_EXTRANONCE 8
#define SP_SV2_EN1_SIZE 4

struct sv2_job_ref {
    int used;
    uint32_t sv2_id;
    char pool_job_id[SP_MAX_ID];
    double difficulty;
    int version_rolling;
    uint32_t version_mask;
};

struct sv2_channel {
    int used;
    uint32_t id;
    int extended;
    char user_identity[257];
    char miner_address[SP_MAX_WORKER];
    char worker[SP_MAX_WORKER];
    float nominal_hash_rate;
    double difficulty;
    struct sp_target target;
    struct sp_target max_target;
    int has_max_target;
    uint8_t prefix[SP_SV2_STD_EXTRANONCE];
    size_t prefix_len;
    size_t extranonce_size;
    struct sp_share_cache share_cache;

    struct sv2_job_ref jobs[SP_SV2_MAX_JOBS];
    uint32_t next_job_id;
    uint32_t last_seq;
    uint64_t last_job_seq;
    uint8_t prev_hash_sent[32];
    int has_prev_hash;

    uint64_t accepted;
    uint64_t rejected;
    struct sp_vardiff_state vardiff;
    int manual_diff;
};

struct sv2_session {
    int fd;
    struct sp_pool *pool;
    struct sp_sv2_noise noise;
    uint16_t protocol_version;
    uint32_t flags;
    char vendor[256];
    char device[256];
    int setup_done;
    struct sv2_channel channels[SP_SV2_MAX_CHANNELS];
    size_t channel_count;
    uint8_t *inbuf;
    uint8_t *outbuf;
    time_t rate_window;
    unsigned rate_count;
    time_t connected_at;
};

static int retarget_channel(struct sv2_session *s, struct sv2_channel *ch,
                            double difficulty);

static atomic_ullong g_prefix_counter;
static uint8_t g_prefix_tag[3];
static pthread_once_t g_sv2_once = PTHREAD_ONCE_INIT;

static void sv2_process_once(void)
{
    randombytes_buf(g_prefix_tag, sizeof(g_prefix_tag));
}

static void ensure_sv2_process(void)
{
    pthread_once(&g_sv2_once, sv2_process_once);
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static void set_socket_timeouts(int fd, int recv_s, int send_s)
{
    struct timeval tv;

    tv.tv_sec = recv_s;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tv.tv_sec = send_s;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* Wait for socket input or a session wakeup (eventfd written by the job
 * broadcaster). The wakeup counter is drained here and is sticky, so a write
 * between the drain and the next poll still makes that poll return
 * immediately (no lost wakeup).
 *
 * Returns 1 for socket input, 2 for a wakeup, 0 on timeout, -1 on error.
 * wake_fd < 0 falls back to socket-only polling. */
int sp_sv2_wait_input(int fd, int wake_fd, int timeout_ms)
{
    struct pollfd pfd[2];
    nfds_t nfds = 1;
    int pr;

    if (fd < 0) {
        return -1;
    }
    pfd[0].fd = fd;
    pfd[0].events = POLLIN;
    pfd[0].revents = 0;
    if (wake_fd >= 0) {
        pfd[1].fd = wake_fd;
        pfd[1].events = POLLIN;
        pfd[1].revents = 0;
        nfds = 2;
    }
    pr = poll(pfd, nfds, timeout_ms);
    if (pr < 0) {
        return errno == EINTR ? 0 : -1;
    }
    if (pr == 0) {
        return 0;
    }
    if (nfds == 2 && (pfd[1].revents & POLLIN) != 0) {
        uint64_t v;

        while (read(wake_fd, &v, sizeof(v)) > 0) {
        }
        return 2;
    }
    if ((pfd[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
        return 1;
    }
    return 0;
}

static void target_be_to_u256_le(const struct sp_target *t, uint8_t out[32])
{
    for (size_t i = 0; i < 32; i++) {
        out[i] = t->be[31 - i];
    }
}

static void u256_le_to_target_be(const uint8_t in[32], struct sp_target *t)
{
    for (size_t i = 0; i < 32; i++) {
        t->be[i] = in[31 - i];
    }
}

static int u256_le_is_zero(const uint8_t in[32])
{
    for (size_t i = 0; i < 32; i++) {
        if (in[i] != 0) {
            return 0;
        }
    }
    return 1;
}

static int target_be_cmp(const struct sp_target *a, const struct sp_target *b)
{
    return memcmp(a->be, b->be, 32);
}

static void format_u32_hex(uint32_t v, char out[9])
{
    snprintf(out, 9, "%08x", v);
}

static int valid_identity(const char *id)
{
    size_t n = strlen(id);

    if (n == 0 || n > 256) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' ||
              c == ':')) {
            return 0;
        }
    }
    return 1;
}

static void split_identity(const char *identity, char *address, size_t addr_cap,
                           char *worker, size_t worker_cap)
{
    const char *dot = strrchr(identity, '.');

    if (dot == NULL) {
        snprintf(address, addr_cap, "%.*s", (int)(addr_cap - 1), identity);
        snprintf(worker, worker_cap, "default");
    } else {
        size_t n = (size_t)(dot - identity);
        if (n >= addr_cap) {
            n = addr_cap - 1;
        }
        memcpy(address, identity, n);
        address[n] = '\0';
        snprintf(worker, worker_cap, "%.*s", (int)(worker_cap - 1), dot + 1);
    }
}

static struct sv2_channel *find_channel(struct sv2_session *s, uint32_t id)
{
    /* Slots are sparse after a CloseChannel: channel_count is only the number
     * of live channels, not the highest used slot. Scan the whole table. */
    for (size_t i = 0; i < SP_SV2_MAX_CHANNELS; i++) {
        if (s->channels[i].used && s->channels[i].id == id) {
            return &s->channels[i];
        }
    }
    return NULL;
}

static struct sv2_channel *alloc_channel(struct sv2_session *s)
{
    for (size_t i = 0; i < SP_SV2_MAX_CHANNELS; i++) {
        if (!s->channels[i].used) {
            memset(&s->channels[i], 0, sizeof(s->channels[i]));
            s->channels[i].used = 1;
            s->channels[i].id = (uint32_t)(i + 1);
            s->channels[i].next_job_id = 0;
            s->channels[i].last_seq = 0;
            if (s->channel_count < SP_SV2_MAX_CHANNELS) {
                s->channel_count++;
            }
            return &s->channels[i];
        }
    }
    return NULL;
}

static struct sv2_job_ref *find_job(struct sv2_channel *ch, uint32_t sv2_id)
{
    for (size_t i = 0; i < SP_SV2_MAX_JOBS; i++) {
        if (ch->jobs[i].used && ch->jobs[i].sv2_id == sv2_id) {
            return &ch->jobs[i];
        }
    }
    return NULL;
}

static struct sv2_job_ref *add_job(struct sv2_channel *ch, uint32_t sv2_id,
                                   const char *pool_job_id, double difficulty,
                                   int version_rolling, uint32_t version_mask)
{
    struct sv2_job_ref *slot = NULL;

    for (size_t i = 0; i < SP_SV2_MAX_JOBS; i++) {
        if (!ch->jobs[i].used) {
            slot = &ch->jobs[i];
            break;
        }
    }
    if (slot == NULL) {
        /* evict the lowest sv2 id (oldest ring entry) */
        slot = &ch->jobs[0];
        for (size_t i = 1; i < SP_SV2_MAX_JOBS; i++) {
            if (ch->jobs[i].sv2_id < slot->sv2_id) {
                slot = &ch->jobs[i];
            }
        }
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    slot->sv2_id = sv2_id;
    snprintf(slot->pool_job_id, sizeof(slot->pool_job_id), "%s", pool_job_id);
    slot->difficulty = difficulty;
    slot->version_rolling = version_rolling;
    slot->version_mask = version_mask;
    return slot;
}

/* ------------------------------------------------------------------ */
/* Sending                                                             */
/* ------------------------------------------------------------------ */

static int sv2_send(struct sv2_session *s, const uint8_t *msg, size_t len)
{
    if (sp_sv2_noise_write_frame(&s->noise, msg, len) != 0) {
        return -1;
    }
    return 0;
}

static int sv2_send_logged(struct sv2_session *s, size_t len)
{
    if (len >= SP_SV2_HEADER_SIZE) {
        uint8_t type = s->outbuf[2];
        uint32_t mlen = (uint32_t)s->outbuf[3] | ((uint32_t)s->outbuf[4] << 8) |
                        ((uint32_t)s->outbuf[5] << 16);
        SP_LOGI(s->pool->log, "sv2 send type=0x%02x len=%u wire=%zu", type, mlen, len);
    }
    return sv2_send(s, s->outbuf, len);
}

static void send_share_error(struct sv2_session *s, uint32_t channel_id,
                             uint32_t seq, const char *code)
{
    size_t len = 0;
    if (sp_sv2_encode_submit_error(s->outbuf, SP_SV2_SESSION_MAX_MSG, &len,
                                  channel_id, seq, code) == 0) {
        (void)sv2_send_logged(s, len);
    }
}

static int send_job_to_channel(struct sv2_session *s, struct sv2_channel *ch,
                               const struct sp_job *j)
{
    uint32_t sv2_job_id;
    int new_prev;
    size_t len = 0;

    if (j == NULL) {
        return 0;
    }
    sv2_job_id = ++ch->next_job_id;
    if (sv2_job_id == 0) {
        sv2_job_id = ++ch->next_job_id;
    }
    new_prev = !ch->has_prev_hash ||
               memcmp(ch->prev_hash_sent, j->prevhash, 32) != 0;

    if (ch->extended) {
        struct sp_sv2_new_extended_job ej;

        memset(&ej, 0, sizeof(ej));
        ej.channel_id = ch->id;
        ej.job_id = sv2_job_id;
        ej.has_min_ntime = !new_prev;
        ej.min_ntime = j->ntime;
        ej.version = j->version;
        ej.version_rolling_allowed = s->pool->coin->version_rolling ? 1 : 0;
        ej.merkle_count = j->merkle_count;
        for (size_t i = 0; i < j->merkle_count; i++) {
            memcpy(ej.merkle_path[i], j->merkle[i], 32);
        }
        memcpy(ej.coinbase_prefix, j->coinb1, j->coinb1_len);
        ej.coinbase_prefix_len = j->coinb1_len;
        memcpy(ej.coinbase_suffix, j->coinb2, j->coinb2_len);
        ej.coinbase_suffix_len = j->coinb2_len;
        if (sp_sv2_encode_new_extended_job(s->outbuf, SP_SV2_SESSION_MAX_MSG, &len,
                                          &ej) != 0) {
            return -1;
        }
    } else {
        struct sp_sv2_new_job nj;
        uint8_t root[32];

        if (sp_share_merkle_root(j, ch->prefix, SP_SV2_EN1_SIZE,
                                ch->prefix + SP_SV2_EN1_SIZE,
                                ch->prefix_len - SP_SV2_EN1_SIZE, root) != 0) {
            return -1;
        }
        memset(&nj, 0, sizeof(nj));
        nj.channel_id = ch->id;
        nj.job_id = sv2_job_id;
        nj.has_min_ntime = !new_prev;
        nj.min_ntime = j->ntime;
        nj.version = j->version;
        memcpy(nj.merkle_root, root, 32);
        if (sp_sv2_encode_new_job(s->outbuf, SP_SV2_SESSION_MAX_MSG, &len, &nj) != 0) {
            return -1;
        }
    }
    if (sv2_send_logged(s, len) != 0) {
        return -1;
    }
    /* Version rolling applies to standard channels too: the wire only carries
       the flag on extended jobs, but the submit still rolls BIP320 bits and the
       Go pool validates them for every channel type. */
    add_job(ch, sv2_job_id, j->id, ch->difficulty,
            s->pool->coin->version_rolling,
            s->pool->coin->version_mask);

    if (new_prev) {
        struct sp_sv2_set_new_prev_hash ph;

        memset(&ph, 0, sizeof(ph));
        ph.channel_id = ch->id;
        ph.job_id = sv2_job_id;
        ph.min_ntime = j->ntime;
        ph.nbits = j->nbits;
        sp_prevhash_stratum_to_header(j->prevhash, ph.prev_hash);
        if (sp_sv2_encode_set_new_prev_hash(s->outbuf, SP_SV2_SESSION_MAX_MSG, &len,
                                           &ph) != 0 ||
            sv2_send_logged(s, len) != 0) {
            return -1;
        }
        memcpy(ch->prev_hash_sent, j->prevhash, 32);
        ch->has_prev_hash = 1;
    }
    ch->last_job_seq = j->seq;
    return 0;
}

static int check_jobs(struct sv2_session *s)
{
    struct sp_job j;

    if (s->channel_count == 0 || sp_job_manager_snapshot(&s->pool->job, &j) != 0) {
        return 0;
    }
    for (size_t i = 0; i < SP_SV2_MAX_CHANNELS; i++) {
        struct sv2_channel *ch = &s->channels[i];
        if (!ch->used) {
            continue;
        }
        if (ch->last_job_seq != j.seq) {
            if (send_job_to_channel(s, ch, &j) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Channel open                                                        */
/* ------------------------------------------------------------------ */

static int target_to_difficulty(const struct sp_target *t, double *out)
{
    double d = sp_target_difficulty(t);
    if (!(d > 0) || !isfinite(d)) {
        return -1;
    }
    *out = d;
    return 0;
}

static void next_prefix_standard(uint8_t out[SP_SV2_STD_EXTRANONCE])
{
    uint64_t counter = atomic_fetch_add(&g_prefix_counter, 1) + 1;

    ensure_sv2_process();
    out[0] = 0x80;
    memcpy(out + 1, g_prefix_tag, 3);
    for (int i = 0; i < 8; i++) {
        out[4 + i] = (uint8_t)(counter >> (8 * (7 - i)));
    }
}

static void next_prefix_extended(uint8_t out[SP_SV2_EN1_SIZE])
{
    uint64_t counter = atomic_fetch_add(&g_prefix_counter, 1) + 1;
    uint32_t v = 0xC0000000u | (uint32_t)(counter & 0x3FFFFFFFu);

    out[0] = (uint8_t)(v >> 24);
    out[1] = (uint8_t)(v >> 16);
    out[2] = (uint8_t)(v >> 8);
    out[3] = (uint8_t)v;
}

static int open_channel_common(struct sv2_session *s, const struct sp_sv2_open_channel *msg,
                               int extended, uint16_t min_extranonce)
{
    struct sv2_channel *ch;
    struct sp_target target;
    double difficulty = s->pool->coin->initial_difficulty;
    size_t len = 0;

    if (!s->setup_done) {
        return -1;
    }
    if (!valid_identity(msg->user_identity)) {
        if (sp_sv2_encode_open_channel_error(s->outbuf, SP_SV2_SESSION_MAX_MSG, &len,
                                            msg->request_id,
                                            SP_SV2_ERR_UNKNOWN_USER) == 0) {
            (void)sv2_send_logged(s, len);
        }
        return 0;
    }
    if (!isfinite((double)msg->nominal_hash_rate) || msg->nominal_hash_rate <= 0) {
        return -1;
    }
    if (extended && min_extranonce > SP_SV2_EXT_EXTRANONCE) {
        if (sp_sv2_encode_open_channel_error(s->outbuf, SP_SV2_SESSION_MAX_MSG, &len,
                                            msg->request_id,
                                            SP_SV2_ERR_UNSUPPORTED_MIN_EXTRANONCE) == 0) {
            (void)sv2_send_logged(s, len);
        }
        return 0;
    }
    if (s->channel_count >= SP_SV2_MAX_CHANNELS) {
        if (sp_sv2_encode_open_channel_error(s->outbuf, SP_SV2_SESSION_MAX_MSG, &len,
                                            msg->request_id,
                                            "max-channels-exceeded") == 0) {
            (void)sv2_send_logged(s, len);
        }
        return 0;
    }
    if (sp_difficulty_to_target(difficulty, &target) != 0) {
        return -1;
    }
    /* Honour the miner's max_target (easiest target it accepts). */
    if (!u256_le_is_zero(msg->max_target)) {
        struct sp_target miner_max;
        u256_le_to_target_be(msg->max_target, &miner_max);
        if (target_be_cmp(&target, &miner_max) > 0) {
            target = miner_max;
            if (target_to_difficulty(&target, &difficulty) != 0) {
                difficulty = s->pool->coin->initial_difficulty;
            }
        }
    }

    ch = alloc_channel(s);
    if (ch == NULL) {
        return -1;
    }
    ch->extended = extended;
    snprintf(ch->user_identity, sizeof(ch->user_identity), "%s", msg->user_identity);
    split_identity(msg->user_identity, ch->miner_address, sizeof(ch->miner_address),
                   ch->worker, sizeof(ch->worker));
    ch->nominal_hash_rate = msg->nominal_hash_rate;
    ch->difficulty = difficulty;
    ch->target = target;
    sp_vardiff_init(&ch->vardiff, s->pool->coin->vardiff_enabled,
                    s->pool->coin->vardiff_min, s->pool->coin->vardiff_max,
                    s->pool->coin->vardiff_target_time,
                    s->pool->coin->vardiff_retarget_time, difficulty);
    if (!u256_le_is_zero(msg->max_target)) {
        u256_le_to_target_be(msg->max_target, &ch->max_target);
        ch->has_max_target = 1;
    }
    if (extended) {
        ch->prefix_len = SP_SV2_EN1_SIZE;
        ch->extranonce_size = SP_SV2_EXT_EXTRANONCE;
        next_prefix_extended(ch->prefix);
    } else {
        ch->prefix_len = SP_SV2_STD_EXTRANONCE;
        ch->extranonce_size = 0;
        next_prefix_standard(ch->prefix);
    }

    {
        uint8_t target_u256[32];
        target_be_to_u256_le(&target, target_u256);
        if (extended) {
            if (sp_sv2_encode_open_extended_success(
                    s->outbuf, SP_SV2_SESSION_MAX_MSG, &len, msg->request_id, ch->id,
                    target_u256, (uint16_t)ch->extranonce_size, ch->prefix,
                    ch->prefix_len, 0) != 0) {
                return -1;
            }
        } else {
            if (sp_sv2_encode_open_standard_success(
                    s->outbuf, SP_SV2_SESSION_MAX_MSG, &len, msg->request_id, ch->id,
                    target_u256, ch->prefix, ch->prefix_len, 0) != 0) {
                return -1;
            }
        }
        if (sv2_send_logged(s, len) != 0) {
            return -1;
        }
    }
    {
        struct sp_job j;
        if (sp_job_manager_snapshot(&s->pool->job, &j) == 0) {
            if (send_job_to_channel(s, ch, &j) != 0) {
                return -1;
            }
        }
    }
    SP_LOGI(s->pool->log,
            "sv2 channel opened coin=%s channel=%u extended=%d user=%s",
            s->pool->coin->symbol, ch->id, extended, ch->miner_address);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Shares                                                              */
/* ------------------------------------------------------------------ */

static uint64_t share_sum(double difficulty)
{
    if (!(difficulty >= 1.0) || !isfinite(difficulty)) {
        return 1;
    }
    if (difficulty >= 1.8e19) {
        return UINT64_MAX;
    }
    return (uint64_t)difficulty;
}

static void handle_submit(struct sv2_session *s, int extended, const uint8_t *payload,
                          size_t len)
{
    struct sp_sv2_submit_standard std;
    struct sp_sv2_submit_extended ext;
    uint32_t channel_id;
    uint32_t seq;
    uint32_t job_id;
    uint32_t nonce;
    uint32_t ntime;
    uint32_t version;
    uint8_t en2[32];
    size_t en2_len;
    struct sv2_channel *ch;
    struct sv2_job_ref *ref;
    struct sp_job j;
    struct sp_share_result r;
    char en2_hex[65];
    char ntime_hex[9];
    char nonce_hex[9];
    char vbits_hex[9];
    uint32_t mask;
    uint32_t bits;
    double share_diff;
    int rc;

    if (extended) {
        if (sp_sv2_decode_submit_extended(payload, len, &ext) != 0) {
            return;
        }
        channel_id = ext.base.channel_id;
        seq = ext.base.sequence_num;
        job_id = ext.base.job_id;
        nonce = ext.base.nonce;
        ntime = ext.base.ntime;
        version = ext.base.version;
        memcpy(en2, ext.extranonce, ext.extranonce_len);
        en2_len = ext.extranonce_len;
    } else {
        if (sp_sv2_decode_submit_standard(payload, len, &std) != 0) {
            return;
        }
        channel_id = std.channel_id;
        seq = std.sequence_num;
        job_id = std.job_id;
        nonce = std.nonce;
        ntime = std.ntime;
        version = std.version;
        en2_len = 0;
    }
    ch = find_channel(s, channel_id);
    if (ch == NULL || ch->extended != extended) {
        SP_LOGW(s->pool->log, "sv2 share rejected channel=%u seq=%u reason=invalid-channel", channel_id, seq);
        send_share_error(s, channel_id, seq, SP_SV2_ERR_INVALID_CHANNEL_ID);
        return;
    }
    if (!extended) {
        memcpy(en2, ch->prefix + SP_SV2_EN1_SIZE, SP_SV2_STD_EXTRANONCE - SP_SV2_EN1_SIZE);
        en2_len = SP_SV2_STD_EXTRANONCE - SP_SV2_EN1_SIZE;
    } else if (en2_len != ch->extranonce_size) {
        SP_LOGW(s->pool->log, "sv2 share rejected channel=%u seq=%u reason=invalid-extranonce", channel_id, seq);
        send_share_error(s, channel_id, seq, SP_SV2_ERR_INVALID_EXTRANONCE);
        return;
    }
    ref = find_job(ch, job_id);
    if (ref == NULL) {
        SP_LOGW(s->pool->log, "sv2 share rejected channel=%u seq=%u job=%u reason=invalid-job", channel_id, seq, job_id);
        send_share_error(s, channel_id, seq, SP_SV2_ERR_INVALID_JOB_ID);
        return;
    }
    /* Snapshot the per-job difficulty: retarget/vardiff below can evict this
     * job entry from the channel's ring before the success message is built. */
    share_diff = ref->difficulty;
    if (sp_job_manager_snapshot(&s->pool->job, &j) != 0 ||
        strcmp(j.id, ref->pool_job_id) != 0) {
        SP_LOGW(s->pool->log, "sv2 share rejected channel=%u seq=%u job=%u reason=stale", channel_id, seq, job_id);
        send_share_error(s, channel_id, seq, SP_SV2_ERR_STALE_SHARE);
        return;
    }
    mask = ref->version_rolling ? ref->version_mask : 0;
    if ((version & ~mask) != (j.version & ~mask)) {
        SP_LOGW(s->pool->log, "sv2 share rejected channel=%u seq=%u reason=invalid-version v=%08x jobv=%08x mask=%08x", channel_id, seq, version, j.version, mask);
        send_share_error(s, channel_id, seq, "invalid-version");
        return;
    }
    bits = version & mask;
    sp_hex_encode(en2, en2_len, en2_hex);
    format_u32_hex(ntime, ntime_hex);
    format_u32_hex(nonce, nonce_hex);
    format_u32_hex(bits, vbits_hex);

    rc = -1;
    memset(&r, 0, sizeof(r));
    {
        /* Validate against the difficulty that was in effect when THIS job
         * was sent, not the channel's current one: after a vardiff retarget,
         * shares already in flight for the previous job must still be
         * accepted at the difficulty the miner was working with (the Go
         * pool does the same per job). */
        struct sp_target share_target;
        if (sp_difficulty_to_target(ref->difficulty, &share_target) == 0) {
            rc = sp_share_validate_cached(&j, &share_target, ch->prefix,
                                          SP_SV2_EN1_SIZE, j.id, en2_hex,
                                          ntime_hex, nonce_hex, vbits_hex,
                                          en2_len, ref->version_rolling, mask,
                                          &ch->share_cache, &r);
        }
    }
    if (rc != 0) {
        ch->rejected++;
        __atomic_add_fetch(&s->pool->rejected, 1, __ATOMIC_RELAXED);
        if (rc == 21) {
            sp_pool_stat_inc(s->pool, 2);
            send_share_error(s, channel_id, seq, SP_SV2_ERR_STALE_SHARE);
        } else if (rc == 23) {
            sp_pool_stat_inc(s->pool, 3);
            send_share_error(s, channel_id, seq, SP_SV2_ERR_DIFFICULTY_TOO_LOW);
        } else {
            sp_pool_stat_inc(s->pool, 4);
            send_share_error(s, channel_id, seq, "invalid-share");
        }
        return;
    }
    {
        int dup;
        pthread_mutex_lock(&s->pool->dups_lock);
        dup = sp_dup_check_and_add_ex(&s->pool->dups, ch->prefix, SP_SV2_EN1_SIZE,
                                      j.id, &r);
        pthread_mutex_unlock(&s->pool->dups_lock);
        if (dup) {
            ch->rejected++;
            __atomic_add_fetch(&s->pool->rejected, 1, __ATOMIC_RELAXED);
            sp_pool_stat_inc(s->pool, 5);
            SP_LOGW(s->pool->log, "sv2 share rejected channel=%u seq=%u reason=duplicate", channel_id, seq);
            send_share_error(s, channel_id, seq, "duplicate-share");
            return;
        }
    }
    ch->accepted++;
    ch->last_seq = seq;
    sp_pool_stat_inc(s->pool, 0);
    if (!ch->manual_diff) {
        struct sp_vardiff_result vr;
        if (sp_vardiff_on_share(&ch->vardiff, time(NULL), 0, &vr) == 1 && vr.changed) {
            double old = ch->difficulty;
            if (retarget_channel(s, ch, vr.new_diff) == 0) {
                SP_LOGI(s->pool->log,
                        "vardiff sv2 channel=%u old=%.9g new=%.9g interval=%.2fs",
                        ch->id, old, ch->difficulty, vr.interval);
            }
        }
    }
    sp_pool_note_best(s->pool, r.actual_difficulty, r.hash);
    {
        char identity[SP_MAX_WORKER * 2];
        if (strcmp(ch->worker, "default") == 0) {
            snprintf(identity, sizeof(identity), "%s", ch->miner_address);
        } else {
            snprintf(identity, sizeof(identity), "%s.%s", ch->miner_address,
                     ch->worker);
        }
        sp_pool_note_share_sample(s->pool, identity, ch->difficulty,
                                  r.actual_difficulty);
    }
    {
        size_t out_len = 0;
        if (sp_sv2_encode_submit_success(s->outbuf, SP_SV2_SESSION_MAX_MSG, &out_len,
                                        channel_id, seq, 1,
                                        share_sum(share_diff)) == 0) {
            (void)sv2_send_logged(s, out_len);
        }
    }
    SP_LOGD(s->pool->log,
            "sv2 share accepted coin=%s worker=%s height=%llu diff=%.9g actual=%.9g",
            s->pool->coin->symbol, ch->worker, (unsigned long long)j.height,
            ch->difficulty, r.actual_difficulty);
    {
        char hash_hex[65];
        struct sp_target t;
        sp_hash_to_target(r.hash, &t);
        sp_hex_encode(t.be, SP_SHA256_LEN, hash_hex);
        if (s->pool->db != NULL) {
            sp_db_record_share(s->pool->db, s->pool->coin->pool_id,
                               s->pool->coin->symbol, j.height, ch->difficulty,
                               r.actual_difficulty, j.network_difficulty,
                               ch->miner_address, ch->worker, s->vendor,
                               "sv2", "stratum-v2", hash_hex);
        }
        if (r.is_block) {
            struct sp_block_candidate cand;
            char berr[256];

            if (sp_job_build_block(&s->pool->job, &j, ch->prefix, SP_SV2_EN1_SIZE,
                                   en2, en2_len, r.ntime, r.nonce, r.version, &cand,
                                   berr, sizeof(berr)) == 0) {
                SP_LOGI(s->pool->log,
                        "sv2 block found coin=%s height=%llu hash=%s worker=%s: queued",
                        s->pool->coin->symbol, (unsigned long long)cand.height,
                        cand.hash, ch->miner_address);
                sp_pool_submit_block(s->pool, &cand, ch->miner_address);
            } else {
                SP_LOGE(s->pool->log,
                        "sv2 block found but not assemblable coin=%s height=%llu worker=%s: %s",
                        s->pool->coin->symbol, (unsigned long long)j.height,
                        ch->miner_address, berr);
                sp_pool_note_block(s->pool, j.height, hash_hex, ch->miner_address,
                                   j.network_difficulty, 0);
                if (s->pool->db != NULL) {
                    sp_db_record_block(s->pool->db, s->pool->coin->pool_id,
                                       s->pool->coin->symbol, j.height,
                                       j.network_difficulty, ch->miner_address,
                                       "failed", 0.0, hash_hex);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Message dispatch                                                    */
/* ------------------------------------------------------------------ */

static int retarget_channel(struct sv2_session *s, struct sv2_channel *ch,
                            double difficulty)
{
    uint8_t u256[32];
    size_t len = 0;
    struct sp_target target;

    if (sp_difficulty_to_target(difficulty, &target) != 0) {
        return -1;
    }
    if (ch->has_max_target && target_be_cmp(&target, &ch->max_target) > 0) {
        target = ch->max_target;
        if (target_to_difficulty(&target, &difficulty) != 0) {
            return -1;
        }
    }
    ch->difficulty = difficulty;
    ch->target = target;
    sp_vardiff_init(&ch->vardiff, s->pool->coin->vardiff_enabled,
                    s->pool->coin->vardiff_min, s->pool->coin->vardiff_max,
                    s->pool->coin->vardiff_target_time,
                    s->pool->coin->vardiff_retarget_time, difficulty);
    target_be_to_u256_le(&target, u256);
    {
        struct sp_sv2_set_target st = {.channel_id = ch->id};
        memcpy(st.max_target, u256, 32);
        if (sp_sv2_encode_set_target(s->outbuf, SP_SV2_SESSION_MAX_MSG, &len, &st) != 0 ||
            sv2_send_logged(s, len) != 0) {
            return -1;
        }
    }
    {
        struct sp_job j;
        if (sp_job_manager_snapshot(&s->pool->job, &j) == 0) {
            return send_job_to_channel(s, ch, &j);
        }
    }
    return 0;
}

static void handle_update_channel(struct sv2_session *s, const uint8_t *payload,
                                  size_t len)
{
    struct sp_sv2_update_channel m;
    struct sv2_channel *ch;

    if (sp_sv2_decode_update_channel(payload, len, &m) != 0) {
        return;
    }
    ch = find_channel(s, m.channel_id);
    if (ch == NULL) {
        size_t out_len = 0;
        if (sp_sv2_encode_update_channel_error(s->outbuf, SP_SV2_SESSION_MAX_MSG,
                                              &out_len, m.channel_id,
                                              SP_SV2_ERR_INVALID_CHANNEL_ID) == 0) {
            (void)sv2_send_logged(s, out_len);
        }
        return;
    }
    if (isfinite((double)m.nominal_hash_rate) && m.nominal_hash_rate > 0) {
        ch->nominal_hash_rate = m.nominal_hash_rate;
    }
    if (!u256_le_is_zero(m.maximum_target)) {
        u256_le_to_target_be(m.maximum_target, &ch->max_target);
        ch->has_max_target = 1;
        if (target_be_cmp(&ch->target, &ch->max_target) > 0) {
            double d;
            if (target_to_difficulty(&ch->max_target, &d) == 0) {
                (void)retarget_channel(s, ch, d);
            }
        }
    }
}

static void handle_set_custom_target(struct sv2_session *s, const uint8_t *payload,
                                     size_t len)
{
    struct sp_sv2_set_target m;
    struct sv2_channel *ch;
    double d;

    if (sp_sv2_decode_set_custom_target(payload, len, &m) != 0) {
        return;
    }
    ch = find_channel(s, m.channel_id);
    if (ch == NULL) {
        return;
    }
    if (!s->pool->coin->allow_miner_override) {
        SP_LOGI(s->pool->log, "sv2 SetCustomTarget ignored (allowMinerOverride=false)");
        return;
    }
    /* Only an honored request pins the channel difficulty; an ignored one
     * must not silently disable vardiff. */
    {
        struct sp_target t;
        u256_le_to_target_be(m.max_target, &t);
        if (target_to_difficulty(&t, &d) != 0) {
            return;
        }
    }
    ch->manual_diff = 1;
    if (d < 0.001) {
        d = 0.001;
    }
    if (d > 1e9) {
        d = 1e9;
    }
    (void)retarget_channel(s, ch, d);
}

static void handle_close_channel(struct sv2_session *s, const uint8_t *payload,
                                 size_t len)
{
    uint32_t channel_id;

    if (sp_sv2_decode_close_channel(payload, len, &channel_id) != 0) {
        return;
    }
    for (size_t i = 0; i < SP_SV2_MAX_CHANNELS; i++) {
        if (s->channels[i].used && s->channels[i].id == channel_id) {
            s->channels[i].used = 0;
            if (s->channel_count > 0) {
                s->channel_count--;
            }
            SP_LOGI(s->pool->log, "sv2 channel closed channel=%u", channel_id);
            break;
        }
    }
}

static int handle_message(struct sv2_session *s, uint8_t msg_type,
                          const uint8_t *payload, size_t len)
{
    switch (msg_type) {
    case SP_SV2_MSG_SETUP_CONNECTION: {
        struct sp_sv2_setup_connection m;
        size_t out_len = 0;

        if (s->setup_done || sp_sv2_decode_setup_connection(payload, len, &m) != 0) {
            return -1;
        }
        SP_LOGI(s->pool->log,
                "sv2 setup protocol=%u min=%u max=%u flags=0x%x vendor=%s device=%s",
                m.protocol, m.min_version, m.max_version, m.flags, m.vendor, m.device);
        if (m.protocol != SP_SV2_PROTOCOL_MINING) {
            (void)sp_sv2_encode_setup_error(s->outbuf, SP_SV2_SESSION_MAX_MSG, &out_len,
                                           0, SP_SV2_ERR_UNSUPPORTED_PROTOCOL);
            (void)sv2_send_logged(s, out_len);
            return -1;
        }
        if (m.max_version < SP_SV2_PROTOCOL_VERSION ||
            m.min_version > SP_SV2_PROTOCOL_VERSION) {
            (void)sp_sv2_encode_setup_error(s->outbuf, SP_SV2_SESSION_MAX_MSG, &out_len,
                                           0, SP_SV2_ERR_PROTOCOL_VERSION_MISMATCH);
            (void)sv2_send_logged(s, out_len);
            return -1;
        }
        if ((m.flags & SP_SV2_FLAG_REQUIRES_WORK_SELECTION) != 0) {
            (void)sp_sv2_encode_setup_error(s->outbuf, SP_SV2_SESSION_MAX_MSG, &out_len,
                                           SP_SV2_FLAG_REQUIRES_WORK_SELECTION,
                                           SP_SV2_ERR_UNSUPPORTED_FEATURE_FLAGS);
            (void)sv2_send_logged(s, out_len);
            return -1;
        }
        s->protocol_version = SP_SV2_PROTOCOL_VERSION;
        s->flags = m.flags;
        snprintf(s->vendor, sizeof(s->vendor), "%s", m.vendor);
        snprintf(s->device, sizeof(s->device), "%s", m.device);
        s->setup_done = 1;
        if (sp_sv2_encode_setup_success(s->outbuf, SP_SV2_SESSION_MAX_MSG, &out_len,
                                       SP_SV2_PROTOCOL_VERSION, 0) != 0 ||
            sv2_send_logged(s, out_len) != 0) {
            return -1;
        }
        SP_LOGI(s->pool->log, "sv2 setup coin=%s vendor=%s device=%s",
                s->pool->coin->symbol, s->vendor, s->device);
        return 0;
    }
    case SP_SV2_MSG_OPEN_STANDARD_CHANNEL: {
        struct sp_sv2_open_channel m;
        if (sp_sv2_decode_open_standard(payload, len, &m) != 0) {
            return -1;
        }
        return open_channel_common(s, &m, 0, 0);
    }
    case SP_SV2_MSG_OPEN_EXTENDED_CHANNEL: {
        struct sp_sv2_open_extended_channel m;
        if (sp_sv2_decode_open_extended(payload, len, &m) != 0) {
            return -1;
        }
        return open_channel_common(s, &m.base, 1, m.min_extranonce_size);
    }
    case SP_SV2_MSG_SUBMIT_SHARES_STANDARD:
        handle_submit(s, 0, payload, len);
        return 0;
    case SP_SV2_MSG_SUBMIT_SHARES_EXTENDED:
        handle_submit(s, 1, payload, len);
        return 0;
    case SP_SV2_MSG_UPDATE_CHANNEL:
        handle_update_channel(s, payload, len);
        return 0;
    case SP_SV2_MSG_SET_CUSTOM_TARGET:
        handle_set_custom_target(s, payload, len);
        return 0;
    case SP_SV2_MSG_CLOSE_CHANNEL:
        handle_close_channel(s, payload, len);
        return 0;
    default:
        SP_LOGI(s->pool->log, "sv2 unknown message type=%u len=%zu", msg_type, len);
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* Session entry point                                                 */
/* ------------------------------------------------------------------ */

int sp_sv2_session_run(int fd, struct sp_pool *pool, int wake_fd)
{
    struct sv2_session *s;
    char err[256];
    int rc = -1;
    unsigned pre_setup = 0;
    time_t last_activity;
    time_t setup_started;

    if (pool == NULL || !pool->sv2_keys_ok) {
        return -1;
    }
    s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return -1;
    }
    s->fd = fd;
    s->pool = pool;
    s->rate_window = time(NULL);
    s->connected_at = s->rate_window;
    ensure_sv2_process();

    set_socket_timeouts(fd, 10, 10);
    if (sp_sv2_noise_server(fd, &pool->sv2_keys, &s->noise, err, sizeof(err)) != 0) {
        SP_LOGW(pool->log, "sv2 handshake failed coin=%s: %s", pool->coin->symbol, err);
        goto done;
    }
    SP_LOGI(pool->log,
            "sv2 handshake complete coin=%s act3=%d act3_len=%d act3_avail=%zu "
            "trial80=%d trial48=%d",
            pool->coin->symbol, s->noise.act3, s->noise.act3_len,
            s->noise.act3_avail, s->noise.act3_trial80, s->noise.act3_trial48);
    s->inbuf = malloc(SP_SV2_SESSION_MAX_MSG);
    s->outbuf = malloc(SP_SV2_SESSION_MAX_MSG);
    if (s->inbuf == NULL || s->outbuf == NULL) {
        goto done;
    }
    set_socket_timeouts(fd, 60, 10);

    last_activity = time(NULL);
    setup_started = last_activity;
    while (!__atomic_load_n(&pool->shutdown, __ATOMIC_RELAXED)) {
        int wake;
        time_t now = time(NULL);

        /* Deadlines mirroring the Go V2 server (PreSetupTimeout 10s,
         * ReadTimeout afterwards) and the V1 idle timeout. Without them an
         * idle or slowloris connection pins a session slot forever: the
         * poll() below never calls recv(), so SO_RCVTIMEO cannot fire. */
        if (!s->setup_done) {
            if (now - setup_started >= 10) {
                SP_LOGW(pool->log, "sv2 pre-setup timeout coin=%s",
                        pool->coin->symbol);
                break;
            }
        } else if (pool->coin->conn_timeout_s > 0 &&
                   now - last_activity >= pool->coin->conn_timeout_s) {
            SP_LOGW(pool->log, "sv2 idle timeout coin=%s", pool->coin->symbol);
            break;
        }
        /* The 1 s timeout is only a safety net: a new job (or any
         * cross-thread event) writes wake_fd and returns immediately. */
        wake = sp_sv2_wait_input(fd, wake_fd, 1000);
        if (wake < 0) {
            break;
        }
        if (wake == 1) {
            size_t frame_len = 0;
            uint16_t ext;
            uint8_t msg_type;
            uint32_t msg_len;

            {
                char ferr[160];
                if (sp_sv2_noise_read_frame(&s->noise, s->inbuf,
                                            SP_SV2_SESSION_MAX_MSG, &frame_len,
                                            ferr, sizeof(ferr)) != 0) {
                    SP_LOGW(pool->log, "sv2 frame read failed coin=%s: %s; closing",
                            pool->coin->symbol, ferr);
                    break;
                }
            }
            last_activity = time(NULL);
            if (sp_sv2_decode_header(s->inbuf, &ext, &msg_type, &msg_len) != 0 ||
                frame_len != SP_SV2_HEADER_SIZE + (size_t)msg_len) {
                SP_LOGW(pool->log, "sv2 invalid header coin=%s; closing",
                        pool->coin->symbol);
                break;
            }
            SP_LOGI(pool->log, "sv2 recv type=0x%02x len=%u ext=0x%04x",
                    msg_type, msg_len, ext);
            if ((ext & ~SP_SV2_CHANNEL_BIT) != 0) {
                continue; /* unknown protocol extension */
            }
            if (!s->setup_done) {
                if (++pre_setup > 20) {
                    break;
                }
            }
            {
                time_t now = time(NULL);
                int limit = pool->coin->rate_limit > 0 ? pool->coin->rate_limit : 100;

                /* Binary framing has its own floor: 50 msg/s is the least a
                   real SV2 session needs for handshake + job + shares. */
                if (limit < 50) {
                    limit = 50;
                }
                if (now != s->rate_window) {
                    s->rate_window = now;
                    s->rate_count = 0;
                }
                if (++s->rate_count > (unsigned)limit) {
                    /* Same ramp-up grace as V1: drop excess messages during
                     * the first two minutes instead of killing the session;
                     * the channel vardiff converges meanwhile. */
                    if (s->channel_count > 0 &&
                        now - s->connected_at <= 120) {
                        continue;
                    }
                    break;
                }
            }
            if (handle_message(s, msg_type, s->inbuf + SP_SV2_HEADER_SIZE,
                               msg_len) != 0) {
                SP_LOGW(pool->log, "sv2 closing after type=0x%02x coin=%s",
                        msg_type, pool->coin->symbol);
                break;
            }
        }
        if (check_jobs(s) != 0) {
            break;
        }
    }
    rc = 0;

done:
    free(s->inbuf);
    free(s->outbuf);
    sodium_memzero(&s->noise, sizeof(s->noise));
    free(s);
    return rc;
}
