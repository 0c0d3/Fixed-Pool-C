#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config.h"
#include "db.h"
#include "log.h"

static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    struct sp_db_config cfg;
    struct sp_logger log;
    struct sp_db *db = NULL;
    char err[256];
    int rc = 0;
    int opened;
    int async = 0;
    int shares = 2;
    double session_ms;

    if (argc < 5 || argc > 8) {
        fprintf(stderr, "usage: db_test <host> <port> <user> <database> "
                        "[sslmode] [async] [shares]\n");
        return 2;
    }
    if (argc >= 7) {
        async = atoi(argv[6]) != 0;
    }
    if (argc >= 8) {
        shares = atoi(argv[7]);
        if (shares < 0) {
            shares = 0;
        }
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = 1;
    snprintf(cfg.host, sizeof(cfg.host), "%s", argv[1]);
    cfg.port = (uint16_t)atoi(argv[2]);
    snprintf(cfg.user, sizeof(cfg.user), "%s", argv[3]);
    snprintf(cfg.database, sizeof(cfg.database), "%s", argv[4]);
    snprintf(cfg.sslmode, sizeof(cfg.sslmode), "%s", argc >= 6 ? argv[5] : "disable");
    cfg.statement_timeout_ms = 5000;
    cfg.max_connections = 2;
    cfg.async = async;
    cfg.queue_size = 4096;
    cfg.batch_size = 128;
    cfg.batch_ms = 5;

    if (sp_logger_init(&log, SP_LOG_INFO, 0) != 0) {
        return 2;
    }
    opened = sp_db_open(&db, &cfg, &log, err, sizeof(err));
    if (opened != 1) {
        fprintf(stderr, "db open failed: %s\n", err);
        sp_logger_destroy(&log);
        return 1;
    }

    /* Critical rows first: a block is always synchronous. */
    rc |= sp_db_record_block(db, "xec_test", "XEC", 100, 0.0000000004, "miner1",
                             "pending", 12.5, "ab");
    rc |= sp_db_upsert_miner(db, "xec_test", "miner1");
    rc |= sp_db_upsert_miner(db, "xec_test", "miner1");
    rc |= sp_db_record_poolstats(db, "xec_test", 1, 1000.0, 0.5, 0.0000000004, 100);

    {
        double t0 = now_ms();
        for (int i = 0; i < shares; i++) {
            /* Two pools in async mode exercise the per-pool grouping of the
             * multi-row INSERT in one batch. */
            const char *pool = (async && (i % 2)) ? "xec2_test" : "xec_test";

            rc |= sp_db_record_share(db, pool, "XEC", 100 + (uint64_t)i, 1.5,
                                     2.5, 0.0000000004, "miner1",
                                     (i % 2) ? "worker1" : "worker2", "test/1.0",
                                     "127.0.0.1", "stratum", "00ff");
        }
        session_ms = now_ms() - t0;
    }
    if (async) {
        struct sp_db_metrics m;
        double t0 = now_ms();
        int frc = sp_db_flush(db);
        double drain_ms = now_ms() - t0;

        sp_db_metrics_get(db, &m);
        printf("db_test: async shares=%d session_ms=%.2f drain_ms=%.2f "
               "persisted=%llu dropped=%llu failed=%llu batches=%llu "
               "max_batch=%llu pending=%llu\n",
               shares, session_ms, drain_ms,
               (unsigned long long)m.written,
               (unsigned long long)m.dropped,
               (unsigned long long)m.failed,
               (unsigned long long)m.batches,
               (unsigned long long)m.max_batch,
               (unsigned long long)m.pending);
        if (frc != 0 || m.dropped != 0 || m.failed != 0 ||
            m.written < (uint64_t)shares) {
            fprintf(stderr, "db_test: async flush check failed\n");
            rc |= 1;
        }
        /* Leave a tail queued on purpose: sp_db_close must drain it. */
        for (int i = 0; i < 50; i++) {
            const char *pool = (i % 2) ? "xec2_test" : "xec_test";

            if (sp_db_record_share(db, pool, "XEC", 5000 + (uint64_t)i, 1.5,
                                   2.5, 0.0000000004, "miner1",
                                   (i % 2) ? "worker1" : "worker2", "test/1.0",
                                   "127.0.0.1", "stratum", "00fe") != 0) {
                fprintf(stderr, "db_test: tail enqueue failed\n");
                rc |= 1;
            }
        }
    } else {
        printf("db_test: sync shares=%d session_ms=%.2f rate=%.0f shares/s\n",
               shares, session_ms,
               session_ms > 0.0 ? (double)shares * 1000.0 / session_ms : 0.0);
    }

    {
        struct sp_db_block blocks[8];
        uint64_t total = 0;
        int n = sp_db_recent_blocks(db, "xec_test", 8, blocks, 8, &total);
        if (n < 1 || total < 1) {
            fprintf(stderr, "db_test: recent blocks query failed\n");
            rc |= 1;
        } else {
            printf("db_test: recent block height=%llu status=%s total=%llu\n",
                   (unsigned long long)blocks[0].height, blocks[0].status,
                   (unsigned long long)total);
        }
        if (sp_db_recent_blocks(db, "invalid-pool-id!", 8, blocks, 8, &total) != -1) {
            fprintf(stderr, "db_test: invalid pool id was not rejected\n");
            rc |= 1;
        }
    }

    sp_db_close(db);
    sp_logger_destroy(&log);
    if (rc != 0) {
        fprintf(stderr, "db_test: FAILED\n");
        return 1;
    }
    printf("db_test: OK\n");
    return 0;
}
