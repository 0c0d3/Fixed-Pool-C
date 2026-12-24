#include "db.h"

#include <ctype.h>
#include <libpq-fe.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dbq.h"

#define SP_DB_MAX_CONN SP_MAX_DB_CONNECTIONS

/* Async write path sizing used when the config leaves a knob at 0. */
#define SP_DB_QUEUE_DEFAULT 1024
#define SP_DB_BATCH_DEFAULT 128
#define SP_DB_BATCH_MS_DEFAULT 20
/* Bounded drain at shutdown: after this, queued writes are abandoned and
 * counted instead of delaying the process exit forever on a dead database. */
#define SP_DB_DRAIN_TIMEOUT_MS 5000
#define SP_DB_MAX_PARAMS_PER_OP 11

struct sp_db_slot {
    PGconn *conn;
    int busy;
};

struct share_nums {
    char height[24];
    char diff[32];
    char adiff[32];
    char ndiff[32];
};

struct db_wctx {
    struct sp_dbq_op *batch;
    struct sp_dbq_op *group;
    unsigned char *done;
    const char **params;
    struct share_nums *nums;
    char *sql;
    size_t sql_cap;
    size_t batch_max;
};

struct sp_db {
    struct sp_db_slot slots[SP_DB_MAX_CONN];
    int count;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    size_t next;
    struct sp_logger *log;
    int coin_column; /* -1 unknown, 0 no, 1 yes */
    int block_coin_column;
    int block_forensics; /* -1 unknown, 0 columns missing, 1 present */
    long long block_forensics_probe; /* last time a 0 was observed (re-probe after 5 min) */

    /* Async write path. queue == NULL means every write is synchronous. */
    struct sp_dbq *queue;
    pthread_t writer;
    int writer_started;
    struct db_wctx wctx;
    /* pending = operations queued or being written; flush waits for 0. */
    pthread_mutex_t flush_lock;
    pthread_cond_t flush_cond;
    uint64_t pending;
    uint64_t progress; /* statements completed, observed by sp_db_flush */
    int stmt_timeout_ms;
    int abandon; /* set when the shutdown drain deadline expires */

    uint64_t m_enqueued;
    uint64_t m_written;
    uint64_t m_dropped;
    uint64_t m_failed;
    uint64_t m_batches;
    uint64_t m_shares_written;
    uint64_t m_max_batch;
    uint64_t m_last_batch;
    double m_last_batch_ms;
    double m_drain_ms;
    uint64_t last_drop_warn_ms;
};

static int valid_identifier(const char *s)
{
    if (s == NULL || *s == '\0' || strlen(s) > 63) {
        return 0;
    }
    if (!isalpha((unsigned char)s[0]) && s[0] != '_') {
        return 0;
    }
    for (const char *p = s; *p != '\0'; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_') {
            return 0;
        }
    }
    return 1;
}

static PGconn *connect_one(const struct sp_db_config *cfg, struct sp_logger *log)
{
    char port[8];
    char options[80];
    const char *keywords[12];
    const char *values[12];
    int n = 0;
    PGconn *conn;

    snprintf(port, sizeof(port), "%u", (unsigned)cfg->port);
    snprintf(options, sizeof(options), "-c statement_timeout=%d",
             cfg->statement_timeout_ms > 0 ? cfg->statement_timeout_ms : 5000);
    keywords[n] = "host";
    values[n++] = cfg->host; /* a path (/var/run/postgresql) enables the Unix socket */
    keywords[n] = "port";
    values[n++] = port;
    keywords[n] = "user";
    values[n++] = cfg->user;
    keywords[n] = "password";
    values[n++] = cfg->password;
    keywords[n] = "dbname";
    values[n++] = cfg->database;
    keywords[n] = "connect_timeout";
    values[n++] = "5";
    keywords[n] = "application_name";
    values[n++] = "spiral-pool-c";
    keywords[n] = "sslmode";
    values[n++] = cfg->sslmode[0] != '\0' ? cfg->sslmode : "require";
    if (cfg->sslrootcert[0] != '\0') {
        keywords[n] = "sslrootcert";
        values[n++] = cfg->sslrootcert;
    }
    keywords[n] = "options";
    values[n++] = options;
    keywords[n] = NULL;
    values[n] = NULL;
    conn = PQconnectdbParams(keywords, values, 0);
    if (conn == NULL) {
        SP_LOGE(log, "database: out of memory connecting");
        return NULL;
    }
    if (PQstatus(conn) != CONNECTION_OK) {
        SP_LOGW(log, "database: connection failed: %s",
                PQerrorMessage(conn) != NULL ? PQerrorMessage(conn) : "?");
        PQfinish(conn);
        return NULL;
    }
    return conn;
}

static void db_release(struct sp_db *db, PGconn *conn);

static PGconn *db_acquire(struct sp_db *db)
{
    PGconn *conn = NULL;
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 10;
    pthread_mutex_lock(&db->lock);
    for (;;) {
        for (int k = 0; k < db->count; k++) {
            size_t idx = (db->next + (size_t)k) % (size_t)db->count;
            if (!db->slots[idx].busy) {
                db->slots[idx].busy = 1;
                db->next = (idx + 1) % (size_t)db->count;
                conn = db->slots[idx].conn;
                break;
            }
        }
        if (conn != NULL) {
            break;
        }
        if (pthread_cond_timedwait(&db->cond, &db->lock, &ts) != 0) {
            break;
        }
    }
    pthread_mutex_unlock(&db->lock);
    if (conn == NULL) {
        SP_LOGW(db->log, "database: timed out waiting for a free connection");
        return NULL;
    }
    /* PQreset performs network I/O: never under db->lock. */
    if (PQstatus(conn) != CONNECTION_OK) {
        PQreset(conn);
    }
    if (PQstatus(conn) != CONNECTION_OK) {
        SP_LOGW(db->log, "database: connection lost: %s", PQerrorMessage(conn));
        db_release(db, conn);
        return NULL;
    }
    return conn;
}

static void db_release(struct sp_db *db, PGconn *conn)
{
    pthread_mutex_lock(&db->lock);
    for (int k = 0; k < db->count; k++) {
        if (db->slots[k].conn == conn) {
            db->slots[k].busy = 0;
        }
    }
    pthread_cond_signal(&db->cond);
    pthread_mutex_unlock(&db->lock);
}

static int result_ok(struct sp_db *db, PGresult *res, const char *what)
{
    ExecStatusType st;

    if (res == NULL) {
        SP_LOGW(db->log, "database %s failed: no result (connection lost?)", what);
        return -1;
    }
    st = PQresultStatus(res);

    if (st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK) {
        PQclear(res);
        return 0;
    }
    SP_LOGW(db->log, "database %s failed: %s", what, PQresultErrorMessage(res));
    PQclear(res);
    return -1;
}

static int undefined_column(PGresult *res)
{
    const char *sqlstate = PQresultErrorField(res, PG_DIAG_SQLSTATE);

    return sqlstate != NULL && strcmp(sqlstate, "42703") == 0;
}

/* ------------------------------------------------------------------ */
/* Synchronous implementations                                         */
/* ------------------------------------------------------------------ */

static int record_share_sync(struct sp_db *db, const char *pool_id,
                             const char *coin, uint64_t height,
                             double difficulty, double actual_difficulty,
                             double network_difficulty, const char *miner,
                             const char *worker, const char *useragent,
                             const char *ip, const char *source)
{
    PGconn *conn;
    PGresult *res;
    char table[80];
    char sql[512];
    char hbuf[32];
    char diff[32];
    char adiff[32];
    char ndiff[32];
    const char *vals[11];
    int n = 0;
    int rc;

    if (!valid_identifier(pool_id)) {
        return -1;
    }
    snprintf(table, sizeof(table), "shares_%s", pool_id);
    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    snprintf(hbuf, sizeof(hbuf), "%llu", (unsigned long long)height);
    snprintf(diff, sizeof(diff), "%.12g", difficulty);
    snprintf(adiff, sizeof(adiff), "%.12g", actual_difficulty);
    snprintf(ndiff, sizeof(ndiff), "%.12g", network_difficulty);
    vals[n++] = pool_id;
    vals[n++] = hbuf;
    vals[n++] = diff;
    vals[n++] = adiff;
    vals[n++] = ndiff;
    vals[n++] = miner != NULL ? miner : "";
    vals[n++] = worker != NULL ? worker : "";
    vals[n++] = useragent != NULL ? useragent : "";
    vals[n++] = ip != NULL ? ip : "";
    vals[n++] = source != NULL ? source : "stratum";

    if (__atomic_load_n(&db->coin_column, __ATOMIC_RELAXED) != 0) {
        snprintf(sql, sizeof(sql),
                 "INSERT INTO %s (poolid, blockheight, difficulty, "
                 "actual_difficulty, networkdifficulty, miner, worker, "
                 "useragent, ipaddress, source, coin) VALUES "
                 "($1,$2,$3::double precision,$4::double precision,"
                 "$5::double precision,$6,$7,$8,$9,$10,$11)",
                 table);
        vals[n++] = coin != NULL ? coin : "";
        res = PQexecParams(conn, sql, n, NULL, vals, NULL, NULL, 0);
        if (res != NULL && PQresultStatus(res) != PGRES_COMMAND_OK &&
            undefined_column(res)) {
            PQclear(res);
            __atomic_store_n(&db->coin_column, 0, __ATOMIC_RELAXED);
            n--;
        } else {
            if (PQresultStatus(res) == PGRES_COMMAND_OK) {
                __atomic_store_n(&db->coin_column, 1, __ATOMIC_RELAXED);
            }
            rc = result_ok(db, res, "record_share");
            db_release(db, conn);
            return rc;
        }
    }
    snprintf(sql, sizeof(sql),
             "INSERT INTO %s (poolid, blockheight, difficulty, "
             "actual_difficulty, networkdifficulty, miner, worker, useragent, "
             "ipaddress, source) VALUES "
             "($1,$2,$3::double precision,$4::double precision,"
             "$5::double precision,$6,$7,$8,$9,$10)",
             table);
    res = PQexecParams(conn, sql, n, NULL, vals, NULL, NULL, 0);
    rc = result_ok(db, res, "record_share");
    db_release(db, conn);
    return rc;
}

static int record_block_sync(struct sp_db *db, const char *pool_id,
                             const char *coin, uint64_t height,
                             double network_difficulty, const char *miner,
                             const char *status, double reward, const char *hash)
{
    PGconn *conn;
    PGresult *res;
    char table[80];
    char sql[512];
    char hbuf[32];
    char ndiff[32];
    char rewardbuf[32];
    const char *vals[10];
    int n = 0;

    if (!valid_identifier(pool_id)) {
        return -1;
    }
    snprintf(table, sizeof(table), "blocks_%s", pool_id);
    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    snprintf(hbuf, sizeof(hbuf), "%llu", (unsigned long long)height);
    snprintf(ndiff, sizeof(ndiff), "%.12g", network_difficulty);
    snprintf(rewardbuf, sizeof(rewardbuf), "%.12g", reward);
    vals[n++] = pool_id;
    vals[n++] = hbuf;
    vals[n++] = ndiff;
    vals[n++] = status;
    vals[n++] = miner;
    vals[n++] = rewardbuf;
    vals[n++] = "stratum";
    vals[n++] = hash;

    if (__atomic_load_n(&db->block_coin_column, __ATOMIC_RELAXED) != 0) {
        snprintf(sql, sizeof(sql),
                 "INSERT INTO %s (poolid, blockheight, networkdifficulty, status, "
                 "miner, reward, source, hash, coin) VALUES "
                 "($1,$2,$3::double precision,$4,$5,$6::numeric,$7,$8,$9)",
                 table);
        vals[n++] = coin;
        res = PQexecParams(conn, sql, n, NULL, vals, NULL, NULL, 0);
        if (res != NULL && PQresultStatus(res) != PGRES_COMMAND_OK &&
            undefined_column(res)) {
            PQclear(res);
            __atomic_store_n(&db->block_coin_column, 0, __ATOMIC_RELAXED);
            n--;
        } else {
            int rc = result_ok(db, res, "record_block");
            if (rc == 0) {
                __atomic_store_n(&db->block_coin_column, 1, __ATOMIC_RELAXED);
            }
            db_release(db, conn);
            return rc;
        }
    }
    snprintf(sql, sizeof(sql),
             "INSERT INTO %s (poolid, blockheight, networkdifficulty, status, miner, "
             "reward, source, hash) VALUES "
             "($1,$2,$3::double precision,$4,$5,$6::numeric,$7,$8)",
             table);
    res = PQexecParams(conn, sql, n, NULL, vals, NULL, NULL, 0);
    {
        int rc = result_ok(db, res, "record_block");
        /* This statement has no coin column: cache that fact so the next
         * block row does not retry the doomed variant first. */
        if (rc == 0) {
            __atomic_store_n(&db->block_coin_column, 0, __ATOMIC_RELAXED);
        }
        db_release(db, conn);
        return rc;
    }
}

static int upsert_miner_sync(struct sp_db *db, const char *pool_id,
                             const char *address)
{
    PGconn *conn;
    PGresult *res;
    const char *vals[2];

    if (!valid_identifier(pool_id) || address == NULL) {
        return -1;
    }
    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    vals[0] = pool_id;
    vals[1] = address;
    res = PQexecParams(conn,
                       "INSERT INTO miners (poolid, address, lastactivity) "
                       "VALUES ($1,$2,NOW()) ON CONFLICT (poolid, address) "
                       "DO UPDATE SET lastactivity = NOW()",
                       2, NULL, vals, NULL, NULL, 0);
    {
        int rc = result_ok(db, res, "upsert_miner");
        db_release(db, conn);
        return rc;
    }
}

static int record_poolstats_sync(struct sp_db *db, const char *pool_id,
                                 int connected_miners, int connected_peers,
                                 double pool_hashrate,
                                 double shares_per_second,
                                 double network_difficulty, uint64_t block_height)
{
    PGconn *conn;
    PGresult *res;
    const char *vals[7];
    char a[32];
    char b[32];
    char c[32];
    char d[32];
    char h[32];

    if (!valid_identifier(pool_id)) {
        return -1;
    }
    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    snprintf(a, sizeof(a), "%d", connected_miners);
    snprintf(b, sizeof(b), "%.12g", pool_hashrate);
    snprintf(c, sizeof(c), "%.12g", shares_per_second);
    snprintf(d, sizeof(d), "%.12g", network_difficulty);
    snprintf(h, sizeof(h), "%llu", (unsigned long long)block_height);
    vals[0] = pool_id;
    vals[1] = a;
    vals[2] = b;
    vals[3] = c;
    vals[4] = d;
    vals[5] = h;
    {
        char peers[32];
        snprintf(peers, sizeof(peers), "%d", connected_peers);
        vals[6] = peers;
        res = PQexecParams(conn,
                           "INSERT INTO poolstats (poolid, connectedminers, "
                           "poolhashrate, sharespersecond, networkdifficulty, "
                           "blockheight, connectedpeers) VALUES "
                           "($1,$2::int,$3::double precision,$4::double precision,"
                           "$5::double precision,$6::bigint,$7::int)",
                           7, NULL, vals, NULL, NULL, 0);
    }
    {
        int rc = result_ok(db, res, "record_poolstats");
        db_release(db, conn);
        return rc;
    }
}

/* ------------------------------------------------------------------ */
/* Asynchronous batched writer                                         */
/* ------------------------------------------------------------------ */

static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void deadline_after(struct timespec *ts, int ms)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src != NULL ? src : "");
}

/* Copy a string that may come from a miner/node and make it valid UTF-8:
 * PostgreSQL rejects invalid byte sequences in a UTF8 database (which would
 * fail the whole batched INSERT, losing every share in the batch) and the
 * JSON API must not emit them either. */
static const char *clean_str(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src != NULL ? src : "");
    sp_utf8_sanitize(dst);
    return dst;
}

static void wctx_free(struct db_wctx *w)
{
    free(w->batch);
    free(w->group);
    free(w->done);
    free(w->params);
    free(w->nums);
    free(w->sql);
    w->batch = NULL;
    w->group = NULL;
    w->done = NULL;
    w->params = NULL;
    w->nums = NULL;
    w->sql = NULL;
    w->sql_cap = 0;
}

static int wctx_alloc(struct db_wctx *w, size_t batch_max)
{
    memset(w, 0, sizeof(*w));
    w->batch_max = batch_max;
    w->batch = calloc(batch_max, sizeof(*w->batch));
    w->group = calloc(batch_max, sizeof(*w->group));
    w->done = calloc(batch_max, sizeof(*w->done));
    w->params = calloc(batch_max * SP_DB_MAX_PARAMS_PER_OP, sizeof(*w->params));
    w->nums = calloc(batch_max, sizeof(*w->nums));
    /* Worst case per share row: 11 placeholders with casts + separators. */
    w->sql_cap = batch_max * 224 + 1024;
    w->sql = malloc(w->sql_cap);
    if (w->batch == NULL || w->group == NULL || w->done == NULL ||
        w->params == NULL || w->nums == NULL || w->sql == NULL) {
        wctx_free(w);
        return -1;
    }
    return 0;
}

static void pending_add(struct sp_db *db)
{
    pthread_mutex_lock(&db->flush_lock);
    db->pending++;
    pthread_mutex_unlock(&db->flush_lock);
}

/* Each completed libpq statement is progress: a batch can legitimately take
 * longer than the watchdog without being stuck (locks, big inserts), and
 * pending only decreases once the whole batch is done. */
static void db_note_progress(struct sp_db *db)
{
    __atomic_add_fetch(&db->progress, 1, __ATOMIC_RELAXED);
}

static void pending_done(struct sp_db *db, size_t n, double batch_ms,
                         uint64_t last_batch)
{
    pthread_mutex_lock(&db->flush_lock);
    db->pending -= n;
    db->m_last_batch_ms = batch_ms;
    db->m_last_batch = last_batch;
    if (db->pending == 0) {
        pthread_cond_broadcast(&db->flush_cond);
    }
    pthread_mutex_unlock(&db->flush_lock);
}

static void db_warn_drop(struct sp_db *db)
{
    uint64_t now = (uint64_t)now_ms();
    uint64_t last = __atomic_load_n(&db->last_drop_warn_ms, __ATOMIC_RELAXED);

    if (now - last < 1000) {
        return;
    }
    if (!__atomic_compare_exchange_n(&db->last_drop_warn_ms, &last, now, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        return;
    }
    SP_LOGW(db->log,
            "database: write queue full, write(s) dropped (dropped=%llu); "
            "raise database.queueSize or lower the share rate",
            (unsigned long long)__atomic_load_n(&db->m_dropped, __ATOMIC_RELAXED));
}

/* The queue is the only backpressure mechanism: producers never block (a
 * full queue drops and is reported). Shares are statistics/history, not
 * balances, so losing one under overload is preferable to stalling every
 * mining session. */
static int db_enqueue(struct sp_db *db, const struct sp_dbq_op *op)
{
    pending_add(db);
    if (sp_dbq_push(db->queue, op) != 0) {
        pthread_mutex_lock(&db->flush_lock);
        db->pending--;
        if (db->pending == 0) {
            pthread_cond_broadcast(&db->flush_cond);
        }
        pthread_mutex_unlock(&db->flush_lock);
        __atomic_add_fetch(&db->m_dropped, 1, __ATOMIC_RELAXED);
        db_warn_drop(db);
        return -1;
    }
    __atomic_add_fetch(&db->m_enqueued, 1, __ATOMIC_RELAXED);
    return 0;
}

static int exec_share_run(struct sp_db *db, PGconn *conn,
                          const struct sp_dbq_op *ops, size_t n,
                          int *undefined_coin)
{
    struct db_wctx *w = &db->wctx;
    int with_coin = __atomic_load_n(&db->coin_column, __ATOMIC_RELAXED) != 0;
    size_t pos;
    size_t np = 0;
    PGresult *res;

    *undefined_coin = 0;
    pos = (size_t)snprintf(w->sql, w->sql_cap,
                          "INSERT INTO shares_%s (poolid, blockheight, difficulty, "
                          "actual_difficulty, networkdifficulty, miner, worker, "
                          "useragent, ipaddress, source%s) VALUES ",
                          ops[0].pool_id, with_coin ? ", coin" : "");
    if (pos >= w->sql_cap) {
        SP_LOGW(db->log, "database: share batch SQL overflow");
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        struct share_nums *num = &w->nums[i];
        size_t base;
        int written;

        snprintf(num->height, sizeof(num->height), "%llu",
                 (unsigned long long)ops[i].height);
        snprintf(num->diff, sizeof(num->diff), "%.12g", ops[i].difficulty);
        snprintf(num->adiff, sizeof(num->adiff), "%.12g", ops[i].actual_difficulty);
        snprintf(num->ndiff, sizeof(num->ndiff), "%.12g", ops[i].network_difficulty);
        w->params[np++] = ops[i].pool_id;
        w->params[np++] = num->height;
        w->params[np++] = num->diff;
        w->params[np++] = num->adiff;
        w->params[np++] = num->ndiff;
        w->params[np++] = ops[i].miner;
        w->params[np++] = ops[i].worker;
        w->params[np++] = ops[i].useragent;
        w->params[np++] = ops[i].ip;
        w->params[np++] = ops[i].source;
        if (with_coin) {
            w->params[np++] = ops[i].coin;
        }
        base = np - (with_coin ? 11u : 10u) + 1;
        written = snprintf(w->sql + pos, w->sql_cap - pos,
                           "%s($%zu,$%zu,$%zu::double precision,"
                           "$%zu::double precision,$%zu::double precision,"
                           "$%zu,$%zu,$%zu,$%zu,$%zu",
                           i == 0 ? "" : ",", base, base + 1, base + 2, base + 3,
                           base + 4, base + 5, base + 6, base + 7, base + 8,
                           base + 9);
        if (written < 0 || (size_t)written >= w->sql_cap - pos) {
            SP_LOGW(db->log, "database: share batch SQL overflow");
            return -1;
        }
        pos += (size_t)written;
        written = with_coin
                      ? snprintf(w->sql + pos, w->sql_cap - pos, ",$%zu)", base + 10)
                      : snprintf(w->sql + pos, w->sql_cap - pos, ")");
        if (written < 0 || (size_t)written >= w->sql_cap - pos) {
            SP_LOGW(db->log, "database: share batch SQL overflow");
            return -1;
        }
        pos += (size_t)written;
    }
    res = PQexecParams(conn, w->sql, (int)np, NULL, w->params, NULL, NULL, 0);
    if (res == NULL) {
        SP_LOGW(db->log, "database record_share failed: no result");
        return -1;
    }
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        if (with_coin && undefined_column(res)) {
            *undefined_coin = 1;
        }
        SP_LOGW(db->log, "database record_share failed: %s",
                PQresultErrorMessage(res));
        PQclear(res);
        return -1;
    }
    if (with_coin) {
        __atomic_store_n(&db->coin_column, 1, __ATOMIC_RELAXED);
    }
    PQclear(res);
    return 0;
}

static int exec_single(struct sp_db *db, PGconn *conn,
                       const struct sp_dbq_op *op)
{
    PGresult *res;
    const char *vals[7];
    char a[32];
    char b[32];
    char c[32];
    char d[32];
    char h[32];

    if (op->kind == SP_DBQ_MINER) {
        vals[0] = op->pool_id;
        vals[1] = op->miner;
        res = PQexecParams(conn,
                           "INSERT INTO miners (poolid, address, lastactivity) "
                           "VALUES ($1,$2,NOW()) ON CONFLICT (poolid, address) "
                           "DO UPDATE SET lastactivity = NOW()",
                           2, NULL, vals, NULL, NULL, 0);
        return result_ok(db, res, "upsert_miner");
    }
    snprintf(a, sizeof(a), "%d", op->connected_miners);
    snprintf(b, sizeof(b), "%.12g", op->pool_hashrate);
    snprintf(c, sizeof(c), "%.12g", op->shares_per_second);
    snprintf(d, sizeof(d), "%.12g", op->network_difficulty);
    snprintf(h, sizeof(h), "%llu", (unsigned long long)op->block_height);
    vals[0] = op->pool_id;
    vals[1] = a;
    vals[2] = b;
    vals[3] = c;
    vals[4] = d;
    vals[5] = h;
    {
        char peers[32];
        snprintf(peers, sizeof(peers), "%d", op->connected_peers);
        vals[6] = peers;
        res = PQexecParams(conn,
                           "INSERT INTO poolstats (poolid, connectedminers, "
                           "poolhashrate, sharespersecond, networkdifficulty, "
                           "blockheight, connectedpeers) VALUES "
                           "($1,$2::int,$3::double precision,$4::double precision,"
                           "$5::double precision,$6::bigint,$7::int)",
                           7, NULL, vals, NULL, NULL, 0);
    }
    return result_ok(db, res, "record_poolstats");
}

/* Persist one batch in a single transaction. Shares are grouped per pool
 * into one multi-row INSERT each (order across pools is irrelevant: they hit
 * different tables); miner/poolstats operations execute in order inside the
 * same transaction. */
static int flush_batch(struct sp_db *db, const struct sp_dbq_op *ops, size_t n)
{
    struct db_wctx *w = &db->wctx;
    PGconn *conn;
    int attempt = 0;
    int rc = -1;

    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    for (;;) {
        PGresult *res;
        int ok;
        int undefined_coin = 0;

        res = PQexec(conn, "BEGIN");
        ok = res != NULL && PQresultStatus(res) == PGRES_COMMAND_OK;
        PQclear(res);
        db_note_progress(db);
        if (ok) {
            memset(w->done, 0, n);
            for (size_t k = 0; k < n && ok; k++) {
                size_t g = 0;

                if (w->done[k] || ops[k].kind != SP_DBQ_SHARE) {
                    continue;
                }
                for (size_t m = k; m < n; m++) {
                    if (!w->done[m] && ops[m].kind == SP_DBQ_SHARE &&
                        strcmp(ops[m].pool_id, ops[k].pool_id) == 0) {
                        w->group[g++] = ops[m];
                        w->done[m] = 1;
                    }
                }
                ok = exec_share_run(db, conn, w->group, g, &undefined_coin) == 0;
                db_note_progress(db);
            }
        }
        for (size_t k = 0; k < n && ok; k++) {
            if (ops[k].kind == SP_DBQ_SHARE) {
                continue;
            }
            ok = exec_single(db, conn, &ops[k]) == 0;
            db_note_progress(db);
        }
        if (ok) {
            res = PQexec(conn, "COMMIT");
            ok = res != NULL && PQresultStatus(res) == PGRES_COMMAND_OK;
            if (!ok) {
                SP_LOGW(db->log, "database: COMMIT failed: %s",
                        res != NULL ? PQresultErrorMessage(res) : "no result");
            }
            PQclear(res);
            db_note_progress(db);
            if (ok) {
                rc = 0;
            }
            /* A failed COMMIT has an unknown outcome: never retry it. */
            break;
        }
        res = PQexec(conn, "ROLLBACK");
        PQclear(res);
        db_note_progress(db);
        if (undefined_coin && attempt == 0 &&
            __atomic_load_n(&db->coin_column, __ATOMIC_RELAXED) != 0) {
            __atomic_store_n(&db->coin_column, 0, __ATOMIC_RELAXED);
            SP_LOGW(db->log,
                    "database: shares table has no coin column; retrying batch without it");
            attempt++;
            continue;
        }
        break;
    }
    db_release(db, conn);
    return rc;
}

static void writer_report(struct sp_db *db, uint64_t *last_total)
{
    uint64_t total = __atomic_load_n(&db->m_enqueued, __ATOMIC_RELAXED) +
                     __atomic_load_n(&db->m_dropped, __ATOMIC_RELAXED) +
                     __atomic_load_n(&db->m_failed, __ATOMIC_RELAXED);

    if (total == *last_total) {
        return;
    }
    *last_total = total;
    SP_LOGI(db->log,
            "database: writer enqueued=%llu written=%llu dropped=%llu failed=%llu "
            "batches=%llu depth=%zu",
            (unsigned long long)__atomic_load_n(&db->m_enqueued, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&db->m_written, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&db->m_dropped, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&db->m_failed, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&db->m_batches, __ATOMIC_RELAXED),
            sp_dbq_depth(db->queue));
}

static void *db_writer_main(void *arg)
{
    struct sp_db *db = arg;
    struct db_wctx *w = &db->wctx;
    time_t last_report = time(NULL);
    uint64_t last_total = 0;

    pthread_setname_np(pthread_self(), "sp-db-writer");
    for (;;) {
        size_t n;

        if (time(NULL) - last_report >= 60) {
            last_report = time(NULL);
            writer_report(db, &last_total);
        }
        if (__atomic_load_n(&db->abandon, __ATOMIC_ACQUIRE)) {
            size_t left = 0;
            size_t got;
            while ((got = sp_dbq_pop_batch(db->queue, w->batch, w->batch_max, 0)) > 0) {
                left += got;
            }
            if (left > 0) {
                __atomic_add_fetch(&db->m_failed, left, __ATOMIC_RELAXED);
                pending_done(db, left, 0.0, 0);
                SP_LOGW(db->log,
                        "database: drain deadline reached, %zu queued write(s) abandoned",
                        left);
            }
            break;
        }
        n = sp_dbq_pop_batch(db->queue, w->batch, w->batch_max, 200);
        if (n == 0) {
            if (sp_dbq_stopped(db->queue)) {
                break;
            }
        } else {
            double t0 = now_ms();
            int rc = flush_batch(db, w->batch, n);
            double dt = now_ms() - t0;
            size_t shares = 0;
            uint64_t prev;

            for (size_t i = 0; i < n; i++) {
                if (w->batch[i].kind == SP_DBQ_SHARE) {
                    shares++;
                }
            }
            if (rc == 0) {
                __atomic_add_fetch(&db->m_written, n, __ATOMIC_RELAXED);
                __atomic_add_fetch(&db->m_batches, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&db->m_shares_written, shares, __ATOMIC_RELAXED);
                SP_LOGD(db->log, "database: batch ops=%zu shares=%zu ms=%.2f", n,
                        shares, dt);
            } else {
                __atomic_add_fetch(&db->m_failed, n, __ATOMIC_RELAXED);
                SP_LOGW(db->log, "database: batch of %zu write(s) lost after a "
                        "database error", n);
            }
            prev = __atomic_load_n(&db->m_max_batch, __ATOMIC_RELAXED);
            while ((uint64_t)n > prev &&
                   !__atomic_compare_exchange_n(&db->m_max_batch, &prev,
                                                (uint64_t)n, 0,
                                                __ATOMIC_RELAXED,
                                                __ATOMIC_RELAXED)) {
            }
            pending_done(db, n, dt, (uint64_t)n);
        }
    }
    return NULL;
}

static int db_async_start(struct sp_db *db, const struct sp_db_config *cfg)
{
    size_t cap = cfg->queue_size > 0 ? (size_t)cfg->queue_size : SP_DB_QUEUE_DEFAULT;
    size_t bmax = cfg->batch_size > 0 ? (size_t)cfg->batch_size : SP_DB_BATCH_DEFAULT;
    int bms = cfg->batch_ms > 0 ? cfg->batch_ms : SP_DB_BATCH_MS_DEFAULT;

    if (cap < 16) {
        cap = 16;
    }
    if (cap > (1u << 20)) {
        cap = 1u << 20;
    }
    if (bmax > 1000) {
        bmax = 1000;
    }
    if (bms > 1000) {
        bms = 1000;
    }
    if (sp_dbq_init(&db->queue, cap, bmax, bms) != 0) {
        db->queue = NULL;
        return -1;
    }
    if (wctx_alloc(&db->wctx, bmax) != 0) {
        sp_dbq_destroy(db->queue);
        db->queue = NULL;
        return -1;
    }
    if (pthread_create(&db->writer, NULL, db_writer_main, db) != 0) {
        wctx_free(&db->wctx);
        sp_dbq_destroy(db->queue);
        db->queue = NULL;
        return -1;
    }
    db->writer_started = 1;
    SP_LOGI(db->log, "database: async writer started queue=%zu batch=%zu ops/%d ms",
            cap, bmax, bms);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

int sp_db_open(struct sp_db **out, const struct sp_db_config *cfg,
               struct sp_logger *log, char *err, size_t errcap)
{
    struct sp_db *db;
    pthread_condattr_t cattr;
    int want;

    if (out == NULL || cfg == NULL) {
        return -1;
    }
    *out = NULL;
    if (!cfg->enabled) {
        return 0;
    }
    db = calloc(1, sizeof(*db));
    if (db == NULL) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    db->log = log;
    db->coin_column = -1;
    db->block_coin_column = -1;
    db->block_forensics = -1;
    db->stmt_timeout_ms =
        cfg->statement_timeout_ms > 0 ? cfg->statement_timeout_ms : 5000;
    if (pthread_mutex_init(&db->lock, NULL) != 0) {
        free(db);
        return -1;
    }
    if (pthread_cond_init(&db->cond, NULL) != 0) {
        pthread_mutex_destroy(&db->lock);
        free(db);
        return -1;
    }
    if (pthread_mutex_init(&db->flush_lock, NULL) != 0) {
        pthread_cond_destroy(&db->cond);
        pthread_mutex_destroy(&db->lock);
        free(db);
        return -1;
    }
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    if (pthread_cond_init(&db->flush_cond, &cattr) != 0) {
        pthread_condattr_destroy(&cattr);
        pthread_mutex_destroy(&db->flush_lock);
        pthread_cond_destroy(&db->cond);
        pthread_mutex_destroy(&db->lock);
        free(db);
        return -1;
    }
    pthread_condattr_destroy(&cattr);
    want = cfg->max_connections;
    if (want > SP_DB_MAX_CONN) {
        want = SP_DB_MAX_CONN;
    }
    if (want < 1) {
        want = 1;
    }
    for (int i = 0; i < want; i++) {
        db->slots[i].conn = connect_one(cfg, log);
        if (db->slots[i].conn == NULL) {
            break;
        }
        db->count++;
    }
    if (db->count == 0) {
        snprintf(err, errcap, "no database connection could be established");
        pthread_cond_destroy(&db->flush_cond);
        pthread_mutex_destroy(&db->flush_lock);
        pthread_cond_destroy(&db->cond);
        pthread_mutex_destroy(&db->lock);
        free(db);
        return -1;
    }
    SP_LOGI(log, "database: %d connection(s) ready", db->count);
    if (cfg->async && db_async_start(db, cfg) != 0) {
        SP_LOGW(log, "database: async writer unavailable, writes stay synchronous");
    }
    *out = db;
    return 1;
}

int sp_db_flush(struct sp_db *db)
{
    double t0;
    double last_progress;
    uint64_t seen;
    uint64_t seen_progress;
    int watchdog_ms;
    int rc = 0;

    if (db == NULL || db->queue == NULL) {
        return 0;
    }
    t0 = now_ms();
    last_progress = t0;
    seen = UINT64_MAX;
    seen_progress = __atomic_load_n(&db->progress, __ATOMIC_RELAXED);
    /* A single statement is bounded by statement_timeout; give it a margin
     * so a slow (but live) statement is not mistaken for a stuck database. */
    watchdog_ms = db->stmt_timeout_ms + 2000;
    if (watchdog_ms < SP_DB_DRAIN_TIMEOUT_MS) {
        watchdog_ms = SP_DB_DRAIN_TIMEOUT_MS;
    }
    pthread_mutex_lock(&db->flush_lock);
    for (;;) {
        struct timespec deadline;
        uint64_t progress;

        if (db->pending == 0) {
            break;
        }
        progress = __atomic_load_n(&db->progress, __ATOMIC_RELAXED);
        if (progress != seen_progress) {
            seen_progress = progress;
            last_progress = now_ms();
        } else if (db->pending < seen) {
            seen = db->pending;
            last_progress = now_ms();
        }
        /* Watchdog, not a total deadline: a large backlog still drains as
         * long as the writer completes statements; only a stuck database
         * aborts. */
        if (now_ms() - last_progress >= (double)watchdog_ms) {
            rc = -1;
            break;
        }
        deadline_after(&deadline, 200);
        (void)pthread_cond_timedwait(&db->flush_cond, &db->flush_lock, &deadline);
    }
    db->m_drain_ms = now_ms() - t0;
    pthread_mutex_unlock(&db->flush_lock);
    return rc;
}

void sp_db_metrics_get(struct sp_db *db, struct sp_db_metrics *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (db == NULL) {
        return;
    }
    out->enqueued = __atomic_load_n(&db->m_enqueued, __ATOMIC_RELAXED);
    out->written = __atomic_load_n(&db->m_written, __ATOMIC_RELAXED);
    out->dropped = __atomic_load_n(&db->m_dropped, __ATOMIC_RELAXED);
    out->failed = __atomic_load_n(&db->m_failed, __ATOMIC_RELAXED);
    out->batches = __atomic_load_n(&db->m_batches, __ATOMIC_RELAXED);
    out->shares_written = __atomic_load_n(&db->m_shares_written, __ATOMIC_RELAXED);
    out->max_batch = __atomic_load_n(&db->m_max_batch, __ATOMIC_RELAXED);
    out->queue_depth = sp_dbq_depth(db->queue);
    out->queue_capacity = sp_dbq_capacity(db->queue);
    pthread_mutex_lock(&db->flush_lock);
    out->pending = db->pending;
    out->last_batch = db->m_last_batch;
    out->last_batch_ms = db->m_last_batch_ms;
    out->last_drain_ms = db->m_drain_ms;
    pthread_mutex_unlock(&db->flush_lock);
}

void sp_db_close(struct sp_db *db)
{
    if (db == NULL) {
        return;
    }
    if (db->writer_started) {
        sp_dbq_stop(db->queue);
        if (sp_db_flush(db) != 0) {
            __atomic_store_n(&db->abandon, 1, __ATOMIC_RELEASE);
            SP_LOGW(db->log,
                    "database: drain deadline reached; abandoning queued writes");
        }
        pthread_join(db->writer, NULL);
        db->writer_started = 0;
        {
            struct sp_db_metrics m;
            sp_db_metrics_get(db, &m);
            SP_LOGI(db->log,
                    "database: writer stopped enqueued=%llu written=%llu "
                    "dropped=%llu failed=%llu batches=%llu max_batch=%llu "
                    "drain_ms=%.2f",
                    (unsigned long long)m.enqueued, (unsigned long long)m.written,
                    (unsigned long long)m.dropped, (unsigned long long)m.failed,
                    (unsigned long long)m.batches,
                    (unsigned long long)m.max_batch, m.last_drain_ms);
        }
        sp_dbq_destroy(db->queue);
        db->queue = NULL;
        wctx_free(&db->wctx);
    }
    for (int i = 0; i < db->count; i++) {
        if (db->slots[i].conn != NULL) {
            PQfinish(db->slots[i].conn);
            db->slots[i].conn = NULL;
        }
    }
    pthread_cond_destroy(&db->flush_cond);
    pthread_mutex_destroy(&db->flush_lock);
    pthread_cond_destroy(&db->cond);
    pthread_mutex_destroy(&db->lock);
    free(db);
}

/* ------------------------------------------------------------------ */
/* Public write entry points                                           */
/* ------------------------------------------------------------------ */

int sp_db_record_share(struct sp_db *db, const char *pool_id, const char *coin,
                       uint64_t height, double difficulty, double actual_difficulty,
                       double network_difficulty, const char *miner,
                       const char *worker, const char *useragent, const char *ip,
                       const char *source, const char *hash)
{
    char sminer[256];
    char sworker[256];
    char sagent[256];

    (void)hash;
    if (db == NULL || !valid_identifier(pool_id)) {
        return -1;
    }
    miner = clean_str(sminer, sizeof(sminer), miner);
    worker = clean_str(sworker, sizeof(sworker), worker);
    useragent = clean_str(sagent, sizeof(sagent), useragent);
    if (db->queue != NULL) {
        struct sp_dbq_op op;

        memset(&op, 0, sizeof(op));
        op.kind = SP_DBQ_SHARE;
        copy_str(op.pool_id, sizeof(op.pool_id), pool_id);
        copy_str(op.coin, sizeof(op.coin), coin);
        copy_str(op.miner, sizeof(op.miner), miner);
        copy_str(op.worker, sizeof(op.worker), worker);
        copy_str(op.useragent, sizeof(op.useragent), useragent);
        copy_str(op.ip, sizeof(op.ip), ip);
        copy_str(op.source, sizeof(op.source), source != NULL ? source : "stratum");
        op.height = height;
        op.difficulty = difficulty;
        op.actual_difficulty = actual_difficulty;
        op.network_difficulty = network_difficulty;
        return db_enqueue(db, &op);
    }
    return record_share_sync(db, pool_id, coin, height, difficulty,
                             actual_difficulty, network_difficulty, miner, worker,
                             useragent, ip, source);
}

/* Blocks are never queued: a found block is critical, it is persisted
 * synchronously (and logged immediately by the caller) even when the async
 * writer is active. */
int sp_db_record_block(struct sp_db *db, const char *pool_id, const char *coin,
                       uint64_t height, double network_difficulty, const char *miner,
                       const char *status, double reward, const char *hash)
{
    char sminer[256];

    if (db == NULL) {
        return -1;
    }
    miner = clean_str(sminer, sizeof(sminer), miner);
    return record_block_sync(db, pool_id, coin, height, network_difficulty, miner,
                             status, reward, hash);
}

int sp_db_upsert_miner(struct sp_db *db, const char *pool_id, const char *address)
{
    char saddress[256];

    if (db == NULL || !valid_identifier(pool_id) || address == NULL) {
        return -1;
    }
    address = clean_str(saddress, sizeof(saddress), address);
    if (db->queue != NULL) {
        struct sp_dbq_op op;

        memset(&op, 0, sizeof(op));
        op.kind = SP_DBQ_MINER;
        copy_str(op.pool_id, sizeof(op.pool_id), pool_id);
        copy_str(op.miner, sizeof(op.miner), address);
        return db_enqueue(db, &op);
    }
    return upsert_miner_sync(db, pool_id, address);
}

int sp_db_record_poolstats(struct sp_db *db, const char *pool_id,
                           int connected_miners, int connected_peers,
                           double pool_hashrate, double shares_per_second,
                           double network_difficulty, uint64_t block_height)
{
    if (db == NULL || !valid_identifier(pool_id)) {
        return -1;
    }
    if (db->queue != NULL) {
        struct sp_dbq_op op;

        memset(&op, 0, sizeof(op));
        op.kind = SP_DBQ_POOLSTATS;
        copy_str(op.pool_id, sizeof(op.pool_id), pool_id);
        op.connected_miners = connected_miners;
        op.connected_peers = connected_peers;
        op.pool_hashrate = pool_hashrate;
        op.shares_per_second = shares_per_second;
        op.network_difficulty = network_difficulty;
        op.block_height = block_height;
        return db_enqueue(db, &op);
    }
    return record_poolstats_sync(db, pool_id, connected_miners, connected_peers,
                                 pool_hashrate, shares_per_second,
                                 network_difficulty, block_height);
}

int sp_db_recent_blocks(struct sp_db *db, const char *pool_id, int limit,
                        struct sp_db_block *out, size_t cap, uint64_t *total_out)
{
    PGconn *conn;
    PGresult *res = NULL;
    char table[80];
    char sql[768];
    char lim[16];
    const char *vals[1];
    int rows;
    int with_fx;

    if (total_out != NULL) {
        *total_out = 0;
    }
    if (db == NULL || out == NULL || !valid_identifier(pool_id) || limit <= 0) {
        return -1;
    }
    if ((size_t)limit > cap) {
        limit = (int)cap;
    }
    snprintf(table, sizeof(table), "blocks_%s", pool_id);
    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    snprintf(lim, sizeof(lim), "%d", limit);
    vals[0] = lim;
    with_fx = __atomic_load_n(&db->block_forensics, __ATOMIC_RELAXED) != 0;
    if (!with_fx) {
        long long last = __atomic_load_n(&db->block_forensics_probe,
                                         __ATOMIC_RELAXED);
        long long now = (long long)time(NULL);

        /* Re-probe every 5 minutes: the migration may be applied while the
         * pool runs (the flag is shared by all pools' tables). */
        if (last == 0 || now - last >= 300) {
            with_fx = 1;
        }
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        /* `created` is TIMESTAMP (no zone) filled by NOW(), which PostgreSQL
         * converts to the session's TimeZone: it is wall-clock time, not UTC.
         * EXTRACT(EPOCH FROM created) therefore returns an epoch shifted by
         * the session offset (the 3 h artifact on the dashboard). Interpret
         * it in the session zone instead. New rows also carry spc_found_at
         * (TIMESTAMPTZ), which is unambiguous and wins when present. */
        if (with_fx) {
            snprintf(sql, sizeof(sql),
                     "SELECT blockheight, COALESCE(hash,''), COALESCE(miner,''), "
                     "COALESCE(status,''), COALESCE(reward,0)::double precision, "
                     "COALESCE(EXTRACT(EPOCH FROM spc_found_at)::bigint, "
                     "EXTRACT(EPOCH FROM (created AT TIME ZONE "
                     "current_setting('TimeZone')))::bigint, 0), COUNT(*) OVER () "
                     "FROM %s ORDER BY id DESC LIMIT $1", table);
        } else {
            snprintf(sql, sizeof(sql),
                     "SELECT blockheight, COALESCE(hash,''), COALESCE(miner,''), "
                     "COALESCE(status,''), COALESCE(reward,0)::double precision, "
                     "COALESCE(EXTRACT(EPOCH FROM (created AT TIME ZONE "
                     "current_setting('TimeZone')))::bigint, 0), COUNT(*) OVER () "
                     "FROM %s ORDER BY id DESC LIMIT $1", table);
        }
        res = PQexecParams(conn, sql, 1, NULL, vals, NULL, NULL, 0);
        if (res != NULL && PQresultStatus(res) == PGRES_TUPLES_OK) {
            if (with_fx) {
                __atomic_store_n(&db->block_forensics, 1, __ATOMIC_RELAXED);
            }
            break;
        }
        if (res != NULL && with_fx && undefined_column(res)) {
            /* Migration not applied yet: fall back to the legacy columns. */
            PQclear(res);
            res = NULL;
            with_fx = 0;
            __atomic_store_n(&db->block_forensics, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&db->block_forensics_probe, (long long)time(NULL),
                             __ATOMIC_RELAXED);
            continue;
        }
        break;
    }
    if (res == NULL || PQresultStatus(res) != PGRES_TUPLES_OK) {
        if (res != NULL) {
            PQclear(res);
        }
        db_release(db, conn);
        return -1;
    }
    rows = PQntuples(res);
    for (int i = 0; i < rows && (size_t)i < cap; i++) {
        out[i].height = (uint64_t)strtoull(PQgetvalue(res, i, 0), NULL, 10);
        snprintf(out[i].hash, sizeof(out[i].hash), "%s", PQgetvalue(res, i, 1));
        snprintf(out[i].miner, sizeof(out[i].miner), "%s", PQgetvalue(res, i, 2));
        snprintf(out[i].status, sizeof(out[i].status), "%s", PQgetvalue(res, i, 3));
        out[i].reward = strtod(PQgetvalue(res, i, 4), NULL);
        out[i].created = (int64_t)strtoll(PQgetvalue(res, i, 5), NULL, 10);
        if (total_out != NULL) {
            *total_out = (uint64_t)strtoull(PQgetvalue(res, i, 6), NULL, 10);
        }
    }
    PQclear(res);
    db_release(db, conn);
    return rows;
}

int sp_db_shares_diff_windows(struct sp_db *db, const char *pool_id,
                              const double *window_s, size_t n,
                              double *sums_out, double *available_out)
{
    PGconn *conn;
    PGresult *res = NULL;
    char table[80];
    char sql[1280];
    size_t pos;
    size_t i;

    if (available_out != NULL) {
        *available_out = 0;
    }
    if (db == NULL || pool_id == NULL || !valid_identifier(pool_id) ||
        window_s == NULL || sums_out == NULL || n == 0 || n > 8) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        /* The window is our own number, formatted in (never user input). */
        if (!(window_s[i] > 0.0) || window_s[i] > 315360000.0) {
            return -1;
        }
    }
    snprintf(table, sizeof(table), "shares_%s", pool_id);
    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    /* `created` is TIMESTAMP filled by NOW(), i.e. wall-clock time in the
     * session zone (see sp_db_recent_blocks): compare in that same zone so
     * the windows line up with how the rows were written. */
    pos = (size_t)snprintf(sql, sizeof(sql),
                           "SELECT COALESCE(EXTRACT(EPOCH FROM "
                           "((now() AT TIME ZONE current_setting('TimeZone'))"
                           " - MIN(created))),0)::double precision");
    for (i = 0; i < n && pos < sizeof(sql); i++) {
        pos += (size_t)snprintf(sql + pos, sizeof(sql) - pos,
                                ", COALESCE(SUM(CASE WHEN created >= "
                                "((now() AT TIME ZONE current_setting('TimeZone'))"
                                " - (interval '1 second' * %.0f)) "
                                "THEN difficulty ELSE 0 END),0)::double precision",
                                window_s[i]);
    }
    pos += (size_t)snprintf(sql + pos, sizeof(sql) - pos, " FROM %s", table);
    if (pos >= sizeof(sql)) {
        db_release(db, conn);
        return -1;
    }
    res = PQexecParams(conn, sql, 0, NULL, NULL, NULL, NULL, 0);
    if (res == NULL || PQresultStatus(res) != PGRES_TUPLES_OK ||
        PQntuples(res) != 1) {
        if (res != NULL) {
            PQclear(res);
        }
        db_release(db, conn);
        return -1;
    }
    if (available_out != NULL) {
        *available_out = strtod(PQgetvalue(res, 0, 0), NULL);
    }
    for (i = 0; i < n; i++) {
        sums_out[i] = strtod(PQgetvalue(res, 0, (int)i + 1), NULL);
    }
    PQclear(res);
    db_release(db, conn);
    return 0;
}

int sp_db_update_block_status(struct sp_db *db, const char *pool_id,
                              const char *hash, const char *status)
{
    PGconn *conn;
    PGresult *res;
    char table[80];
    char sql[256];
    const char *vals[3];
    int rows = -1;

    if (db == NULL || hash == NULL || status == NULL || !valid_identifier(pool_id)) {
        return -1;
    }
    snprintf(table, sizeof(table), "blocks_%s", pool_id);
    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    snprintf(sql, sizeof(sql),
             "UPDATE %s SET status=$1 WHERE poolid=$2 AND hash=$3", table);
    vals[0] = status;
    vals[1] = pool_id;
    vals[2] = hash;
    res = PQexecParams(conn, sql, 3, NULL, vals, NULL, NULL, 0);
    if (res != NULL && PQresultStatus(res) == PGRES_COMMAND_OK) {
        rows = atoi(PQcmdTuples(res));
    } else {
        result_ok(db, res, "update_block_status");
        if (res == NULL) {
            db_release(db, conn);
            return -1;
        }
    }
    PQclear(res);
    db_release(db, conn);
    return rows;
}

int sp_db_update_block_forensics(struct sp_db *db, const char *pool_id,
                                 const char *hash,
                                 const struct sp_db_block_forensics *fx)
{
    PGconn *conn;
    PGresult *res;
    char table[80];
    char sql[1024];
    char ntime[24];
    char found[24];
    char started[24];
    char finished[24];
    char attempts[16];
    const char *vals[12];
    int n = 0;

    if (db == NULL || fx == NULL || hash == NULL || hash[0] == '\0' ||
        !valid_identifier(pool_id)) {
        return -1;
    }
    if (__atomic_load_n(&db->block_forensics, __ATOMIC_RELAXED) == 0) {
        long long last = __atomic_load_n(&db->block_forensics_probe,
                                         __ATOMIC_RELAXED);
        long long now = (long long)time(NULL);

        /* The migration may be applied while the pool runs: re-probe at most
         * every 5 minutes instead of caching "missing" for the process
         * lifetime (the flag is per database, not per pool table). */
        if (last != 0 && now - last < 300) {
            return -1;
        }
        __atomic_store_n(&db->block_forensics, -1, __ATOMIC_RELAXED);
    }
    ntime[0] = found[0] = started[0] = finished[0] = attempts[0] = '\0';
    if (fx->ntime != 0) {
        snprintf(ntime, sizeof(ntime), "%lld", fx->ntime);
    }
    if (fx->found_at != 0) {
        snprintf(found, sizeof(found), "%lld", fx->found_at);
    }
    if (fx->submit_started != 0) {
        snprintf(started, sizeof(started), "%lld", fx->submit_started);
    }
    if (fx->submit_finished != 0) {
        snprintf(finished, sizeof(finished), "%lld", fx->submit_finished);
    }
    if (fx->submit_attempts > 0) {
        snprintf(attempts, sizeof(attempts), "%d", fx->submit_attempts);
    }
    snprintf(table, sizeof(table), "blocks_%s", pool_id);
    conn = db_acquire(db);
    if (conn == NULL) {
        return -1;
    }
    snprintf(sql, sizeof(sql),
             "UPDATE %s SET "
             "spc_prevhash = COALESCE($1, spc_prevhash), "
             "spc_ntime = COALESCE($2::bigint, spc_ntime), "
             "spc_template_id = COALESCE($3, spc_template_id), "
             "spc_found_at = COALESCE(to_timestamp($4::bigint), spc_found_at), "
             "spc_submit_started = COALESCE(to_timestamp($5::bigint), spc_submit_started), "
             "spc_submit_finished = COALESCE(to_timestamp($6::bigint), spc_submit_finished), "
             "spc_submit_result = COALESCE($7, spc_submit_result), "
             "spc_submit_error = COALESCE($8, spc_submit_error), "
             "spc_submit_attempts = COALESCE($9::int, spc_submit_attempts), "
             "spc_submitted_node = COALESCE($10, spc_submitted_node) "
             "WHERE poolid = $11 AND hash = $12",
             table);
    vals[n++] = fx->prevhash;
    vals[n++] = ntime[0] != '\0' ? ntime : NULL;
    vals[n++] = fx->template_id;
    vals[n++] = found[0] != '\0' ? found : NULL;
    vals[n++] = started[0] != '\0' ? started : NULL;
    vals[n++] = finished[0] != '\0' ? finished : NULL;
    vals[n++] = fx->submit_result;
    vals[n++] = fx->submit_error;
    vals[n++] = attempts[0] != '\0' ? attempts : NULL;
    vals[n++] = fx->submitted_node;
    vals[n++] = pool_id;
    vals[n++] = hash;
    res = PQexecParams(conn, sql, n, NULL, vals, NULL, NULL, 0);
    if (res != NULL && PQresultStatus(res) == PGRES_COMMAND_OK) {
        int rows = atoi(PQcmdTuples(res));

        PQclear(res);
        db_release(db, conn);
        __atomic_store_n(&db->block_forensics, 1, __ATOMIC_RELAXED);
        return rows;
    }
    if (res != NULL && undefined_column(res)) {
        long long now = (long long)time(NULL);
        long long prev_probe;
        int prev;

        PQclear(res);
        db_release(db, conn);
        prev_probe = __atomic_exchange_n(&db->block_forensics_probe, now,
                                         __ATOMIC_RELAXED);
        prev = __atomic_exchange_n(&db->block_forensics, 0, __ATOMIC_RELAXED);
        if (prev != 0) {
            if (prev_probe == 0) {
                SP_LOGW(db->log,
                        "database: block forensic columns missing on %s; "
                        "apply deploy/sql/block-forensics.sql to persist them",
                        table);
            } else {
                SP_LOGD(db->log, "database: block forensic columns still missing on %s",
                        table);
            }
        }
        return -1;
    }
    if (res != NULL) {
        SP_LOGW(db->log, "database: block forensics update failed: %s",
                PQresultErrorMessage(res));
        PQclear(res);
    }
    db_release(db, conn);
    return -1;
}
