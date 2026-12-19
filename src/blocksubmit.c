#include "blocksubmit.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "db.h"
#include "log.h"
#include "stratum.h"

#define SP_BS_MAX_PENDING 64
#define SP_BS_RETRY_MIN 5
#define SP_BS_RETRY_MAX 300
#define SP_BS_SPOOL_EXT ".blk"
#define SP_BS_MAX_FILE (64u * 1024u * 1024u)

struct sp_pending_block {
    struct sp_block_candidate cand;
    char worker[SP_MAX_WORKER];
    int attempts;
    time_t next_try;
    char last_error[256];
    time_t submit_started;
    time_t submit_finished;
    int submit_result_valid; /* node answered (even with a null result) */
    char submit_result[256];
    char submit_error[256];
    char submitted_node[SP_MAX_ID];
    struct sp_pending_block *next;
};

struct sp_blocksubmit {
    struct sp_pool *pool;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    int stop;
    int started;
    char spool_dir[SP_MAX_PATH];
    struct sp_pending_block *head;
    size_t count;
    struct sp_blocksubmit_metrics metrics;
};

static int mkdir_p(const char *path)
{
    char tmp[SP_MAX_PATH];
    size_t len;

    if (path == NULL || path[0] == '\0') {
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s", path);
    len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static void spool_name(const struct sp_blocksubmit *bs,
                       const struct sp_block_candidate *cand, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%" PRIu64 "-%s%s", bs->spool_dir, cand->height,
             cand->hash, SP_BS_SPOOL_EXT);
}

/* Copy a value into a spool field, replacing control bytes so one field stays
 * on one line (the spool format is line based). */
static void spool_field(char *dst, size_t cap, const char *src)
{
    size_t o = 0;

    if (cap == 0) {
        return;
    }
    if (src == NULL) {
        src = "";
    }
    for (size_t i = 0; src[i] != '\0' && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];

        dst[o++] = (c >= 32 && c != 127) ? (char)c : '.';
    }
    dst[o] = '\0';
}

/* Persist one entry (atomic replace). Returns 0 on success or when no spool
 * directory is configured. */
static int spool_write(const struct sp_blocksubmit *bs,
                       const struct sp_pending_block *b)
{
    char name[SP_MAX_PATH + 160];
    char tmp[SP_MAX_PATH + 176];
    char safe_worker[SP_MAX_WORKER];
    char safe_error[sizeof(b->last_error)];
    char safe_prevhash[sizeof(b->cand.prevhash)];
    char safe_template[sizeof(b->cand.template_id)];
    char safe_result[sizeof(b->submit_result)];
    char safe_submit_error[sizeof(b->submit_error)];
    char safe_node[sizeof(b->submitted_node)];
    int fd;
    int ok = 1;

    if (bs->spool_dir[0] == '\0') {
        return 0;
    }
    spool_name(bs, &b->cand, name, sizeof(name));
    snprintf(tmp, sizeof(tmp), "%s.tmp", name);
    spool_field(safe_worker, sizeof(safe_worker), b->worker);
    spool_field(safe_error, sizeof(safe_error), b->last_error);
    spool_field(safe_prevhash, sizeof(safe_prevhash), b->cand.prevhash);
    spool_field(safe_template, sizeof(safe_template), b->cand.template_id);
    spool_field(safe_result, sizeof(safe_result), b->submit_result);
    spool_field(safe_submit_error, sizeof(safe_submit_error), b->submit_error);
    spool_field(safe_node, sizeof(safe_node), b->submitted_node);

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -1;
    }
    ok &= dprintf(fd,
                  "SPBLOCK1\n"
                  "pool=%s\n"
                  "height=%" PRIu64 "\n"
                  "hash=%s\n"
                  "worker=%s\n"
                  "netdiff=%.17g\n"
                  "reward=%" PRIu64 "\n"
                  "prevhash=%s\n"
                  "ntime=%u\n"
                  "template=%s\n"
                  "found=%lld\n"
                  "attempts=%d\n"
                  "next=%lld\n"
                  "submit_started=%lld\n"
                  "submit_finished=%lld\n"
                  "submit_result_valid=%d\n"
                  "submit_result=%s\n"
                  "submit_error=%s\n"
                  "node=%s\n"
                  "error=%s\n"
                  "hex=%s\n",
                  bs->pool->coin->pool_id, b->cand.height, b->cand.hash,
                  safe_worker, b->cand.network_difficulty, b->cand.coinbase_value,
                  safe_prevhash, b->cand.ntime, safe_template,
                  (long long)b->cand.found_at, b->attempts, (long long)b->next_try,
                  (long long)b->submit_started, (long long)b->submit_finished,
                  b->submit_result_valid, safe_result, safe_submit_error, safe_node,
                  safe_error, b->cand.block_hex != NULL ? b->cand.block_hex : "") > 0;
    if (fsync(fd) != 0) {
        ok = 0;
    }
    close(fd);
    if (!ok || rename(tmp, name) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void spool_remove(const struct sp_blocksubmit *bs,
                         const struct sp_block_candidate *cand)
{
    char name[SP_MAX_PATH + 160];

    if (bs->spool_dir[0] == '\0') {
        return;
    }
    spool_name(bs, cand, name, sizeof(name));
    (void)unlink(name);
}

static char *read_file(const char *path, size_t *len_out)
{
    struct stat st;
    char *buf;
    size_t off = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        return NULL;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (unsigned long long)st.st_size > SP_BS_MAX_FILE) {
        close(fd);
        return NULL;
    }
    buf = malloc((size_t)st.st_size + 1);
    if (buf == NULL) {
        close(fd);
        return NULL;
    }
    while (off < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + off, (size_t)st.st_size - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return NULL;
        }
        if (n == 0) {
            break;
        }
        off += (size_t)n;
    }
    close(fd);
    if (off != (size_t)st.st_size) {
        free(buf);
        return NULL;
    }
    buf[off] = '\0';
    *len_out = off;
    return buf;
}

/* Parse a spool file into an entry. Returns 0 on success. */
static int spool_read(const char *path, struct sp_pending_block *b)
{
    size_t len = 0;
    char *data = read_file(path, &len);
    char *save = NULL;
    char *line;
    int header = 0;
    int ok = 0;

    (void)len;
    if (data == NULL) {
        return -1;
    }
    memset(b, 0, sizeof(*b));
    for (line = strtok_r(data, "\n", &save); line != NULL;
         line = strtok_r(NULL, "\n", &save)) {
        if (strcmp(line, "SPBLOCK1") == 0) {
            header = 1;
        } else if (strncmp(line, "height=", 7) == 0) {
            b->cand.height = strtoull(line + 7, NULL, 10);
        } else if (strncmp(line, "hash=", 5) == 0) {
            snprintf(b->cand.hash, sizeof(b->cand.hash), "%s", line + 5);
        } else if (strncmp(line, "worker=", 7) == 0) {
            snprintf(b->worker, sizeof(b->worker), "%s", line + 7);
        } else if (strncmp(line, "netdiff=", 8) == 0) {
            b->cand.network_difficulty = strtod(line + 8, NULL);
        } else if (strncmp(line, "reward=", 7) == 0) {
            b->cand.coinbase_value = strtoull(line + 7, NULL, 10);
        } else if (strncmp(line, "prevhash=", 9) == 0) {
            snprintf(b->cand.prevhash, sizeof(b->cand.prevhash), "%s", line + 9);
        } else if (strncmp(line, "ntime=", 6) == 0) {
            b->cand.ntime = (uint32_t)strtoul(line + 6, NULL, 10);
        } else if (strncmp(line, "template=", 9) == 0) {
            snprintf(b->cand.template_id, sizeof(b->cand.template_id), "%s",
                     line + 9);
        } else if (strncmp(line, "found=", 6) == 0) {
            b->cand.found_at = (int64_t)strtoll(line + 6, NULL, 10);
        } else if (strncmp(line, "attempts=", 9) == 0) {
            b->attempts = atoi(line + 9);
        } else if (strncmp(line, "next=", 5) == 0) {
            b->next_try = (time_t)strtoll(line + 5, NULL, 10);
        } else if (strncmp(line, "submit_started=", 15) == 0) {
            b->submit_started = (time_t)strtoll(line + 15, NULL, 10);
        } else if (strncmp(line, "submit_finished=", 16) == 0) {
            b->submit_finished = (time_t)strtoll(line + 16, NULL, 10);
        } else if (strncmp(line, "submit_result_valid=", 20) == 0) {
            b->submit_result_valid = atoi(line + 20);
        } else if (strncmp(line, "submit_result=", 14) == 0) {
            snprintf(b->submit_result, sizeof(b->submit_result), "%s", line + 14);
        } else if (strncmp(line, "submit_error=", 13) == 0) {
            snprintf(b->submit_error, sizeof(b->submit_error), "%s", line + 13);
        } else if (strncmp(line, "node=", 5) == 0) {
            snprintf(b->submitted_node, sizeof(b->submitted_node), "%s", line + 5);
        } else if (strncmp(line, "error=", 6) == 0) {
            snprintf(b->last_error, sizeof(b->last_error), "%s", line + 6);
        } else if (strncmp(line, "hex=", 4) == 0) {
            b->cand.block_hex = strdup(line + 4);
            ok = b->cand.block_hex != NULL;
        }
    }
    free(data);
    if (!header || !ok || b->cand.hash[0] == '\0') {
        free(b->cand.block_hex);
        b->cand.block_hex = NULL;
        return -1;
    }
    return 0;
}

static void list_insert(struct sp_blocksubmit *bs, struct sp_pending_block *b)
{
    struct sp_pending_block **pp = &bs->head;

    while (*pp != NULL && (*pp)->next_try <= b->next_try) {
        pp = &(*pp)->next;
    }
    b->next = *pp;
    *pp = b;
    bs->count++;
}

static struct sp_pending_block *list_take_due(struct sp_blocksubmit *bs,
                                              time_t now, time_t *nearest)
{
    struct sp_pending_block **pp = &bs->head;

    *nearest = now + 1;
    while (*pp != NULL) {
        if ((*pp)->next_try <= now) {
            struct sp_pending_block *b = *pp;

            *pp = b->next;
            b->next = NULL;
            bs->count--;
            return b;
        }
        if ((*pp)->next_try < *nearest) {
            *nearest = (*pp)->next_try;
        }
        pp = &(*pp)->next;
    }
    return NULL;
}

static int retry_delay(int attempts)
{
    int delay = SP_BS_RETRY_MIN;
    for (int i = 1; i < attempts && delay < SP_BS_RETRY_MAX; i++) {
        delay *= 2;
    }
    return delay > SP_BS_RETRY_MAX ? SP_BS_RETRY_MAX : delay;
}

/* Keep the blocks_<pool> row in sync with the submission outcome, including
 * the forensic context (template, ntime, submit window and raw node answer). */
static void update_block_row(struct sp_blocksubmit *bs,
                             const struct sp_pending_block *b, const char *status)
{
    struct sp_pool *pool = bs->pool;
    struct sp_db_block_forensics fx;

    if (pool->db == NULL) {
        return;
    }
    if (sp_db_update_block_status(pool->db, pool->coin->pool_id, b->cand.hash,
                                  status) == 0) {
        (void)sp_db_record_block(pool->db, pool->coin->pool_id, pool->coin->symbol,
                                 b->cand.height, b->cand.network_difficulty,
                                 b->worker, status, 0.0, b->cand.hash);
    }
    memset(&fx, 0, sizeof(fx));
    fx.prevhash = b->cand.prevhash;
    fx.ntime = b->cand.ntime;
    fx.template_id = b->cand.template_id;
    fx.found_at = b->cand.found_at;
    fx.submit_started = b->submit_started;
    fx.submit_finished = b->submit_finished;
    fx.submit_result = b->submit_result_valid ? b->submit_result : NULL;
    fx.submit_error = b->submit_error;
    fx.submit_attempts = b->attempts;
    fx.submitted_node = b->submitted_node;
    (void)sp_db_update_block_forensics(pool->db, pool->coin->pool_id,
                                       b->cand.hash, &fx);
}

static void process_one(struct sp_blocksubmit *bs, struct sp_pending_block *b)
{
    struct sp_pool *pool = bs->pool;
    struct sp_rpc_client rpc;
    char err[256];
    char node_result[256];
    int rc;
    int retry = 0;
    int active;

    memset(err, 0, sizeof(err));
    memset(node_result, 0, sizeof(node_result));
    sp_pool_rpc_copy(pool, &rpc);
    pthread_mutex_lock(&pool->rpc_lock);
    active = pool->active_node;
    pthread_mutex_unlock(&pool->rpc_lock);
    if (active >= 0 && (size_t)active < pool->coin->node_count) {
        snprintf(b->submitted_node, sizeof(b->submitted_node), "%s",
                 pool->coin->nodes[active].id);
    }
    b->attempts++;
    b->submit_started = time(NULL);
    rc = sp_submit_block_hex(&rpc, b->cand.block_hex, node_result,
                             sizeof(node_result), err, sizeof(err));
    b->submit_finished = time(NULL);
    b->submit_result_valid = node_result[0] != '\0' || rc != SP_SUBMIT_ERROR;
    snprintf(b->submit_result, sizeof(b->submit_result), "%s", node_result);
    if (rc == SP_SUBMIT_ERROR) {
        snprintf(b->submit_error, sizeof(b->submit_error), "%s", err);
    } else {
        b->submit_error[0] = '\0';
    }
    if (rc == SP_SUBMIT_OK) {
        pthread_mutex_lock(&bs->lock);
        bs->metrics.submitted++;
        pthread_mutex_unlock(&bs->lock);
        update_block_row(bs, b, "submitted");
        sp_pool_block_mark(pool, b->cand.hash, 1);
        SP_LOGI(pool->log, "block submitted coin=%s height=%llu hash=%s worker=%s",
                pool->coin->symbol, (unsigned long long)b->cand.height, b->cand.hash,
                b->worker);
        spool_remove(bs, &b->cand);
    } else if (rc == SP_SUBMIT_DUPLICATE) {
        pthread_mutex_lock(&bs->lock);
        bs->metrics.duplicates++;
        pthread_mutex_unlock(&bs->lock);
        update_block_row(bs, b, "submitted");
        sp_pool_block_mark(pool, b->cand.hash, 1);
        SP_LOGI(pool->log, "block already known coin=%s height=%llu hash=%s",
                pool->coin->symbol, (unsigned long long)b->cand.height, b->cand.hash);
        spool_remove(bs, &b->cand);
    } else if (rc == SP_SUBMIT_INCONCLUSIVE) {
        pthread_mutex_lock(&bs->lock);
        bs->metrics.inconclusive++;
        pthread_mutex_unlock(&bs->lock);
        update_block_row(bs, b, "orphaned");
        SP_LOGW(pool->log, "block orphaned coin=%s height=%llu hash=%s: %s",
                pool->coin->symbol, (unsigned long long)b->cand.height, b->cand.hash,
                err);
        spool_remove(bs, &b->cand);
    } else if (strstr(err, "submitblock rejected") != NULL) {
        pthread_mutex_lock(&bs->lock);
        bs->metrics.rejected++;
        pthread_mutex_unlock(&bs->lock);
        update_block_row(bs, b, "rejected");
        SP_LOGE(pool->log, "block rejected coin=%s height=%llu hash=%s: %s",
                pool->coin->symbol, (unsigned long long)b->cand.height, b->cand.hash,
                err);
        spool_remove(bs, &b->cand);
    } else {
        retry = 1;
        snprintf(b->last_error, sizeof(b->last_error), "%s", err);
        b->next_try = time(NULL) + retry_delay(b->attempts);
        pthread_mutex_lock(&bs->lock);
        bs->metrics.retries++;
        pthread_mutex_unlock(&bs->lock);
        SP_LOGW(pool->log,
                "block submit failed (retry in %ds) coin=%s height=%llu hash=%s: %s",
                retry_delay(b->attempts), pool->coin->symbol,
                (unsigned long long)b->cand.height, b->cand.hash, err);
        (void)sp_pool_node_failed(pool, -1, err);
    }

    if (retry) {
        pthread_mutex_lock(&bs->lock);
        (void)spool_write(bs, b);
        list_insert(bs, b);
        pthread_cond_signal(&bs->cond);
        pthread_mutex_unlock(&bs->lock);
    } else {
        sp_block_candidate_free(&b->cand);
        free(b);
    }
}

static void *blocksubmit_thread(void *arg)
{
    struct sp_blocksubmit *bs = arg;

    for (;;) {
        struct sp_pending_block *b;
        time_t now;
        time_t nearest;

        pthread_mutex_lock(&bs->lock);
        for (;;) {
            struct timespec ts;

            if (bs->stop) {
                pthread_mutex_unlock(&bs->lock);
                return NULL;
            }
            now = time(NULL);
            b = list_take_due(bs, now, &nearest);
            if (b != NULL) {
                break;
            }
            clock_gettime(CLOCK_REALTIME, &ts);
            if (nearest > now) {
                ts.tv_sec += nearest - now;
            } else {
                ts.tv_nsec += 100 * 1000000L;
            }
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&bs->cond, &bs->lock, &ts);
        }
        pthread_mutex_unlock(&bs->lock);
        process_one(bs, b);
    }
}

int sp_blocksubmit_start(struct sp_blocksubmit **out, struct sp_pool *pool,
                         const char *spool_dir, char *err, size_t errcap)
{
    struct sp_blocksubmit *bs;

    if (out == NULL || pool == NULL) {
        return -1;
    }
    *out = NULL;
    bs = calloc(1, sizeof(*bs));
    if (bs == NULL) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    bs->pool = pool;
    if (spool_dir != NULL && spool_dir[0] != '\0') {
        snprintf(bs->spool_dir, sizeof(bs->spool_dir), "%s", spool_dir);
        if (mkdir_p(bs->spool_dir) != 0) {
            SP_LOGW(pool->log, "block spool dir %s unusable (%s); memory-only retry",
                    bs->spool_dir, strerror(errno));
            bs->spool_dir[0] = '\0';
        }
    }
    if (pthread_mutex_init(&bs->lock, NULL) != 0) {
        free(bs);
        snprintf(err, errcap, "mutex init failed");
        return -1;
    }
    if (pthread_cond_init(&bs->cond, NULL) != 0) {
        pthread_mutex_destroy(&bs->lock);
        free(bs);
        snprintf(err, errcap, "cond init failed");
        return -1;
    }

    /* Replay blocks spooled by a previous process before it died. */
    if (bs->spool_dir[0] != '\0') {
        DIR *d = opendir(bs->spool_dir);

        if (d != NULL) {
            struct dirent *de;
            size_t len = strlen(SP_BS_SPOOL_EXT);

            while ((de = readdir(d)) != NULL) {
                char path[SP_MAX_PATH + 160];
                struct sp_pending_block *b;
                size_t nl = strlen(de->d_name);

                if (nl <= len ||
                    strcmp(de->d_name + nl - len, SP_BS_SPOOL_EXT) != 0) {
                    continue;
                }
                if (snprintf(path, sizeof(path), "%s/%s", bs->spool_dir,
                             de->d_name) >= (int)sizeof(path)) {
                    continue;
                }
                b = calloc(1, sizeof(*b));
                if (b == NULL) {
                    continue;
                }
                if (spool_read(path, b) != 0) {
                    SP_LOGW(pool->log, "ignoring corrupt block spool file %s", path);
                    free(b);
                    continue;
                }
                if (bs->count >= SP_BS_MAX_PENDING) {
                    free(b->cand.block_hex);
                    free(b);
                    continue;
                }
                list_insert(bs, b);
                bs->metrics.spooled++;
                SP_LOGW(pool->log,
                        "recovered pending block from spool coin=%s height=%llu hash=%s",
                        pool->coin->symbol, (unsigned long long)b->cand.height,
                        b->cand.hash);
            }
            closedir(d);
        }
    }

    if (pthread_create(&bs->thread, NULL, blocksubmit_thread, bs) != 0) {
        pthread_cond_destroy(&bs->cond);
        pthread_mutex_destroy(&bs->lock);
        free(bs);
        snprintf(err, errcap, "cannot start block submit thread");
        return -1;
    }
    bs->started = 1;
    *out = bs;
    return 0;
}

void sp_blocksubmit_enqueue(struct sp_blocksubmit *bs,
                            struct sp_block_candidate *cand, const char *worker)
{
    struct sp_pending_block *b;

    if (bs == NULL || cand == NULL || cand->block_hex == NULL) {
        if (cand != NULL) {
            sp_block_candidate_free(cand);
        }
        return;
    }
    b = calloc(1, sizeof(*b));
    if (b == NULL) {
        SP_LOGE(bs->pool->log, "cannot queue found block: out of memory");
        sp_block_candidate_free(cand);
        return;
    }
    b->cand = *cand;
    cand->block_hex = NULL;
    snprintf(b->worker, sizeof(b->worker), "%s", worker != NULL ? worker : "");
    b->next_try = time(NULL);

    pthread_mutex_lock(&bs->lock);
    bs->metrics.enqueued++;
    if (bs->count >= SP_BS_MAX_PENDING) {
        pthread_mutex_unlock(&bs->lock);
        SP_LOGE(bs->pool->log,
                "block queue full: keeping spool copy only for height=%llu hash=%s",
                (unsigned long long)b->cand.height, b->cand.hash);
        (void)spool_write(bs, b);
        sp_block_candidate_free(&b->cand);
        free(b);
        return;
    }
    (void)spool_write(bs, b);
    list_insert(bs, b);
    pthread_cond_signal(&bs->cond);
    pthread_mutex_unlock(&bs->lock);
}

void sp_blocksubmit_stop(struct sp_blocksubmit *bs)
{
    struct sp_pending_block *b;

    if (bs == NULL) {
        return;
    }
    pthread_mutex_lock(&bs->lock);
    bs->stop = 1;
    pthread_cond_broadcast(&bs->cond);
    pthread_mutex_unlock(&bs->lock);
    if (bs->started) {
        pthread_join(bs->thread, NULL);
    }
    b = bs->head;
    while (b != NULL) {
        struct sp_pending_block *next = b->next;

        if (bs->spool_dir[0] == '\0') {
            SP_LOGW(bs->pool->log,
                    "dropping unsent block at shutdown (no spool) height=%llu hash=%s",
                    (unsigned long long)b->cand.height, b->cand.hash);
        }
        sp_block_candidate_free(&b->cand);
        free(b);
        b = next;
    }
    pthread_cond_destroy(&bs->cond);
    pthread_mutex_destroy(&bs->lock);
    free(bs);
}

void sp_blocksubmit_metrics_get(struct sp_blocksubmit *bs,
                                struct sp_blocksubmit_metrics *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (bs == NULL) {
        return;
    }
    pthread_mutex_lock(&bs->lock);
    *out = bs->metrics;
    out->pending = bs->count;
    pthread_mutex_unlock(&bs->lock);
}
