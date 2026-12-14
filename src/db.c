#include "db.h"

#include <ctype.h>
#include <libpq-fe.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SP_DB_MAX_CONN SP_MAX_DB_CONNECTIONS

struct sp_db_slot {
    PGconn *conn;
    int busy;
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

int sp_db_open(struct sp_db **out, const struct sp_db_config *cfg,
               struct sp_logger *log, char *err, size_t errcap)
{
    struct sp_db *db;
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
    if (pthread_mutex_init(&db->lock, NULL) != 0) {
        free(db);
        return -1;
    }
    if (pthread_cond_init(&db->cond, NULL) != 0) {
        pthread_mutex_destroy(&db->lock);
        free(db);
        return -1;
    }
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
        pthread_cond_destroy(&db->cond);
        pthread_mutex_destroy(&db->lock);
        free(db);
        return -1;
    }
    SP_LOGI(log, "database: %d connection(s) ready", db->count);
    *out = db;
    return 1;
}

void sp_db_close(struct sp_db *db)
{
    if (db == NULL) {
        return;
    }
    for (int i = 0; i < db->count; i++) {
        if (db->slots[i].conn != NULL) {
            PQfinish(db->slots[i].conn);
            db->slots[i].conn = NULL;
        }
    }
    pthread_cond_destroy(&db->cond);
    pthread_mutex_destroy(&db->lock);
    free(db);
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

int sp_db_record_share(struct sp_db *db, const char *pool_id, const char *coin,
                       uint64_t height, double difficulty, double actual_difficulty,
                       double network_difficulty, const char *miner,
                       const char *worker, const char *useragent, const char *ip,
                       const char *source, const char *hash)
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

    (void)hash;
    if (db == NULL || !valid_identifier(pool_id)) {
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

int sp_db_record_block(struct sp_db *db, const char *pool_id, const char *coin,
                       uint64_t height, double network_difficulty, const char *miner,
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

    if (db == NULL || !valid_identifier(pool_id)) {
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
    if (res != NULL && PQresultStatus(res) == PGRES_COMMAND_OK) {
        __atomic_store_n(&db->block_coin_column, 1, __ATOMIC_RELAXED);
    }
    {
        int rc = result_ok(db, res, "record_block");
        db_release(db, conn);
        return rc;
    }
}

int sp_db_upsert_miner(struct sp_db *db, const char *pool_id, const char *address)
{
    PGconn *conn;
    PGresult *res;
    const char *vals[2];

    if (db == NULL || !valid_identifier(pool_id) || address == NULL) {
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

int sp_db_recent_blocks(struct sp_db *db, const char *pool_id, int limit,
                        struct sp_db_block *out, size_t cap, uint64_t *total_out)
{
    PGconn *conn;
    PGresult *res;
    char table[80];
    char sql[512];
    char lim[16];
    const char *vals[1];
    int rows;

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
    snprintf(sql, sizeof(sql),
             "SELECT blockheight, COALESCE(hash,''), COALESCE(miner,''), "
             "COALESCE(status,''), COALESCE(reward,0)::double precision, "
             "COALESCE(EXTRACT(EPOCH FROM created)::bigint,0), COUNT(*) OVER () "
             "FROM %s ORDER BY id DESC LIMIT $1", table);
    snprintf(lim, sizeof(lim), "%d", limit);
    vals[0] = lim;
    res = PQexecParams(conn, sql, 1, NULL, vals, NULL, NULL, 0);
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

int sp_db_record_poolstats(struct sp_db *db, const char *pool_id,
                           int connected_miners, double pool_hashrate,
                           double shares_per_second, double network_difficulty,
                           uint64_t block_height)
{
    PGconn *conn;
    PGresult *res;
    const char *vals[7];
    char a[32];
    char b[32];
    char c[32];
    char d[32];
    char h[32];

    if (db == NULL || !valid_identifier(pool_id)) {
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
    vals[6] = "0";
    res = PQexecParams(conn,
                       "INSERT INTO poolstats (poolid, connectedminers, "
                       "poolhashrate, sharespersecond, networkdifficulty, "
                       "blockheight, connectedpeers) VALUES "
                       "($1,$2::int,$3::double precision,$4::double precision,"
                       "$5::double precision,$6::bigint,$7::int)",
                       7, NULL, vals, NULL, NULL, 0);
    {
        int rc = result_ok(db, res, "record_poolstats");
        db_release(db, conn);
        return rc;
    }
}
