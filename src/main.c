#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "config.h"
#include "db.h"
#include "job.h"
#include "log.h"
#include "stratum.h"
#include "sv2.h"
#include "zmq_sub.h"

#define SP_VERSION "0.1.0-milestone1"

static volatile sig_atomic_t g_stop = 0;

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

static void zmq_block_cb(void *arg)
{
    struct sp_pool *pool = arg;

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

    if (sp_db_open(&db, &cfg->db, &log, err, sizeof(err)) < 0) {
        SP_LOGW(&log, "database disabled: %s", err);
        db = NULL;
    }

    pools = calloc(cfg->coin_count, sizeof(*pools));
    zmqs = calloc(cfg->coin_count, sizeof(*zmqs));
    if (pools == NULL || zmqs == NULL) {
        SP_LOGE(&log, "out of memory");
        goto cleanup;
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
        if (coin->node_count > 0 && coin->nodes[0].zmq_enabled &&
            coin->nodes[0].zmq_endpoint[0] != '\0') {
            if (sp_zmq_start(&zmqs[zmq_count], coin->nodes[0].zmq_endpoint,
                             zmq_block_cb, &pools[pool_count], &log) == 0) {
                zmq_count++;
            } else {
                SP_LOGW(&log, "zmq start failed coin=%s", coin->symbol);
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
        time_t last_broadcast[SP_MAX_COINS] = {0};
        while (!g_stop) {
            sleep(1);
            {
                time_t now = time(NULL);
                for (size_t i = 0; i < pool_count && i < SP_MAX_COINS; i++) {
                    struct sp_pool *pool = &pools[i];
                    struct sp_job j;
                    int have = sp_job_manager_snapshot(&pool->job, &j) == 0;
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
                    if (pool->rpc_ok &&
                        (!have || now - j.created >= pool->coin->job_rebroadcast_s)) {
                        (void)sp_pool_refresh_job(pool);
                    }
                }
                if (db != NULL && now - last_stats >= 60) {
                    last_stats = now;
                    for (size_t i = 0; i < pool_count; i++) {
                        struct sp_pool_stats st;
                        sp_pool_stats_get(&pools[i], &st);
                        double elapsed = (double)(now - st.started);
                        double sps;
                        double diff;
                        if (elapsed < 1.0) {
                            elapsed = 1.0;
                        }
                        sps = (double)(st.accepted + st.rejected) / elapsed;
                        /* Same estimate the HTTP API reports: shares/s times
                         * the share difficulty in hash units. best_difficulty
                         * is a share difficulty, not a hashrate. */
                        diff = pools[i].coin->initial_difficulty > 0
                                   ? pools[i].coin->initial_difficulty
                                   : 1.0;
                        (void)sp_db_record_poolstats(
                            db, pools[i].coin->pool_id, (int)st.connections,
                            sps * diff * 4294967296.0, sps,
                            st.network_difficulty, st.height);
                    }
                }
            }
        }
    }
    SP_LOGI(&log, "shutdown requested");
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
