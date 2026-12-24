#include "api.h"

#include "blocksubmit.h"
#include "db.h"
#include "explorer.h"
#include "rpc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <json-c/json.h>
#include <microhttpd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SP_API_VERSION "0.1.0-m1"
/* HTTP handlers can block on node RPC / PostgreSQL; a single polling thread
 * would make one slow request stall every other client (including /health).
 * The handler only touches locked pool getters and per-request objects, so a
 * small worker pool is safe. */
#define SP_API_THREADS 4

struct sp_api {
    struct MHD_Daemon *daemon;
    struct sp_config *cfg;
    struct sp_pool *pools;
    size_t pool_count;
    struct sp_logger *log;
    char dashboard_dir[SP_MAX_PATH];
};

static const char *algorithm_for(const char *symbol)
{
    (void)symbol;
    return "sha256d";
}

/* JSON strings must be valid UTF-8. json-c accepts invalid UTF-8 inside parsed
 * strings and re-emits it verbatim (Go's encoder replaces it), so worker names,
 * user agents and node subversions can otherwise produce invalid JSON. */
static struct json_object *json_new_string(const char *s)
{
    char stack[256];
    char *buf = stack;
    size_t len;
    struct json_object *o;

    if (s == NULL) {
        s = "";
    }
    len = strlen(s);
    if (len >= sizeof(stack)) {
        buf = malloc(len + 1);
        if (buf == NULL) {
            return json_object_new_string("");
        }
    }
    memcpy(buf, s, len + 1);
    sp_utf8_sanitize(buf);
    o = json_object_new_string(buf);
    if (buf != stack) {
        free(buf);
    }
    return o;
}

static void format_hashrate(double h, char *out, size_t cap)
{
    static const char *units[] = {"H/s", "KH/s", "MH/s", "GH/s", "TH/s", "PH/s", "EH/s"};
    size_t u = 0;

    if (h < 0) {
        h = 0;
    }
    while (h >= 1000.0 && u < sizeof(units) / sizeof(units[0]) - 1) {
        h /= 1000.0;
        u++;
    }
    snprintf(out, cap, "%.2f %s", h, units[u]);
}

static double pool_shares_per_second(struct sp_pool *pool, const struct sp_pool_stats *st)
{
    double sps = 0;

    (void)pool;
    sp_pool_stats_hashrate(st, NULL, &sps);
    return sps;
}

static double pool_hashrate_estimate(struct sp_pool *pool,
                                     const struct sp_pool_stats *st)
{
    double hashrate = 0;

    (void)pool;
    sp_pool_stats_hashrate(st, &hashrate, NULL);
    return hashrate;
}

static json_object *pool_stats_json(struct sp_pool *pool)
{
    struct sp_pool_stats st;
    struct sp_node_info ni;
    double hashrate;
    char formatted[64];
    json_object *o;
    uint64_t blocks_found;
    double last_block_reward = 0;

    sp_pool_stats_get(pool, &st);
    sp_pool_node_info(pool, &ni);
    hashrate = pool_hashrate_estimate(pool, &st);
    format_hashrate(hashrate, formatted, sizeof(formatted));
    blocks_found = st.blocks_found;
    if (pool->db != NULL) {
        struct sp_db_block row;
        uint64_t total = 0;

        if (sp_db_recent_blocks(pool->db, pool->coin->pool_id, 1, &row, 1,
                                &total) >= 0) {
            if (total > 0) {
                blocks_found = total;
                last_block_reward = row.reward;
            }
        }
    }

    o = json_object_new_object();
    if (o == NULL) {
        return NULL;
    }
    json_object_object_add(o, "connectedMiners", json_object_new_int64((int64_t)st.workers));
    json_object_object_add(o, "poolHashrate", json_object_new_double(hashrate));
    json_object_object_add(o, "poolHashrateFormatted", json_new_string(formatted));
    json_object_object_add(o, "sharesPerSecond",
                           json_object_new_double(pool_shares_per_second(pool, &st)));
    json_object_object_add(o, "networkDifficulty",
                           json_object_new_double(st.network_difficulty));
    json_object_object_add(o, "networkHashrate",
                           json_object_new_double(ni.networkhashps));
    json_object_object_add(o, "blockHeight", json_object_new_int64((int64_t)st.height));
    json_object_object_add(o, "blocksFound", json_object_new_int64((int64_t)blocks_found));
    json_object_object_add(o, "blockReward", json_object_new_double(last_block_reward));
    json_object_object_add(o, "poolEffort", json_object_new_double(0));
    json_object_object_add(o, "acceptedShares", json_object_new_int64((int64_t)st.accepted));
    json_object_object_add(o, "rejectedShares", json_object_new_int64((int64_t)st.rejected));
    json_object_object_add(o, "bestShareDiff", json_object_new_double(st.best_difficulty));
    /* Panel fields (same names the Python dashboard aggregates from the DB). */
    json_object_object_add(o, "d1", json_object_new_double(st.d1));
    json_object_object_add(o, "d5", json_object_new_double(st.d5));
    json_object_object_add(o, "d15", json_object_new_double(st.d15));
    json_object_object_add(o, "n1", json_object_new_int64((int64_t)st.n1));
    json_object_object_add(o, "n5", json_object_new_int64((int64_t)st.n5));
    json_object_object_add(o, "n15", json_object_new_int64((int64_t)st.n15));
    json_object_object_add(o, "last_share", json_object_new_int64((int64_t)st.last_share));
    json_object_object_add(o, "best_share", json_object_new_double(st.best_share));
    json_object_object_add(o, "pool_diff", json_object_new_double(st.pool_diff));
    json_object_object_add(o, "workers", json_object_new_int64((int64_t)st.workers));
    return o;
}

static json_object *pool_info_json(struct sp_pool *pool)
{
    json_object *o = json_object_new_object();
    json_object *coin = json_object_new_object();
    json_object *ports = json_object_new_object();
    json_object *pay = json_object_new_object();

    if (o == NULL) {
        return NULL;
    }

    json_object_object_add(o, "id", json_new_string(pool->coin->pool_id));
    json_object_object_add(coin, "type", json_new_string(pool->coin->symbol));
    json_object_object_add(coin, "algorithm", json_new_string(algorithm_for(pool->coin->symbol)));
    json_object_object_add(o, "coin", coin);
    /* Dashboard explorer link. Re-checked here even though the config
     * validates it: only an absolute http(s) URL may reach an href. */
    if (sp_explorer_url_valid(pool->coin->explorer_url)) {
        json_object_object_add(o, "explorerUrl",
                               json_new_string(pool->coin->explorer_url));
    }
    json_object_object_add(ports, "stratum", json_object_new_int((int)pool->coin->stratum_port));
    if (pool->coin->stratum_tls_port != 0) {
        json_object_object_add(ports, "stratumTls",
                               json_object_new_int((int)pool->coin->stratum_tls_port));
    }
    json_object_object_add(o, "ports", ports);
    json_object_object_add(o, "poolStats", pool_stats_json(pool));
    json_object_object_add(o, "address", json_new_string(pool->coin->address));
    json_object_object_add(pay, "enabled", json_object_new_boolean(1));
    json_object_object_add(pay, "payoutScheme", json_new_string("SOLO"));
    json_object_object_add(pay, "minimumPayment", json_object_new_double(0));
    json_object_object_add(o, "paymentProcessing", pay);
    return o;
}

static int send_json(struct sp_api *api, struct MHD_Connection *conn,
                     unsigned status, json_object *o)
{
    const char *str;
    char *copy;
    struct MHD_Response *resp;

    if (o == NULL) {
        return MHD_NO;
    }
    str = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
    copy = str != NULL ? strdup(str) : NULL;
    json_object_put(o);
    if (copy == NULL) {
        return MHD_NO;
    }
    resp = MHD_create_response_from_buffer(strlen(copy), copy, MHD_RESPMEM_MUST_FREE);
    if (resp == NULL) {
        free(copy);
        return MHD_NO;
    }
    MHD_add_response_header(resp, "Content-Type", "application/json");
    MHD_add_response_header(resp, "X-Content-Type-Options", "nosniff");
    if (api->cfg->global.api_cors_origin[0] != '\0') {
        MHD_add_response_header(resp, "Access-Control-Allow-Origin",
                                api->cfg->global.api_cors_origin);
        MHD_add_response_header(resp, "Vary", "Origin");
    }
    {
        int rc = MHD_queue_response(conn, status, resp);
        MHD_destroy_response(resp);
        return rc;
    }
}

#define SP_API_SOFTWARE_VERSION "spiral-pool-c/0.1.0"

/* Share-difficulty sum over a window -> approximate hashrate (H/s). */
static double window_hashrate(double diff_sum, double window_seconds)
{
    if (window_seconds <= 0) {
        return 0;
    }
    return diff_sum * 4294967296.0 / window_seconds;
}

/* The long windows (1h/6h/1d/7d) are not kept in memory: they are summed
 * from the accepted-share history in shares_<pool> so the dashboard keeps
 * showing the real record when the last few minutes carry no unique share
 * (a reconnecting or replaying miner), instead of copying the 15m estimate
 * into every window and painting the whole panel zero. */
#define SP_LONGHR_N 4
#define SP_LONGHR_TTL 60
#define SP_LONGHR_SLOTS 8
static const double sp_longhr_windows[SP_LONGHR_N] = {3600.0, 21600.0, 86400.0,
                                                     604800.0};

struct sp_longhr_entry {
    const struct sp_pool *pool;
    time_t refreshed; /* last refresh attempt, 0 = never */
    int have;         /* sums hold a successful query */
    int refreshing;   /* a query is in flight */
    double sum[SP_LONGHR_N];
    double available;
};
static pthread_mutex_t sp_longhr_mu = PTHREAD_MUTEX_INITIALIZER;
static struct sp_longhr_entry sp_longhr_tab[SP_LONGHR_SLOTS];

double sp_longhr_hashrate(double diff_sum, double window_s, double available_s)
{
    double denom;

    if (!(diff_sum > 0.0) || !(window_s > 0.0) || !(available_s > 0.0)) {
        return 0.0;
    }
    denom = window_s < available_s ? window_s : available_s;
    return diff_sum * 4294967296.0 / denom;
}

/* Refresh the long-window sums at most every SP_LONGHR_TTL seconds. The
 * query runs outside the lock: the API has SP_API_THREADS workers and a slow
 * database must not stall the other requests. A caller that arrives while a
 * refresh is in flight (or inside a failure back-off) gets the last good
 * sums when there are any, and -1 otherwise so the panel falls back to the
 * 15m estimate. A failed refresh is retried no sooner than the TTL. */
static int sp_longhr_get(struct sp_pool *pool, double *sums, double *available)
{
    struct sp_longhr_entry *e = NULL;
    struct sp_longhr_entry *slot = NULL;
    time_t now = time(NULL);
    int rc;

    if (pool == NULL || pool->db == NULL || pool->coin == NULL) {
        return -1;
    }
    pthread_mutex_lock(&sp_longhr_mu);
    for (size_t i = 0; i < SP_LONGHR_SLOTS; i++) {
        struct sp_longhr_entry *c = &sp_longhr_tab[i];

        if (c->pool == pool) {
            e = c;
            break;
        }
        if (c->pool == NULL && slot == NULL) {
            slot = c;
        }
    }
    if (e == NULL) {
        e = slot;
    }
    if (e == NULL) {
        /* No cache slot (pathological): query inline, uncached. */
        pthread_mutex_unlock(&sp_longhr_mu);
        return sp_db_shares_diff_windows(pool->db, pool->coin->pool_id,
                                         sp_longhr_windows, SP_LONGHR_N, sums,
                                         available);
    }
    if (e->pool == NULL) {
        e->pool = pool;
        e->refreshed = 0;
        e->have = 0;
        e->refreshing = 0;
        memset(e->sum, 0, sizeof(e->sum));
        e->available = 0;
    }
    if (e->refreshing) {
        rc = (e->have != 0) ? 0 : -1;
        if (rc == 0) {
            memcpy(sums, e->sum, sizeof(e->sum));
            *available = e->available;
        }
        pthread_mutex_unlock(&sp_longhr_mu);
        return rc;
    }
    if (e->refreshed != 0 && now - e->refreshed < SP_LONGHR_TTL) {
        rc = (e->have != 0) ? 0 : -1;
        if (rc == 0) {
            memcpy(sums, e->sum, sizeof(e->sum));
            *available = e->available;
        }
        pthread_mutex_unlock(&sp_longhr_mu);
        return rc;
    }
    e->refreshing = 1;
    pthread_mutex_unlock(&sp_longhr_mu);

    rc = sp_db_shares_diff_windows(pool->db, pool->coin->pool_id,
                                   sp_longhr_windows, SP_LONGHR_N, sums,
                                   available);

    pthread_mutex_lock(&sp_longhr_mu);
    e->refreshing = 0;
    e->refreshed = now; /* success or failure: back off for the TTL */
    if (rc == 0) {
        e->have = 1;
        memcpy(e->sum, sums, sizeof(e->sum));
        e->available = *available;
    } else if (e->have != 0) {
        memcpy(sums, e->sum, sizeof(e->sum));
        *available = e->available;
        rc = 0;
    }
    pthread_mutex_unlock(&sp_longhr_mu);
    return rc;
}

static void block_entry(json_object *arr, uint64_t height, const char *hash,
                        const char *miner, int64_t when, const char *status,
                        int64_t confirmations, double reward)
{
    json_object *b = json_object_new_object();

    if (b == NULL) {
        return;
    }
    json_object_object_add(b, "height", json_object_new_int64((int64_t)height));
    json_object_object_add(b, "block_height",
                           json_object_new_int64((int64_t)height));
    json_object_object_add(b, "hash", json_new_string(hash != NULL ? hash : ""));
    json_object_object_add(b, "worker",
                           json_new_string(miner != NULL ? miner : ""));
    json_object_object_add(b, "miner",
                           json_new_string(miner != NULL ? miner : ""));
    json_object_object_add(b, "time", json_object_new_int64(when));
    json_object_object_add(b, "timestamp", json_object_new_int64(when));
    json_object_object_add(b, "status",
                           json_new_string(status != NULL ? status : "pending"));
    json_object_object_add(b, "confirmation", json_object_new_int64(confirmations));
    json_object_object_add(b, "confirmations", json_object_new_int64(confirmations));
    json_object_object_add(b, "reward", json_object_new_double(reward));
    json_object_object_add(b, "coinbase", json_new_string(""));
    json_object_array_add(arr, b);
}

/* Block-row classification cache (QW-12). Before this, every /api/pool or
 * /api/blocks request did one getblockhash RPC per pending row, which could
 * pin the 4 API threads for minutes on a slow node. Entries live 60 s and at
 * most SP_BLOCK_CLASS_RPC_PER_SEC misses reach the node. */
#define SP_BLOCK_CLASS_TTL 60
#define SP_BLOCK_CLASS_RPC_PER_SEC 5

static int block_cache_lookup(struct sp_pool *pool, const char *hash, char *out,
                              size_t cap)
{
    int found = 0;
    time_t now = time(NULL);

    pthread_mutex_lock(&pool->block_cache_lock);
    for (size_t i = 0; i < sizeof(pool->block_cache) / sizeof(pool->block_cache[0]);
         i++) {
        if (pool->block_cache[i].hash[0] != '\0' &&
            strcmp(pool->block_cache[i].hash, hash) == 0 &&
            pool->block_cache[i].expires > now) {
            snprintf(out, cap, "%s", pool->block_cache[i].status);
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&pool->block_cache_lock);
    return found;
}

static void block_cache_store(struct sp_pool *pool, const char *hash,
                              const char *status)
{
    struct sp_block_class *e;

    pthread_mutex_lock(&pool->block_cache_lock);
    e = &pool->block_cache[pool->block_cache_next];
    snprintf(e->hash, sizeof(e->hash), "%s", hash);
    snprintf(e->status, sizeof(e->status), "%s", status);
    e->expires = time(NULL) + SP_BLOCK_CLASS_TTL;
    pool->block_cache_next =
        (pool->block_cache_next + 1) %
        (sizeof(pool->block_cache) / sizeof(pool->block_cache[0]));
    pthread_mutex_unlock(&pool->block_cache_lock);
}

/* Reserve an RPC slot for a classification. Returns 1 when allowed. */
static int block_cache_rpc_slot(struct sp_pool *pool)
{
    struct timespec ts;
    long long now_ms;
    int allowed = 0;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    now_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    pthread_mutex_lock(&pool->block_cache_lock);
    if (now_ms - pool->block_cache_last_rpc_ms >= 1000 / SP_BLOCK_CLASS_RPC_PER_SEC) {
        pool->block_cache_last_rpc_ms = now_ms;
        allowed = 1;
    }
    pthread_mutex_unlock(&pool->block_cache_lock);
    return allowed;
}

/* A pending/submitted block may never have reached the chain (orphan or
 * stale). Ask the node for the canonical hash at that height: if it differs,
 * the recorded block is not in the chain. `out` is caller-owned: the HTTP
 * handler runs on a libmicrohttpd worker, so no static buffer is allowed. */
static void classified_block_status(struct sp_pool *pool,
                                    const char *status, uint64_t height,
                                    const char *hash, char *out, size_t out_cap)
{
    char params[48];
    char err[160];
    char cached[32];
    struct sp_rpc_client rpc;
    struct json_object *res;
    const char *node_hash;

    if (status == NULL) {
        status = "";
    }
    snprintf(out, out_cap, "%s", status);
    if (hash == NULL || hash[0] == '\0' || height == 0 || !pool->rpc_ok) {
        return;
    }
    if (strcasecmp(status, "pending") != 0 && strcasecmp(status, "submitted") != 0) {
        return;
    }
    if (block_cache_lookup(pool, hash, cached, sizeof(cached))) {
        snprintf(out, out_cap, "%s", cached);
        return;
    }
    if (!block_cache_rpc_slot(pool)) {
        return; /* keep the recorded status; the next request retries */
    }
    sp_pool_rpc_copy(pool, &rpc);
    if (rpc.host[0] == '\0') {
        return;
    }
    snprintf(params, sizeof(params), "[%llu]", (unsigned long long)height);
    res = sp_rpc_call(&rpc, "getblockhash", params, err, sizeof(err));
    if (res == NULL) {
        return; /* height unknown to the node yet, or RPC failed */
    }
    node_hash = json_object_get_string(res);
    if (node_hash != NULL) {
        const char *classified =
            strcasecmp(node_hash, hash) == 0 ? "confirmed" : "orphaned";

        snprintf(out, out_cap, "%s", classified);
        block_cache_store(pool, hash, classified);
    }
    json_object_put(res);
}

static json_object *blocks_array_json(struct sp_pool *pool)
{
    json_object *arr = json_object_new_array();
    struct sp_node_info ni;
    uint64_t tip;

    if (arr == NULL) {
        return NULL;
    }
    sp_pool_node_info(pool, &ni);
    tip = ni.blocks;
    if (pool->db != NULL) {
        struct sp_db_block rows[200];
        uint64_t total = 0;
        int n = sp_db_recent_blocks(pool->db, pool->coin->pool_id, 200, rows, 200,
                                   &total);
        if (n > 0) {
            for (int i = 0; i < n; i++) {
                char status[32];
                int64_t confirmations = 0;

                classified_block_status(pool, rows[i].status, rows[i].height,
                                        rows[i].hash, status, sizeof(status));
                if (strcasestr(status, "confirm") != NULL && tip >= rows[i].height) {
                    confirmations = (int64_t)(tip - rows[i].height + 1);
                }
                block_entry(arr, rows[i].height, rows[i].hash, rows[i].miner,
                            rows[i].created, status, confirmations, rows[i].reward);
            }
            return arr;
        }
    }
    {
        struct sp_block_record rec[SP_BLOCK_HISTORY];
        size_t n = sp_pool_blocks_get(pool, rec, SP_BLOCK_HISTORY);
        for (size_t i = 0; i < n; i++) {
            block_entry(arr, rec[i].height, rec[i].hash, rec[i].miner,
                        (int64_t)rec[i].found,
                        rec[i].submitted ? "submitted" : "pending", 0, 0.0);
        }
    }
    return arr;
}

/* The "pool" object of the dashboard contract (also returned by /api/pool). */
static json_object *panel_pool_json(struct sp_pool *pool)
{
    struct sp_pool_stats st;
    struct sp_worker_stat workers[256];
    size_t nworkers;
    json_object *o;
    json_object *blocks;
    time_t now = time(NULL);
    double uptime;
    double hr1m, hr5m, hr15m, hr1h, hr6h, hr1d, hr7d;
    double sps1, sps5, sps15;
    double best;
    double pooldiff;
    uint64_t confirmed = 0;
    uint64_t orphaned = 0;
    uint64_t pending = 0;
    uint64_t lastblock = 0;
    uint64_t blocksfound;
    struct sp_node_info ni;
    double node_diff;
    uint64_t node_blocks;
    const char *subversion;
    int node_connections;

    sp_pool_stats_get(pool, &st);
    sp_pool_node_info(pool, &ni);
    node_diff = ni.difficulty > 0 ? ni.difficulty : st.network_difficulty;
    node_blocks = ni.blocks > 0 ? ni.blocks : st.height;
    subversion = ni.subversion[0] != '\0' ? ni.subversion : SP_API_SOFTWARE_VERSION;
    node_connections = ni.connections > 0 ? ni.connections : (int)st.connections;
    blocksfound = st.blocks_found;
    nworkers = sp_pool_workers_get(pool, workers, 256);
    blocks = blocks_array_json(pool);
    uptime = (double)(now - st.started);
    if (uptime < 1) {
        uptime = 1;
    }
    hr1m = window_hashrate(st.d1, 60);
    hr5m = window_hashrate(st.d5, 300);
    hr15m = window_hashrate(st.d15, 900);
    /* 1h/6h/1d/7d are summed from the accepted-share history so they keep
     * reflecting the record even when the last minutes carry no unique
     * share. Without share history (or while the database is unavailable)
     * keep the old 15m-based estimate. */
    {
        double lsum[SP_LONGHR_N];
        double lavail = 0.0;

        if (sp_longhr_get(pool, lsum, &lavail) == 0 && lavail > 0.0) {
            hr1h = sp_longhr_hashrate(lsum[0], sp_longhr_windows[0], lavail);
            hr6h = sp_longhr_hashrate(lsum[1], sp_longhr_windows[1], lavail);
            hr1d = sp_longhr_hashrate(lsum[2], sp_longhr_windows[2], lavail);
            hr7d = sp_longhr_hashrate(lsum[3], sp_longhr_windows[3], lavail);
        } else {
            hr1h = hr6h = hr1d = hr7d = hr15m;
        }
    }
    sps1 = (double)st.n1 / 60.0;
    sps5 = (double)st.n5 / 300.0;
    sps15 = (double)st.n15 / 900.0;
    best = st.best_difficulty;
    pooldiff = st.pool_diff > 0 ? st.pool_diff : best;
    if (pool->db != NULL) {
        struct sp_db_block rows[200];
        uint64_t total = 0;
        int n = sp_db_recent_blocks(pool->db, pool->coin->pool_id, 200, rows, 200,
                                   &total);
        if (n > 0) {
            blocksfound = total;
            for (int i = 0; i < n; i++) {
                char status[33];
                classified_block_status(pool, rows[i].status, rows[i].height,
                                        rows[i].hash, status, sizeof(status));
                for (char *q = status; *q != '\0'; q++) {
                    if (*q >= 'A' && *q <= 'Z') {
                        *q = (char)(*q - 'A' + 'a');
                    }
                }
                if (strstr(status, "orphan") != NULL) {
                    orphaned++;
                } else if (strstr(status, "confirm") != NULL ||
                           strstr(status, "submitted") != NULL ||
                           strstr(status, "paid") != NULL) {
                    confirmed++;
                } else {
                    pending++;
                }
            }
            lastblock = rows[0].height;
        }
    }
    if (confirmed == 0 && pending == 0 && orphaned == 0) {
        struct sp_block_record rec[SP_BLOCK_HISTORY];
        size_t n = sp_pool_blocks_get(pool, rec, SP_BLOCK_HISTORY);
        for (size_t i = 0; i < n; i++) {
            if (rec[i].submitted) {
                confirmed++;
            } else {
                pending++;
            }
        }
        if (n > 0) {
            lastblock = rec[0].height;
        }
    }

    o = json_object_new_object();
    if (o == NULL) {
        json_object_put(blocks);
        return NULL;
    }
    json_object_object_add(o, "runtime", json_object_new_int64((int64_t)uptime));
    json_object_object_add(o, "uptime", json_object_new_int64((int64_t)uptime));
    json_object_object_add(o, "lastupdate",
                           json_object_new_int64((int64_t)(st.last_share > 0
                                                               ? st.last_share
                                                               : now)));
    json_object_object_add(o, "timestamp",
                           json_object_new_int64((int64_t)(st.last_share > 0
                                                               ? st.last_share
                                                               : now)));
    json_object_object_add(o, "block_height",
                           json_object_new_int64((int64_t)node_blocks));
    json_object_object_add(o, "height", json_object_new_int64((int64_t)node_blocks));
    json_object_object_add(o, "synced",
                           json_object_new_boolean(pool->rpc_ok || pool->test_mode));
    json_object_object_add(o, "hashrate1m", json_object_new_double(hr1m));
    json_object_object_add(o, "hashrate5m", json_object_new_double(hr5m));
    json_object_object_add(o, "hashrate15m", json_object_new_double(hr15m));
    json_object_object_add(o, "hashrate1hr", json_object_new_double(hr1h));
    json_object_object_add(o, "hashrate6hr", json_object_new_double(hr6h));
    json_object_object_add(o, "hashrate1d", json_object_new_double(hr1d));
    json_object_object_add(o, "hashrate7d", json_object_new_double(hr7d));
    json_object_object_add(o, "accepted", json_object_new_int64((int64_t)st.accepted));
    json_object_object_add(o, "rejected", json_object_new_int64((int64_t)st.rejected));
    json_object_object_add(o, "bestshare", json_object_new_double(best));
    json_object_object_add(o, "pooldiff", json_object_new_double(pooldiff));
    json_object_object_add(o, "diff", json_object_new_double(pooldiff));
    json_object_object_add(o, "lastshare",
                           json_object_new_int64((int64_t)st.last_share));
    json_object_object_add(o, "SPS1m", json_object_new_double(sps1));
    json_object_object_add(o, "SPS5m", json_object_new_double(sps5));
    json_object_object_add(o, "SPS15m", json_object_new_double(sps15));
    json_object_object_add(o, "networkhashps",
                           json_object_new_double(ni.networkhashps));
    json_object_object_add(o, "networkdiff", json_object_new_double(node_diff));
    json_object_object_add(o, "version", json_new_string(subversion));
    json_object_object_add(o, "connections",
                           json_object_new_int64((int64_t)node_connections));
    json_object_object_add(o, "workers", json_object_new_int64((int64_t)nworkers));
    json_object_object_add(o, "users", json_object_new_int64((int64_t)nworkers));
    json_object_object_add(o, "blocksfound",
                           json_object_new_int64((int64_t)blocksfound));
    json_object_object_add(o, "confirmed",
                           json_object_new_int64((int64_t)confirmed));
    json_object_object_add(o, "orphaned",
                           json_object_new_int64((int64_t)orphaned));
    json_object_object_add(o, "pending", json_object_new_int64((int64_t)pending));
    json_object_object_add(o, "lastblock", json_object_new_int64((int64_t)lastblock));
    if (blocks == NULL) {
        blocks = json_object_new_array();
    }
    if (blocks != NULL) {
        json_object_object_add(o, "blocks", json_object_get(blocks));
        json_object_object_add(o, "found_blocks", blocks);
    }
    return o;
}

static json_object *panel_stats_json(struct sp_api *api)
{
    struct sp_pool *pool;
    struct sp_pool_stats st;
    json_object *pool_obj;
    json_object *root;
    json_object *node;

    if (api->pool_count == 0 || api->pools == NULL) {
        return NULL;
    }
    pool = &api->pools[0];
    sp_pool_stats_get(pool, &st);
    pool_obj = panel_pool_json(pool);
    if (pool_obj == NULL) {
        return NULL;
    }
    root = json_object_new_object();
    if (root == NULL) {
        json_object_put(pool_obj);
        return NULL;
    }
    node = json_object_new_object();
    if (node != NULL) {
        struct sp_node_info ni;
        sp_pool_node_info(pool, &ni);
        json_object_object_add(node, "blocks",
                               json_object_new_int64((int64_t)(ni.blocks > 0
                                                                   ? ni.blocks
                                                                   : st.height)));
        json_object_object_add(node, "synced",
                               json_object_new_boolean(pool->rpc_ok ||
                                                       pool->test_mode));
        json_object_object_add(node, "networkhashps",
                               json_object_new_double(ni.networkhashps));
        json_object_object_add(node, "difficulty",
                               json_object_new_double(ni.difficulty > 0
                                                          ? ni.difficulty
                                                          : st.network_difficulty));
        json_object_object_add(node, "subversion",
                               json_new_string(ni.subversion[0] != '\0'
                                                   ? ni.subversion
                                                   : SP_API_SOFTWARE_VERSION));
        json_object_object_add(node, "connections",
                               json_object_new_int64(ni.connections));
    }
    json_object_object_add(root, "node", node != NULL ? node
                                                      : json_object_new_object());
    json_object_object_add(root, "pool", json_object_get(pool_obj));
    json_object_object_foreach(pool_obj, kk, vv) {
        json_object_object_add(root, kk, json_object_get(vv));
    }
    json_object_put(pool_obj);
    return root;
}

static json_object *panel_users_json(struct sp_api *api)
{
    struct sp_pool *pool;
    struct sp_worker_stat workers[256];
    size_t n;
    json_object *root;
    json_object *arr;
    time_t now = time(NULL);

    if (api->pool_count == 0 || api->pools == NULL) {
        return NULL;
    }
    pool = &api->pools[0];
    n = sp_pool_workers_get(pool, workers, 256);
    root = json_object_new_object();
    arr = json_object_new_array();
    if (root == NULL || arr == NULL) {
        json_object_put(root);
        json_object_put(arr);
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        json_object *w = json_object_new_object();
        double elapsed = (double)(now - workers[i].connected_at);
        double hr;
        if (elapsed < 1) {
            elapsed = 1;
        }
        hr = (double)workers[i].accepted * workers[i].difficulty * 4294967296.0 /
             elapsed;
        if (w == NULL) {
            continue;
        }
        json_object_object_add(w, "worker", json_new_string(workers[i].worker));
        json_object_object_add(w, "workername",
                               json_new_string(workers[i].worker));
        json_object_object_add(w, "user", json_new_string(workers[i].worker));
        json_object_object_add(w, "username",
                               json_new_string(workers[i].worker));
        json_object_object_add(w, "hashrate1m", json_object_new_double(hr));
        json_object_object_add(w, "hashrate5m", json_object_new_double(hr));
        json_object_object_add(w, "hashrate15m", json_object_new_double(hr));
        json_object_object_add(w, "hashrate1hr", json_object_new_double(hr));
        json_object_object_add(w, "shares",
                               json_object_new_int64((int64_t)workers[i].shares_15m));
        json_object_object_add(w, "accepted",
                               json_object_new_int64((int64_t)workers[i].accepted));
        json_object_object_add(w, "bestshare",
                               json_object_new_double(workers[i].best_share));
        json_object_object_add(w, "lastshare",
                               json_object_new_int64((int64_t)workers[i].last_activity));
        json_object_object_add(w, "difficulty",
                               json_object_new_double(workers[i].difficulty));
        json_object_array_add(arr, w);
    }
    json_object_object_add(root, "pool", panel_pool_json(pool));
    json_object_object_add(root, "workers", arr);
    {
        json_object *blocks = blocks_array_json(pool);
        if (blocks != NULL) {
            json_object_object_add(root, "blocks", json_object_get(blocks));
            json_object_object_add(root, "found_blocks", blocks);
        }
    }
    return root;
}

static struct sp_pool *find_pool(struct sp_api *api, const char *id)
{
    for (size_t i = 0; i < api->pool_count; i++) {
        if (strcmp(api->pools[i].coin->pool_id, id) == 0) {
            return &api->pools[i];
        }
    }
    return NULL;
}

static int not_found(struct sp_api *api, struct MHD_Connection *conn)
{
    json_object *o = json_object_new_object();
    if (o == NULL) {
        return MHD_NO;
    }
    json_object_object_add(o, "error", json_new_string("not found"));
    return send_json(api, conn, MHD_HTTP_NOT_FOUND, o);
}

/* Readiness (QW-05): /health used to be a constant "ok". It now reports
 * rpc_down / no_job / job_stale / db_down, while /live stays 200 as long as
 * the process answers (systemd liveness). No RPC is made here: the state is
 * what the watchdog already maintains, so /health stays fast with a hung
 * node (tested by api_slow_node_test.py). */
static void pool_readiness(struct sp_api *api, json_object *reasons, int *degraded)
{
    time_t now = time(NULL);

    for (size_t i = 0; i < api->pool_count; i++) {
        struct sp_pool *pool = &api->pools[i];
        struct sp_job j;
        char reason[192];

        if (pool->test_mode) {
            if (sp_job_manager_snapshot(&pool->job, &j) != 0) {
                snprintf(reason, sizeof(reason), "no_job:%s", pool->coin->pool_id);
                json_object_array_add(reasons, json_new_string(reason));
                *degraded = 1;
            }
            continue;
        }
        if (!atomic_load(&pool->rpc_ok)) {
            snprintf(reason, sizeof(reason), "rpc_down:%s", pool->coin->pool_id);
            json_object_array_add(reasons, json_new_string(reason));
            *degraded = 1;
        }
        if (sp_job_manager_snapshot(&pool->job, &j) != 0) {
            snprintf(reason, sizeof(reason), "no_job:%s", pool->coin->pool_id);
            json_object_array_add(reasons, json_new_string(reason));
            *degraded = 1;
        } else if (now - j.created > 120 ||
                   atomic_load(&pool->job_stale)) {
            snprintf(reason, sizeof(reason), "job_stale:%s", pool->coin->pool_id);
            json_object_array_add(reasons, json_new_string(reason));
            *degraded = 1;
        }
    }
    if (api->cfg->db.enabled) {
        int db_down = 1;

        for (size_t i = 0; i < api->pool_count; i++) {
            if (api->pools[i].db != NULL) {
                db_down = 0;
                break;
            }
        }
        if (db_down) {
            json_object_array_add(reasons, json_new_string("db_down"));
            *degraded = 1;
        }
    }
}

static void label_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;

    if (in == NULL) {
        in = "";
    }
    for (const char *p = in; *p != '\0' && o + 1 < cap; p++) {
        unsigned char c = (unsigned char)*p;

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            out[o++] = (char)c;
        } else {
            out[o++] = '_';
        }
    }
    out[o] = '\0';
}

/* Prometheus text exposition (PR-02). */
static int handle_metrics(struct sp_api *api, struct MHD_Connection *conn)
{
    size_t cap = 65536;
    char *buf = malloc(cap);
    size_t off = 0;
    struct MHD_Response *resp;

    if (buf == NULL) {
        return MHD_NO;
    }
#define APP(...)                                                                   \
    do {                                                                           \
        if (off < cap) {                                                           \
            int n_ = snprintf(buf + off, cap - off, __VA_ARGS__);                   \
            if (n_ > 0) {                                                          \
                off += ((size_t)n_ < cap - off) ? (size_t)n_ : (cap - off - 1);    \
            }                                                                      \
        }                                                                          \
    } while (0)

    APP("# HELP sp_shares_total Accepted/rejected shares by result.\n"
        "# TYPE sp_shares_total counter\n");
    APP("# HELP sp_blocks_found_total Blocks found by the pool.\n"
        "# TYPE sp_blocks_found_total counter\n");
    APP("# HELP sp_sessions Open Stratum sessions.\n"
        "# TYPE sp_sessions gauge\n");
    APP("# HELP sp_workers Authorized workers.\n"
        "# TYPE sp_workers gauge\n");
    APP("# HELP sp_share_rate Shares per second (rolling window).\n"
        "# TYPE sp_share_rate gauge\n");
    APP("# HELP sp_pool_hashrate Pool hashrate in H/s (rolling window).\n"
        "# TYPE sp_pool_hashrate gauge\n");
    APP("# HELP sp_job_age_seconds Age of the current job template.\n"
        "# TYPE sp_job_age_seconds gauge\n");
    APP("# HELP sp_rpc_up Whether the pool has a usable node RPC.\n"
        "# TYPE sp_rpc_up gauge\n");
    APP("# HELP sp_rpc_consecutive_failures Consecutive getblocktemplate failures.\n"
        "# TYPE sp_rpc_consecutive_failures gauge\n");
    APP("# HELP sp_best_share_difficulty Best share difficulty seen.\n"
        "# TYPE sp_best_share_difficulty gauge\n");
    APP("# HELP sp_db_queue_depth Async DB queue depth.\n"
        "# TYPE sp_db_queue_depth gauge\n");
    APP("# HELP sp_db_dropped_total DB operations dropped (queue full).\n"
        "# TYPE sp_db_dropped_total counter\n");
    APP("# HELP sp_block_submit_pending Blocks waiting for submission.\n"
        "# TYPE sp_block_submit_pending gauge\n");
    APP("# HELP sp_block_submit_retries_total Block submissions retried.\n"
        "# TYPE sp_block_submit_retries_total counter\n");
    APP("# HELP sp_node_up Node reachable (no pending failures).\n"
        "# TYPE sp_node_up gauge\n");
    APP("# HELP sp_node_active Node currently selected.\n"
        "# TYPE sp_node_active gauge\n");
    APP("# HELP sp_node_switches_total Node failover switches.\n"
        "# TYPE sp_node_switches_total counter\n");

    for (size_t i = 0; i < api->pool_count; i++) {
        struct sp_pool *pool = &api->pools[i];
        struct sp_pool_stats st;
        struct sp_job j;
        char pid[SP_MAX_ID * 2];
        double hashrate = 0;
        double sps = 0;
        long long age = -1;
        int switches;
        int active;
        size_t nc;
        int order[SP_MAX_NODES];
        int fails[SP_MAX_NODES];

        label_escape(pool->coin->pool_id, pid, sizeof(pid));
        sp_pool_stats_get(pool, &st);
        sp_pool_stats_hashrate(&st, &hashrate, &sps);
        if (sp_job_manager_snapshot(&pool->job, &j) == 0) {
            age = (long long)(time(NULL) - j.created);
        }
        APP("sp_shares_total{pool=\"%s\",result=\"accepted\"} %llu\n", pid,
            (unsigned long long)st.accepted);
        APP("sp_shares_total{pool=\"%s\",result=\"rejected\"} %llu\n", pid,
            (unsigned long long)st.rejected);
        APP("sp_shares_total{pool=\"%s\",result=\"stale\"} %llu\n", pid,
            (unsigned long long)st.stale);
        APP("sp_shares_total{pool=\"%s\",result=\"low_diff\"} %llu\n", pid,
            (unsigned long long)st.low_difficulty);
        APP("sp_shares_total{pool=\"%s\",result=\"invalid\"} %llu\n", pid,
            (unsigned long long)st.invalid);
        APP("sp_shares_total{pool=\"%s\",result=\"duplicate\"} %llu\n", pid,
            (unsigned long long)st.duplicates);
        APP("sp_blocks_found_total{pool=\"%s\"} %llu\n", pid,
            (unsigned long long)st.blocks_found);
        APP("sp_sessions{pool=\"%s\"} %zu\n", pid, st.connections);
        APP("sp_workers{pool=\"%s\"} %zu\n", pid, st.workers);
        APP("sp_share_rate{pool=\"%s\"} %.6f\n", pid, sps);
        APP("sp_pool_hashrate{pool=\"%s\"} %.6f\n", pid, hashrate);
        APP("sp_job_age_seconds{pool=\"%s\"} %lld\n", pid, age);
        APP("sp_rpc_up{pool=\"%s\"} %d\n", pid, atomic_load(&pool->rpc_ok) ? 1 : 0);
        APP("sp_rpc_consecutive_failures{pool=\"%s\"} %d\n", pid,
            __atomic_load_n(&pool->gbt_failures, __ATOMIC_RELAXED));
        APP("sp_best_share_difficulty{pool=\"%s\"} %.9g\n", pid, st.best_difficulty);

        if (pool->db != NULL) {
            struct sp_db_metrics dm;

            sp_db_metrics_get(pool->db, &dm);
            APP("sp_db_queue_depth{pool=\"%s\"} %zu\n", pid, dm.queue_depth);
            APP("sp_db_dropped_total{pool=\"%s\"} %llu\n", pid,
                (unsigned long long)dm.dropped);
        }
        if (pool->block_submit != NULL) {
            struct sp_blocksubmit_metrics bm;

            sp_blocksubmit_metrics_get(pool->block_submit, &bm);
            APP("sp_block_submit_pending{pool=\"%s\"} %llu\n", pid,
                (unsigned long long)bm.pending);
            APP("sp_block_submit_retries_total{pool=\"%s\"} %llu\n", pid,
                (unsigned long long)bm.retries);
        }

        pthread_mutex_lock(&pool->rpc_lock);
        nc = pool->node_count;
        active = pool->active_node;
        switches = pool->node_switches;
        for (size_t k = 0; k < nc; k++) {
            order[k] = pool->node_order[k];
            fails[order[k]] = pool->node_state[order[k]].failures;
        }
        pthread_mutex_unlock(&pool->rpc_lock);
        for (size_t k = 0; k < nc; k++) {
            char nid[SP_MAX_ID * 2];

            label_escape(pool->coin->nodes[order[k]].id, nid, sizeof(nid));
            APP("sp_node_up{pool=\"%s\",node=\"%s\"} %d\n", pid, nid,
                fails[order[k]] == 0 ? 1 : 0);
            APP("sp_node_active{pool=\"%s\",node=\"%s\"} %d\n", pid, nid,
                order[k] == active ? 1 : 0);
        }
        APP("sp_node_switches_total{pool=\"%s\"} %d\n", pid, switches);
    }
#undef APP

    resp = MHD_create_response_from_buffer(off, buf, MHD_RESPMEM_MUST_FREE);
    if (resp == NULL) {
        free(buf);
        return MHD_NO;
    }
    MHD_add_response_header(resp, "Content-Type",
                            "text/plain; version=0.0.4; charset=utf-8");
    MHD_add_response_header(resp, "X-Content-Type-Options", "nosniff");
    {
        int rc = MHD_queue_response(conn, MHD_HTTP_OK, resp);
        MHD_destroy_response(resp);
        return rc;
    }
}

static int handle_pools(struct sp_api *api, struct MHD_Connection *conn,
                        const char *url)
{
    if (strcmp(url, "/api/pools") == 0) {
        json_object *root = json_object_new_object();
        json_object *arr = json_object_new_array();
        if (root == NULL || arr == NULL) {
            json_object_put(root);
            json_object_put(arr);
            return MHD_NO;
        }
        for (size_t i = 0; i < api->pool_count; i++) {
            json_object_array_add(arr, pool_info_json(&api->pools[i]));
        }
        json_object_object_add(root, "software", json_new_string("spiral-stratum"));
        json_object_object_add(root, "version",
                               json_new_string(SP_API_VERSION "-V2"));
        json_object_object_add(root, "pools", arr);
        return send_json(api, conn, MHD_HTTP_OK, root);
    }
    if (strncmp(url, "/api/pools/", 11) == 0) {
        const char *rest = url + 11;
        const char *slash = strchr(rest, '/');
        char id[SP_MAX_ID];
        size_t idlen = slash != NULL ? (size_t)(slash - rest) : strlen(rest);
        struct sp_pool *pool;

        if (idlen == 0 || idlen >= sizeof(id)) {
            return not_found(api, conn);
        }
        memcpy(id, rest, idlen);
        id[idlen] = '\0';
        pool = find_pool(api, id);
        if (pool == NULL) {
            return not_found(api, conn);
        }
        if (slash == NULL || strcmp(slash, "/") == 0) {
            return send_json(api, conn, MHD_HTTP_OK, pool_info_json(pool));
        }
        if (strcmp(slash, "/stats") == 0) {
            return send_json(api, conn, MHD_HTTP_OK, pool_stats_json(pool));
        }
        if (strcmp(slash, "/network") == 0) {
            struct sp_pool_stats st;
            struct sp_node_info ni;
            json_object *o = json_object_new_object();
            sp_pool_stats_get(pool, &st);
            sp_pool_node_info(pool, &ni);
            json_object_object_add(o, "coin", json_new_string(pool->coin->symbol));
            json_object_object_add(o, "difficulty",
                                   json_object_new_double(st.network_difficulty));
            json_object_object_add(o, "height", json_object_new_int64((int64_t)st.height));
            json_object_object_add(o, "hashrate",
                                   json_object_new_double(ni.networkhashps));
            return send_json(api, conn, MHD_HTTP_OK, o);
        }
        if (strcmp(slash, "/connections") == 0 || strcmp(slash, "/miners") == 0) {
            struct sp_worker_stat workers[256];
            size_t n = sp_pool_workers_get(pool, workers, 256);
            json_object *o = json_object_new_object();
            json_object *arr = json_object_new_array();
            for (size_t i = 0; i < n; i++) {
                json_object *w = json_object_new_object();
                json_object_object_add(w, "sessionId",
                                       json_object_new_int64((int64_t)workers[i].session_id));
                json_object_object_add(w, "workerName",
                                       json_new_string(workers[i].worker));
                json_object_object_add(w, "minerAddress",
                                       json_new_string(pool->coin->address));
                json_object_object_add(w, "userAgent",
                                       json_new_string(workers[i].useragent));
                json_object_object_add(w, "remoteAddr",
                                       json_new_string(workers[i].ip));
                json_object_object_add(w, "connectedAt",
                                       json_object_new_int64((int64_t)workers[i].connected_at));
                json_object_object_add(w, "lastActivity",
                                       json_object_new_int64((int64_t)workers[i].last_activity));
                json_object_object_add(w, "difficulty",
                                       json_object_new_double(workers[i].difficulty));
                json_object_object_add(w, "shareCount",
                                       json_object_new_int64((int64_t)(workers[i].accepted +
                                                                       workers[i].rejected)));
                json_object_array_add(arr, w);
            }
            json_object_object_add(o, "poolId",
                                   json_new_string(pool->coin->pool_id));
            json_object_object_add(o, "coin", json_new_string(pool->coin->symbol));
            json_object_object_add(o, "total", json_object_new_int64((int64_t)n));
            json_object_object_add(o, "connections", arr);
            return send_json(api, conn, MHD_HTTP_OK, o);
        }
        if (strcmp(slash, "/blocks") == 0) {
            struct sp_block_record blocks[SP_BLOCK_HISTORY];
            size_t n = sp_pool_blocks_get(pool, blocks, SP_BLOCK_HISTORY);
            json_object *arr = json_object_new_array();
            for (size_t i = 0; i < n; i++) {
                json_object *b = json_object_new_object();
                json_object_object_add(b, "blockHeight",
                                       json_object_new_int64((int64_t)blocks[i].height));
                json_object_object_add(b, "status",
                                       json_new_string(blocks[i].submitted
                                                                  ? "submitted"
                                                                  : "pending"));
                json_object_object_add(b, "confirmationProgress",
                                       json_object_new_double(0));
                json_object_object_add(b, "networkDifficulty",
                                       json_object_new_double(blocks[i].difficulty));
                json_object_object_add(b, "effort", json_object_new_double(0));
                json_object_object_add(b, "miner",
                                       json_new_string(blocks[i].miner));
                json_object_object_add(b, "reward", json_object_new_double(0));
                json_object_object_add(b, "hash", json_new_string(blocks[i].hash));
                json_object_object_add(b, "created",
                                       json_object_new_int64((int64_t)blocks[i].found));
                json_object_object_add(b, "coin",
                                       json_new_string(pool->coin->symbol));
                json_object_array_add(arr, b);
            }
            return send_json(api, conn, MHD_HTTP_OK, arr);
        }
        return not_found(api, conn);
    }
    if (strcmp(url, "/api/stats") == 0) {
        json_object *o = panel_stats_json(api);
        if (o == NULL) {
            return MHD_NO;
        }
        return send_json(api, conn, MHD_HTTP_OK, o);
    }
    if (strcmp(url, "/api/users") == 0) {
        json_object *o = panel_users_json(api);
        if (o == NULL) {
            return MHD_NO;
        }
        return send_json(api, conn, MHD_HTTP_OK, o);
    }
    if (strcmp(url, "/api/blocks") == 0) {
        if (api->pool_count == 0) {
            return MHD_NO;
        }
        return send_json(api, conn, MHD_HTTP_OK, blocks_array_json(&api->pools[0]));
    }
    if (strcmp(url, "/api/pool") == 0) {
        json_object *o;
        if (api->pool_count == 0) {
            return MHD_NO;
        }
        o = panel_pool_json(&api->pools[0]);
        if (o == NULL) {
            return MHD_NO;
        }
        return send_json(api, conn, MHD_HTTP_OK, o);
    }
    if (strcmp(url, "/metrics") == 0) {
        return handle_metrics(api, conn);
    }
    if (strcmp(url, "/live") == 0) {
        json_object *o = json_object_new_object();
        json_object_object_add(o, "status", json_new_string("ok"));
        return send_json(api, conn, MHD_HTTP_OK, o);
    }
    if (strcmp(url, "/health") == 0 || strcmp(url, "/ready") == 0) {
        json_object *o = json_object_new_object();
        json_object *reasons = json_object_new_array();
        int degraded = 0;

        pool_readiness(api, reasons, &degraded);
        json_object_object_add(o, "status",
                               json_new_string(degraded ? "degraded" : "ok"));
        json_object_object_add(o, "version", json_new_string("V2"));
        json_object_object_add(o, "poolsOnline",
                               json_object_new_int64((int64_t)api->pool_count));
        json_object_object_add(o, "reasons", reasons);
        return send_json(api, conn,
                         degraded ? MHD_HTTP_SERVICE_UNAVAILABLE : MHD_HTTP_OK, o);
    }
    return -1;
}

static const char *mime_for(const char *path)
{
    const char *ext = strrchr(path, '.');

    if (ext == NULL) {
        return "application/octet-stream";
    }
    if (strcmp(ext, ".html") == 0) {
        return "text/html";
    }
    if (strcmp(ext, ".css") == 0) {
        return "text/css";
    }
    if (strcmp(ext, ".js") == 0) {
        return "application/javascript";
    }
    if (strcmp(ext, ".json") == 0) {
        return "application/json";
    }
    if (strcmp(ext, ".png") == 0) {
        return "image/png";
    }
    if (strcmp(ext, ".svg") == 0) {
        return "image/svg+xml";
    }
    return "application/octet-stream";
}

static int has_dotdot(const char *path)
{
    const char *p = path;

    while ((p = strstr(p, "..")) != NULL) {
        int start_ok = (p == path) || p[-1] == '/';
        int end_ok = p[2] == '\0' || p[2] == '/';
        if (start_ok && end_ok) {
            return 1;
        }
        p += 2;
    }
    return 0;
}

static int serve_file(struct sp_api *api, struct MHD_Connection *conn, const char *url)
{
    char rel[SP_MAX_PATH];
    char path[SP_MAX_PATH * 2];
    const char *p = url;
    int fd;
    struct stat st;
    char *buf;
    size_t size;
    size_t off = 0;
    struct MHD_Response *resp;

    if (strcmp(url, "/") == 0) {
        p = "/dashboard.html";
    }
    if (has_dotdot(p) || strchr(p, '\\') != NULL) {
        return -1;
    }
    while (*p == '/') {
        p++;
    }
    snprintf(rel, sizeof(rel), "%s", p);
    if (rel[0] == '\0') {
        snprintf(rel, sizeof(rel), "dashboard.html");
    }
    if (api->dashboard_dir[0] == '\0') {
        return -1;
    }
    if (snprintf(path, sizeof(path), "%s/%s", api->dashboard_dir, rel) >=
        (int)sizeof(path)) {
        return -1;
    }
    /* O_NOFOLLOW: a symlink inside dashboard_dir must not escape it. */
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > 8 * 1024 * 1024) {
        close(fd);
        return -1;
    }
    size = (size_t)st.st_size;
    buf = malloc(size);
    if (buf == NULL) {
        close(fd);
        return -1;
    }
    while (off < size) {
        ssize_t n = read(fd, buf + off, size - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        off += (size_t)n;
    }
    close(fd);
    if (off != size) {
        free(buf);
        return -1;
    }
    resp = MHD_create_response_from_buffer(size, buf, MHD_RESPMEM_MUST_FREE);
    if (resp == NULL) {
        free(buf);
        return -1;
    }
    MHD_add_response_header(resp, "Content-Type", mime_for(rel));
    MHD_add_response_header(resp, "X-Content-Type-Options", "nosniff");
    {
        int rc = MHD_queue_response(conn, MHD_HTTP_OK, resp);
        MHD_destroy_response(resp);
        return rc;
    }
}

static int token_ok(struct sp_api *api, struct MHD_Connection *conn)
{
    const char *want = api->cfg->global.api_token;
    const char *auth;
    const char *key;

    if (want[0] == '\0') {
        return 1;
    }
    key = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "X-API-Key");
    if (key != NULL && strlen(key) == strlen(want) &&
        CRYPTO_memcmp(key, want, strlen(want)) == 0) {
        return 1;
    }
    auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    if (auth != NULL && strncmp(auth, "Bearer ", 7) == 0) {
        const char *tok = auth + 7;
        if (strlen(tok) == strlen(want) &&
            CRYPTO_memcmp(tok, want, strlen(want)) == 0) {
            return 1;
        }
    }
    return 0;
}

static enum MHD_Result answer(void *cls, struct MHD_Connection *conn, const char *url,
                              const char *method, const char *version,
                              const char *upload_data, size_t *upload_data_size,
                              void **con_cls)
{
    struct sp_api *api = cls;
    int rc;

    (void)version;
    (void)upload_data;
    (void)upload_data_size;
    (void)con_cls;

    if (strcmp(method, "GET") != 0 && strcmp(method, "OPTIONS") != 0) {
        return MHD_NO;
    }
    /* CORS preflight carries no credentials by design (browsers never send
     * Authorization/X-API-Key on OPTIONS), so it must be answered before the
     * token check or a token-protected API is unusable from a browser. */
    if (strcmp(method, "OPTIONS") == 0) {
        struct MHD_Response *resp =
            MHD_create_response_from_buffer(0, NULL, MHD_RESPMEM_PERSISTENT);
        if (resp == NULL) {
            return MHD_NO;
        }
        if (api->cfg->global.api_cors_origin[0] != '\0') {
            MHD_add_response_header(resp, "Access-Control-Allow-Origin",
                                    api->cfg->global.api_cors_origin);
        }
        MHD_add_response_header(resp, "Access-Control-Allow-Methods", "GET, OPTIONS");
        MHD_add_response_header(resp, "Access-Control-Allow-Headers",
                                "Content-Type, Authorization, X-API-Key");
        rc = MHD_queue_response(conn, MHD_HTTP_NO_CONTENT, resp);
        MHD_destroy_response(resp);
        return (enum MHD_Result)rc;
    }
    if (strncmp(url, "/api", 4) == 0 && (url[4] == '\0' || url[4] == '/') &&
        !token_ok(api, conn)) {
        json_object *o = json_object_new_object();
        if (o == NULL) {
            return MHD_NO;
        }
        json_object_object_add(o, "error", json_new_string("unauthorized"));
        rc = send_json(api, conn, MHD_HTTP_UNAUTHORIZED, o);
        return (enum MHD_Result)rc;
    }

    rc = handle_pools(api, conn, url);
    if (rc >= 0) {
        return (enum MHD_Result)rc;
    }
    rc = serve_file(api, conn, url);
    if (rc >= 0) {
        return (enum MHD_Result)rc;
    }
    return (enum MHD_Result)not_found(api, conn);
}

int sp_api_start(struct sp_api **out, struct sp_config *cfg, struct sp_pool *pools,
                 size_t pool_count, struct sp_logger *log, char *err, size_t errcap)
{
    struct sp_api *api;
    unsigned int flags = MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_ERROR_LOG;
    struct sockaddr_in addr;
    int have_addr = 0;

    if (out == NULL || cfg == NULL) {
        return -1;
    }
    *out = NULL;
    if (!cfg->global.api_enabled) {
        return 0;
    }
    api = calloc(1, sizeof(*api));
    if (api == NULL) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    api->cfg = cfg;
    api->pools = pools;
    api->pool_count = pool_count;
    api->log = log;
    snprintf(api->dashboard_dir, sizeof(api->dashboard_dir), "%s",
             cfg->global.dashboard_dir);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg->global.api_port);
    if (cfg->global.api_bind[0] == '\0') {
        snprintf(err, errcap,
                 "api_bind_address is empty (set an IPv4 literal, e.g. 127.0.0.1)");
        free(api);
        return -1;
    }
    if (inet_pton(AF_INET, cfg->global.api_bind, &addr.sin_addr) != 1) {
        snprintf(err, errcap,
                 "api_bind_address '%s' is not an IPv4 address "
                 "(use 0.0.0.0 to bind all interfaces)",
                 cfg->global.api_bind);
        free(api);
        return -1;
    }
    have_addr = 1;

    if (have_addr) {
        api->daemon = MHD_start_daemon(flags, cfg->global.api_port, NULL, NULL, &answer,
                                      api, MHD_OPTION_SOCK_ADDR, &addr,
                                      MHD_OPTION_THREAD_POOL_SIZE, SP_API_THREADS,
                                      MHD_OPTION_END);
    } else {
        api->daemon = MHD_start_daemon(flags, cfg->global.api_port, NULL, NULL, &answer,
                                      api, MHD_OPTION_THREAD_POOL_SIZE, SP_API_THREADS,
                                      MHD_OPTION_END);
    }
    if (api->daemon == NULL) {
        snprintf(err, errcap, "cannot start HTTP API on port %u",
                 (unsigned)cfg->global.api_port);
        free(api);
        return -1;
    }
    SP_LOGI(log, "HTTP API listening on %s:%u%s", cfg->global.api_bind,
            (unsigned)cfg->global.api_port,
            cfg->global.api_token[0] != '\0' ? " (token auth)" : "");
    *out = api;
    return 0;
}

void sp_api_stop(struct sp_api *api)
{
    if (api == NULL) {
        return;
    }
    if (api->daemon != NULL) {
        MHD_stop_daemon(api->daemon);
    }
    free(api);
}
