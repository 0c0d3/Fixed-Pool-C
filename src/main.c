#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "config.h"
#include "db.h"
#include "job.h"
#include "log.h"
#include "stratum.h"
#include "sv2.h"
#include "timing.h"
#include "zmq_sub.h"

#define SP_VERSION "0.1.0-milestone1"

static volatile sig_atomic_t g_stop = 0;

/* Minimal sd_notify without libsystemd: READY/WATCHDOG/STOPPING to the
 * datagram socket systemd passes in $NOTIFY_SOCKET. */
static int g_notify_fd = -1;
static struct sockaddr_un g_notify_addr;
static socklen_t g_notify_len;

static void notify_init(void)
{
    const char *sock = getenv("NOTIFY_SOCKET");

    if (sock == NULL || sock[0] == '\0') {
        return;
    }
    g_notify_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (g_notify_fd < 0) {
        return;
    }
    memset(&g_notify_addr, 0, sizeof(g_notify_addr));
    g_notify_addr.sun_family = AF_UNIX;
    if (sock[0] == '@') {
        g_notify_addr.sun_path[0] = '\0';
        snprintf(g_notify_addr.sun_path + 1, sizeof(g_notify_addr.sun_path) - 1,
                 "%s", sock + 1);
    } else {
        snprintf(g_notify_addr.sun_path, sizeof(g_notify_addr.sun_path), "%s",
                 sock);
    }
    g_notify_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                               strlen(g_notify_addr.sun_path) + 1);
}

static void notify_systemd(const char *msg)
{
    if (g_notify_fd < 0) {
        return;
    }
    (void)sendto(g_notify_fd, msg, strlen(msg), MSG_NOSIGNAL,
                 (struct sockaddr *)&g_notify_addr, g_notify_len);
}

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void usage(const char *argv0)
{
    printf("usage: %s -config <file>\n"
           "       %s --check-config <file>\n"
           "       %s --fuzz [iterations] [--seed N]\n"
           "       %s --version\n",
           argv0, argv0, argv0, argv0);
}

static int run_fuzz(unsigned iterations, uint64_t seed)
{
    struct sp_config *cfg = calloc(1, sizeof(*cfg));
    struct sp_pool *pool = calloc(1, sizeof(*pool));
    struct sp_logger log;
    char err[256];
    int rc;

    if (cfg == NULL || pool == NULL) {
        free(cfg);
        free(pool);
        return 2;
    }
    sp_config_test_defaults(cfg);
    if (sp_logger_init(&log, SP_LOG_WARN, 0) != 0) {
        free(cfg);
        free(pool);
        return 2;
    }
    if (sp_pool_init(pool, cfg, &cfg->coins[0], &log, NULL, err, sizeof(err)) != 0) {
        fprintf(stderr, "fuzz init failed: %s\n", err);
        sp_logger_destroy(&log);
        free(cfg);
        free(pool);
        return 2;
    }
    rc = sp_stratum_fuzz(pool, iterations, seed);
    if (rc == 0) {
        rc = sp_sv2_fuzz(iterations, seed ^ 0x5a5a5a5aULL);
    }
    sp_pool_destroy(pool);
    sp_logger_destroy(&log);
    free(pool);
    free(cfg);
    if (rc == 0) {
        printf("fuzz iterations=%u crashes=0 seed=%llu\n", iterations,
               (unsigned long long)seed);
        fflush(stdout);
    }
    return rc == 0 ? 0 : 1;
}

/* One of these is shared by every ZMQ subscription of a pool (a coin can have
 * several nodes). The debounce matters with more than one node: the same block
 * arrives once per subscribed node and each notification would otherwise run a
 * full getblocktemplate. The first notification wins; a second block inside
 * the window is covered by the refresh already in flight or by the periodic
 * poll. */
struct zmq_watch {
    struct sp_pool *pool;
    _Atomic long long last_refresh_ms;
};

static long long monotonic_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#define SP_ZMQ_REFRESH_DEBOUNCE_MS 1000

static void zmq_block_cb(void *arg)
{
    struct zmq_watch *watch = arg;
    struct sp_pool *pool = watch->pool;
    long long now = monotonic_ms();
    long long last = atomic_load_explicit(&watch->last_refresh_ms,
                                          memory_order_relaxed);

    if (last != 0 && now - last < SP_ZMQ_REFRESH_DEBOUNCE_MS) {
        SP_LOGD(pool->log,
                "zmq hashblock coin=%s: refresh already triggered %lldms ago, coalesced",
                pool->coin->symbol, now - last);
        return;
    }
    if (!atomic_compare_exchange_strong_explicit(&watch->last_refresh_ms, &last, now,
                                                memory_order_relaxed,
                                                memory_order_relaxed)) {
        SP_LOGD(pool->log, "zmq hashblock coin=%s: concurrent refresh, coalesced",
                pool->coin->symbol);
        return;
    }
    SP_LOGI(pool->log, "zmq hashblock received coin=%s, refreshing job",
            pool->coin->symbol);
    (void)sp_pool_refresh_job(pool);
}

static int run_server(const char *config_path, int check_only)
{
    struct sp_config *cfg = NULL;
    struct sp_logger log;
    struct sp_db *db = NULL;
    struct sp_pool *pools = NULL;
    struct sp_zmq_sub *zmqs = NULL;
    struct sp_api *api = NULL;
    struct zmq_watch *watches = NULL;
    size_t pool_count = 0;
    size_t zmq_count = 0;
    char err[512];
    int rc = 1;
    int log_ready = 0;

    cfg = calloc(1, sizeof(*cfg));
    if (cfg == NULL) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }
    if (sp_config_load(cfg, config_path, err, sizeof(err)) != 0) {
        fprintf(stderr, "config error: %s\n", err);
        free(cfg);
        return 1;
    }
    if (check_only) {
        printf("config OK: %zu coin(s) defined\n", cfg->coin_count);
        free(cfg);
        return 0;
    }
    if (sp_logger_init(&log, cfg->global.log_level, cfg->global.log_format_json) != 0) {
        fprintf(stderr, "logger init failed\n");
        free(cfg);
        return 2;
    }
    log_ready = 1;

    /* Ignore SIGPIPE before any thread can write to a closed peer: TLS
     * (SSL_write) and libpq do not pass MSG_NOSIGNAL, and a broken pipe must
     * not terminate the pool. Installing it after the listeners start leaves
     * a window where a fast client disconnect can kill the process. */
    signal(SIGPIPE, SIG_IGN);
    notify_init();

    if (sp_db_open(&db, &cfg->db, &log, err, sizeof(err)) < 0) {
        SP_LOGW(&log, "database disabled: %s", err);
        db = NULL;
    }

    pools = calloc(cfg->coin_count > 0 ? cfg->coin_count : 1, sizeof(*pools));
    watches = calloc(cfg->coin_count > 0 ? cfg->coin_count : 1, sizeof(*watches));
    zmqs = calloc((cfg->coin_count > 0 ? cfg->coin_count : 1) * SP_MAX_NODES,
                  sizeof(*zmqs));
    if (pools == NULL || watches == NULL || zmqs == NULL) {
        SP_LOGE(&log, "out of memory");
        goto cleanup;
    }
    for (size_t i = 0; i < (cfg->coin_count > 0 ? cfg->coin_count : 1); i++) {
        atomic_init(&watches[i].last_refresh_ms, 0);
    }

    for (size_t i = 0; i < cfg->coin_count; i++) {
        struct sp_coin *coin = &cfg->coins[i];
        if (!coin->enabled) {
            continue;
        }
        if (sp_pool_init(&pools[pool_count], cfg, coin, &log, db, err, sizeof(err)) != 0) {
            SP_LOGE(&log, "pool init failed coin=%s: %s", coin->symbol, err);
            goto cleanup;
        }
        if (sp_pool_start(&pools[pool_count], err, sizeof(err)) != 0) {
            SP_LOGE(&log, "pool start failed coin=%s: %s", coin->symbol, err);
            (void)sp_pool_stop(&pools[pool_count]);
            sp_pool_destroy(&pools[pool_count]);
            goto cleanup;
        }
        if (coin->node_count > 0) {
            watches[pool_count].pool = &pools[pool_count];
            for (size_t k = 0; k < coin->node_count; k++) {
                if (!coin->nodes[k].zmq_enabled ||
                    coin->nodes[k].zmq_endpoint[0] == '\0') {
                    continue;
                }
                if (sp_zmq_start(&zmqs[zmq_count], coin->nodes[k].zmq_endpoint,
                                 zmq_block_cb, &watches[pool_count], &log) == 0) {
                    zmq_count++;
                } else {
                    SP_LOGW(&log, "zmq start failed coin=%s node=%s", coin->symbol,
                            coin->nodes[k].id);
                }
            }
        }
        pool_count++;
    }
    if (pool_count == 0) {
        SP_LOGE(&log, "no coin pool started");
        goto cleanup;
    }

    if (sp_api_start(&api, cfg, pools, pool_count, &log, err, sizeof(err)) != 0) {
        SP_LOGE(&log, "API start failed: %s", err);
        goto cleanup;
    }
    notify_systemd("READY=1");

    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGINT, &sa, NULL);
        (void)sigaction(SIGTERM, &sa, NULL);
    }

    SP_LOGI(&log, "spiral-pool-c %s running (%zu pool(s))", SP_VERSION, pool_count);
    {
        time_t last_stats = time(NULL);
        time_t last_reconcile = time(NULL);
        time_t last_broadcast[SP_MAX_COINS] = {0};
        time_t last_attempt[SP_MAX_COINS] = {0};
        time_t last_rebalance = time(NULL);
        while (!g_stop) {
            sleep(1);
            notify_systemd("WATCHDOG=1");
            {
                time_t now = time(NULL);
                for (size_t i = 0; i < pool_count && i < SP_MAX_COINS; i++) {
                    struct sp_pool *pool = &pools[i];
                    struct sp_job j;
                    int have = sp_job_manager_snapshot(&pool->job, &j) == 0;
                    int failures;
                    if (pool->test_mode) {
                        /* Rebroadcast keeps the notify/broadcast path exercised
                         * in test mode (used by the TSan stress run). */
                        if (have && now - last_broadcast[i] >=
                                        pool->coin->job_rebroadcast_s) {
                            sp_pool_broadcast_job(pool, 0);
                            last_broadcast[i] = now;
                        }
                        continue;
                    }
                    failures = __atomic_load_n(&pool->gbt_failures, __ATOMIC_RELAXED);
                    {
                        int due = !have ||
                                  now - j.created >= pool->coin->job_rebroadcast_s;
                        if (failures > 0) {
                            int backoff = 5 * failures;
                            if (backoff > 60) {
                                backoff = 60;
                            }
                            due = now - last_attempt[i] >= backoff;
                        }
                        if (due) {
                            last_attempt[i] = now;
                            (void)sp_pool_refresh_job(pool);
                        }
                    }
                    /* Watchdog: keep serving/telling the truth when the node
                     * stops producing templates. Sessions are not killed (a
                     * transient node restart must not disconnect miners), but
                     * the pool is marked stale and /health reports it. */
                    if (have && now - j.created > 120) {
                        if (__atomic_exchange_n(&pool->job_stale, 1,
                                                __ATOMIC_RELAXED) == 0) {
                            SP_LOGE(&log,
                                    "watchdog: job for %s is %llds old; shares may be on a stale prevhash",
                                    pool->coin->symbol, (long long)(now - j.created));
                        }
                    } else {
                        __atomic_store_n(&pool->job_stale, 0, __ATOMIC_RELAXED);
                    }
                }
                if (now - last_rebalance >= 60) {
                    last_rebalance = now;
                    for (size_t i = 0; i < pool_count; i++) {
                        sp_pool_node_rebalance(&pools[i]);
                    }
                }
                if (db != NULL && now - last_stats >= 60) {
                    last_stats = now;
                    for (size_t i = 0; i < pool_count; i++) {
                        struct sp_pool_stats st;
                        struct sp_node_info ni;
                        double hashrate;
                        double sps;

                        sp_pool_stats_get(&pools[i], &st);
                        sp_pool_node_info(&pools[i], &ni);
                        sp_pool_stats_hashrate(&st, &hashrate, &sps);
                        (void)sp_db_record_poolstats(
                            db, pools[i].coin->pool_id, (int)st.workers,
                            ni.connections, hashrate, sps,
                            st.network_difficulty, st.height);
                    }
                }
                /* PR-01 reconciliation: persist the confirmed/orphaned state of
                 * recent block rows (the API used to recompute it on every
                 * request and never write it back). Bounded to 20 rows per pool
                 * every 5 minutes so a slow node cannot stall the loop. */
                if (db != NULL && now - last_reconcile >= 300) {
                    last_reconcile = now;
                    for (size_t i = 0; i < pool_count; i++) {
                        struct sp_pool *pool = &pools[i];
                        struct sp_db_block rows[20];
                        struct sp_rpc_client rpc;
                        struct sp_node_info ni;
                        uint64_t total = 0;
                        int n;

                        if (pool->db == NULL) {
                            continue;
                        }
                        n = sp_db_recent_blocks(pool->db, pool->coin->pool_id, 20,
                                                rows, 20, &total);
                        if (n <= 0) {
                            continue;
                        }
                        sp_pool_rpc_copy(pool, &rpc);
                        if (rpc.host[0] == '\0') {
                            continue;
                        }
                        sp_pool_node_info(pool, &ni);
                        for (int k = 0; k < n; k++) {
                            char params[48];
                            char rerr[160];
                            struct json_object *res;
                            const char *node_hash;
                            const char *next = NULL;

                            if (rows[k].height == 0 ||
                                (strcasecmp(rows[k].status, "pending") != 0 &&
                                 strcasecmp(rows[k].status, "submitted") != 0)) {
                                continue;
                            }
                            snprintf(params, sizeof(params), "[%llu]",
                                     (unsigned long long)rows[k].height);
                            res = sp_rpc_call(&rpc, "getblockhash", params, rerr,
                                              sizeof(rerr));
                            if (res == NULL) {
                                continue;
                            }
                            node_hash = json_object_get_string(res);
                            if (node_hash != NULL) {
                                if (strcasecmp(node_hash, rows[k].hash) == 0) {
                                    next = "confirmed";
                                } else if (ni.blocks >= rows[k].height) {
                                    next = "orphaned";
                                }
                            }
                            json_object_put(res);
                            if (next != NULL &&
                                strcasecmp(next, rows[k].status) != 0) {
                                (void)sp_db_update_block_status(
                                    pool->db, pool->coin->pool_id, rows[k].hash,
                                    next);
                            }
                        }
                    }
                }
            }
        }
    }
    SP_LOGI(&log, "shutdown requested");
    notify_systemd("STOPPING=1");
    rc = 0;

cleanup:
    if (api != NULL) {
        sp_api_stop(api);
    }
    for (size_t i = 0; i < zmq_count; i++) {
        sp_zmq_stop(&zmqs[i]);
    }
    {
        int drained = 1;
        for (size_t i = 0; i < pool_count; i++) {
            if (!sp_pool_stop(&pools[i])) {
                drained = 0;
            }
        }
        for (size_t i = 0; i < pool_count; i++) {
            sp_pool_destroy(&pools[i]);
        }
        if (!drained) {
            /* Session threads outlived shutdown: do not free shared state
             * (DB, logger, pools) under them; the process exits now. */
            if (log_ready) {
                SP_LOGE(&log, "sessions did not drain; exiting without freeing state");
            }
            sp_config_wipe_secrets(cfg);
            _exit(rc);
        }
    }
    if (db != NULL) {
        sp_db_close(db);
    }
    if (log_ready) {
        sp_logger_destroy(&log);
    }
    sp_config_wipe_secrets(cfg);
    free(zmqs);
    free(watches);
    free(pools);
    free(cfg);
    return rc;
}

int main(int argc, char **argv)
{
    const char *config_path = NULL;
    unsigned fuzz_iterations = 0;
    uint64_t seed = 1;
    int fuzz = 0;
    int check_only = 0;

    sp_tm_init();

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-config") == 0 || strcmp(argv[i], "--config") == 0) {
            if (i + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            config_path = argv[++i];
        } else if (strcmp(argv[i], "--check-config") == 0) {
            check_only = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                config_path = argv[++i];
            }
        } else if (strcmp(argv[i], "--fuzz") == 0) {
            fuzz = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                char *end = NULL;
                unsigned long v = strtoul(argv[i + 1], &end, 10);
                if (end != argv[i + 1] && *end == '\0' && v <= 10000000UL) {
                    fuzz_iterations = (unsigned)v;
                    i++;
                }
            }
        } else if (strcmp(argv[i], "--seed") == 0) {
            if (i + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            seed = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("spiral-pool-c %s\n", SP_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    if (fuzz) {
        if (fuzz_iterations == 0) {
            fuzz_iterations = 100000;
        }
        return run_fuzz(fuzz_iterations, seed);
    }
    if (config_path == NULL) {
        config_path = "config/config.yaml";
    }
    return run_server(config_path, check_only);
}
