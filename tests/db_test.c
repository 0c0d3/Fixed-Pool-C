#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libpq-fe.h>

#include "config.h"
#include "db.h"
#include "log.h"

#define MAX_STRESS_THREADS 64

struct prod_ctx {
    struct sp_db *db;
    int ops;
    uint64_t base;
    int *running; /* atomic: decremented when the producer is done */
};

static void *producer_main(void *arg)
{
    struct prod_ctx *p = arg;

    for (int i = 0; i < p->ops; i++) {
        const char *pool = (i % 2) ? "xec2_thr_test" : "xec_thr_test";
        (void)sp_db_record_share(p->db, pool, "XEC", p->base + (uint64_t)i, 1.5,
                                 2.5, 0.0000000004, "miner1",
                                 (i % 2) ? "worker1" : "worker2", "test/1.0",
                                 "127.0.0.1", "stratum", "00fd");
    }
    __atomic_sub_fetch(p->running, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Holds a table lock for hold_ms, then rolls back. Used to make one INSERT
 * slow (but not stuck) while sp_db_flush watches it. */
struct lock_ctx {
    PGconn *conn;
    int hold_ms;
};

static void *lock_releaser(void *arg)
{
    struct lock_ctx *l = arg;
    struct timespec ts = {.tv_sec = l->hold_ms / 1000,
                          .tv_nsec = (long)(l->hold_ms % 1000) * 1000000L};
    PGresult *res;

    nanosleep(&ts, NULL);
    res = PQexec(l->conn, "ROLLBACK");
    PQclear(res);
    PQfinish(l->conn);
    return NULL;
}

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
    int threads = 0;
    int stmt_ms = 5000;
    int hold_ms = 0;
    double session_ms;
    const char *threads_env = getenv("DBTEST_THREADS");

    if (argc < 5 || argc > 10) {
        fprintf(stderr, "usage: db_test <host> <port> <user> <database> "
                        "[sslmode] [async] [shares] [stmt_timeout_ms] [hold_lock_ms]\n");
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
    if (threads_env != NULL) {
        threads = atoi(threads_env);
        if (threads < 0) {
            threads = 0;
        }
        if (threads > MAX_STRESS_THREADS) {
            threads = MAX_STRESS_THREADS;
        }
    }
    if (argc >= 9) {
        stmt_ms = atoi(argv[8]);
        if (stmt_ms < 100) {
            stmt_ms = 100;
        }
    }
    if (argc >= 10) {
        hold_ms = atoi(argv[9]);
        if (hold_ms < 0) {
            hold_ms = 0;
        }
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = 1;
    snprintf(cfg.host, sizeof(cfg.host), "%s", argv[1]);
    cfg.port = (uint16_t)atoi(argv[2]);
    snprintf(cfg.user, sizeof(cfg.user), "%s", argv[3]);
    snprintf(cfg.database, sizeof(cfg.database), "%s", argv[4]);
    snprintf(cfg.sslmode, sizeof(cfg.sslmode), "%s", argc >= 6 ? argv[5] : "disable");
    cfg.statement_timeout_ms = stmt_ms;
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
    rc |= sp_db_record_poolstats(db, "xec_test", 1, 3, 1000.0, 0.5, 0.0000000004, 100);
    /* Blocks table without the coin column: the second write must not probe
     * the missing column again (the cache remembers it is absent). */
    rc |= sp_db_record_block(db, "xec_nocoin_test", "XEC", 200, 0.5, "miner1",
                             "pending", 0.0, "cd");
    rc |= sp_db_record_block(db, "xec_nocoin_test", "XEC", 201, 0.5, "miner1",
                             "pending", 0.0, "ce");

    /* Optional: hold a lock on the shares table for hold_ms so the next
     * INSERT is slow but alive; sp_db_flush must wait for it, not abandon. */
    pthread_t lock_thread;
    int have_lock = 0;
    struct lock_ctx lctx;

    if (hold_ms > 0) {
        char portstr[8];
        PGconn *lc;
        PGresult *lres;

        snprintf(portstr, sizeof(portstr), "%u", (unsigned)cfg.port);
        lc = PQsetdbLogin(cfg.host, portstr, NULL, NULL, cfg.database, cfg.user, "");
        if (lc == NULL || PQstatus(lc) != CONNECTION_OK) {
            fprintf(stderr, "db_test: cannot open the lock connection\n");
            if (lc != NULL) {
                PQfinish(lc);
            }
            rc |= 1;
        } else {
            lres = PQexec(lc, "BEGIN; LOCK TABLE shares_xec_test IN ACCESS EXCLUSIVE MODE");
            if (lres == NULL || PQresultStatus(lres) != PGRES_COMMAND_OK) {
                fprintf(stderr, "db_test: cannot lock shares_xec_test: %s\n",
                        lres != NULL ? PQresultErrorMessage(lres) : "no result");
                PQclear(lres);
                PQfinish(lc);
                rc |= 1;
            } else {
                PQclear(lres);
                lctx.conn = lc;
                lctx.hold_ms = hold_ms;
                if (pthread_create(&lock_thread, NULL, lock_releaser, &lctx) == 0) {
                    have_lock = 1;
                } else {
                    (void)PQexec(lc, "ROLLBACK");
                    PQfinish(lc);
                    rc |= 1;
                }
            }
        }
    }

    if (async && threads > 0) {
        pthread_t tids[MAX_STRESS_THREADS];
        struct prod_ctx ctx[MAX_STRESS_THREADS];
        int running = threads;
        int started = 0;
        double t0 = now_ms();

        for (int i = 0; i < threads; i++) {
            int ops = shares / threads + (i < shares % threads ? 1 : 0);

            ctx[i].db = db;
            ctx[i].ops = ops;
            ctx[i].base = 1000000 + (uint64_t)i * 100000;
            ctx[i].running = &running;
            if (pthread_create(&tids[i], NULL, producer_main, &ctx[i]) != 0) {
                __atomic_sub_fetch(&running, 1, __ATOMIC_RELEASE);
                break;
            }
            started++;
        }
        /* Flush concurrently with the producers, like a shutdown or metrics
         * caller would; a timeout here is expected and ignored. */
        while (__atomic_load_n(&running, __ATOMIC_ACQUIRE) > 0) {
            (void)sp_db_flush(db);
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 2000000};
            nanosleep(&ts, NULL);
        }
        for (int i = 0; i < started; i++) {
            pthread_join(tids[i], NULL);
        }
        session_ms = now_ms() - t0;
        printf("db_test: stress threads=%d ops=%d elapsed_ms=%.2f\n", started,
               shares, session_ms);
    } else {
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
    /* Invalid UTF-8 from a miner must not poison the transaction: it is
     * sanitized ("bad??") before reaching PostgreSQL (UTF8 database). */
    rc |= sp_db_record_share(db, "xec2_test", "XEC", 9000, 1.5, 2.5,
                             0.0000000004, "miner1", "bad\xff\xfe", "test/1.0",
                             "127.0.0.1", "stratum", "00fc");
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
        if (hold_ms > 0 && (frc != 0 || drain_ms < (double)hold_ms - 500.0)) {
            fprintf(stderr,
                    "db_test: slow-lock drain check failed (rc=%d drain_ms=%.1f "
                    "hold_ms=%d)\n", frc, drain_ms, hold_ms);
            rc |= 1;
        }
        if (threads > 0 &&
            (m.written != m.enqueued || m.pending != 0 ||
             m.failed != 0 || m.dropped != 0)) {
            fprintf(stderr,
                    "db_test: stress invariant failed (enqueued=%llu written=%llu "
                    "pending=%llu failed=%llu dropped=%llu)\n",
                    (unsigned long long)m.enqueued,
                    (unsigned long long)m.written,
                    (unsigned long long)m.pending,
                    (unsigned long long)m.failed,
                    (unsigned long long)m.dropped);
            rc |= 1;
        }
        /* Leave a tail queued on purpose: sp_db_close must drain it. */
        for (int i = 0; i < 50 && threads == 0; i++) {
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
    if (have_lock) {
        pthread_join(lock_thread, NULL);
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

    /* PR-01: the reconciler persists the confirmed/orphaned classification
     * back to the block row. */
    if (sp_db_update_block_status(db, "xec_test", "ab", "confirmed") < 1) {
        fprintf(stderr, "db_test: update_block_status affected no rows\n");
        rc |= 1;
    } else {
        struct sp_db_block one;
        uint64_t total = 0;
        if (sp_db_recent_blocks(db, "xec_test", 1, &one, 1, &total) != 1 ||
            strcmp(one.status, "confirmed") != 0) {
            fprintf(stderr, "db_test: block status was not persisted\n");
            rc |= 1;
        }
    }

    /* Block forensics: every field survives on the row, and the API timestamp
     * prefers the absolute spc_found_at over the legacy TIMESTAMP created
     * (the session timezone is Etc/GMT+3, i.e. UTC-3, in this harness). */
    {
        struct sp_db_block_forensics fx;
        struct sp_db_block one;
        uint64_t total = 0;
        PGconn *vc;
        PGresult *vr;
        char portstr[8];

        memset(&fx, 0, sizeof(fx));
        fx.prevhash =
            "0100000000000000000000000000000000000000000000000000000000000000";
        fx.ntime = 0x65b00000u;
        fx.template_id = "0000000000000001";
        fx.found_at = 1797648202; /* 2026-12-19 02:43:22 UTC */
        fx.submit_started = 1797648203;
        fx.submit_finished = 1797648205;
        fx.submit_result = "inconclusive";
        fx.submit_error = "";
        fx.submit_attempts = 2;
        fx.submitted_node = "primary";
        if (sp_db_update_block_forensics(db, "xec_test", "ab", &fx) < 1) {
            fprintf(stderr, "db_test: forensics update affected no rows\n");
            rc |= 1;
        }
        if (sp_db_recent_blocks(db, "xec_test", 1, &one, 1, &total) != 1 ||
            one.created != 1797648202) {
            fprintf(stderr,
                    "db_test: created did not prefer spc_found_at (got %lld)\n",
                    (long long)one.created);
            rc |= 1;
        }
        snprintf(portstr, sizeof(portstr), "%u", (unsigned)cfg.port);
        vc = PQsetdbLogin(cfg.host, portstr, NULL, NULL, cfg.database, cfg.user, "");
        if (vc == NULL || PQstatus(vc) != CONNECTION_OK) {
            fprintf(stderr, "db_test: cannot verify forensic columns\n");
            rc |= 1;
            if (vc != NULL) {
                PQfinish(vc);
            }
        } else {
            vr = PQexec(vc,
                        "SELECT spc_prevhash, spc_ntime, spc_template_id, "
                        "spc_submit_result, spc_submit_attempts, spc_submitted_node, "
                        "EXTRACT(EPOCH FROM spc_found_at)::bigint, "
                        "EXTRACT(EPOCH FROM spc_submit_started)::bigint, "
                        "EXTRACT(EPOCH FROM spc_submit_finished)::bigint "
                        "FROM blocks_xec_test WHERE hash='ab' ORDER BY id DESC LIMIT 1");
            if (vr == NULL || PQresultStatus(vr) != PGRES_TUPLES_OK ||
                PQntuples(vr) != 1 ||
                strcmp(PQgetvalue(vr, 0, 0), fx.prevhash) != 0 ||
                strtoul(PQgetvalue(vr, 0, 1), NULL, 10) != (unsigned long)fx.ntime ||
                strcmp(PQgetvalue(vr, 0, 2), fx.template_id) != 0 ||
                strcmp(PQgetvalue(vr, 0, 3), fx.submit_result) != 0 ||
                atoi(PQgetvalue(vr, 0, 4)) != fx.submit_attempts ||
                strcmp(PQgetvalue(vr, 0, 5), fx.submitted_node) != 0 ||
                strtoll(PQgetvalue(vr, 0, 6), NULL, 10) != fx.found_at ||
                strtoll(PQgetvalue(vr, 0, 7), NULL, 10) != fx.submit_started ||
                strtoll(PQgetvalue(vr, 0, 8), NULL, 10) != fx.submit_finished) {
                fprintf(stderr, "db_test: forensic column values mismatch\n");
                rc |= 1;
            }
            PQclear(vr);
            PQfinish(vc);
        }
    }

    /* A database without the additive migration must keep working: the
     * legacy row is read with created interpreted in the session timezone
     * (23:43:22 at UTC-3 is 02:43:22 UTC), and the forensic update fails
     * once without breaking anything. */
    {
        struct sp_db *legacy = NULL;
        struct sp_db_block one;
        struct sp_db_block_forensics fx;
        uint64_t total = 0;
        PGconn *vc;
        PGresult *vr;
        char portstr[8];

        snprintf(portstr, sizeof(portstr), "%u", (unsigned)cfg.port);
        vc = PQsetdbLogin(cfg.host, portstr, NULL, NULL, cfg.database, cfg.user, "");
        if (vc == NULL || PQstatus(vc) != CONNECTION_OK) {
            fprintf(stderr, "db_test: cannot prepare legacy row\n");
            rc |= 1;
            if (vc != NULL) {
                PQfinish(vc);
            }
        } else {
            vr = PQexec(vc,
                        "UPDATE blocks_xec_nocoin_test SET "
                        "created='2026-12-18 23:43:22'");
            if (vr == NULL || PQresultStatus(vr) != PGRES_COMMAND_OK) {
                fprintf(stderr, "db_test: cannot prepare legacy row\n");
                rc |= 1;
            }
            PQclear(vr);
            PQfinish(vc);
        }
        if (sp_db_open(&legacy, &cfg, &log, err, sizeof(err)) != 1) {
            fprintf(stderr, "db_test: second db open failed: %s\n", err);
            rc |= 1;
        } else {
            if (sp_db_recent_blocks(legacy, "xec_nocoin_test", 1, &one, 1,
                                    &total) != 1 ||
                one.created != 1797648202) {
                fprintf(stderr,
                        "db_test: legacy timestamp not read in session zone (got %lld)\n",
                        (long long)one.created);
                rc |= 1;
            }
            memset(&fx, 0, sizeof(fx));
            fx.prevhash = "00";
            if (sp_db_update_block_forensics(legacy, "xec_nocoin_test", "ce", &fx) !=
                -1) {
                fprintf(stderr, "db_test: missing columns were not handled\n");
                rc |= 1;
            }
            sp_db_close(legacy);
        }
    }

    /* Long-window hashrate: each window must sum exactly its trailing
     * interval of accepted-share difficulty, and the reported history age
     * must let the caller clamp a window younger than the data. Uses its
     * own table so the exact row counts asserted by db_test.sh do not
     * move. */
    {
        const double windows[4] = {3600.0, 21600.0, 86400.0, 604800.0};
        double sums[4];
        double available = -1.0;
        PGconn *hc;
        PGresult *hr;
        char portstr[8];

        snprintf(portstr, sizeof(portstr), "%u", (unsigned)cfg.port);
        hc = PQsetdbLogin(cfg.host, portstr, NULL, NULL, cfg.database, cfg.user,
                          "");
        if (hc == NULL || PQstatus(hc) != CONNECTION_OK) {
            fprintf(stderr, "db_test: cannot open long-window connection\n");
            rc |= 1;
            if (hc != NULL) {
                PQfinish(hc);
            }
        } else {
            hr = PQexec(hc, "DELETE FROM shares_xechr_test");
            if (hr == NULL || PQresultStatus(hr) != PGRES_COMMAND_OK) {
                fprintf(stderr, "db_test: cannot clear shares_xechr_test\n");
                rc |= 1;
            }
            PQclear(hr);
            hr = PQexec(hc,
                        "INSERT INTO shares_xechr_test "
                        "(poolid, blockheight, difficulty, networkdifficulty, "
                        "miner, created) VALUES "
                        "('xechr_test', 1, 10, 1, 't', now()), "
                        "('xechr_test', 1, 4, 1, 't', now() - interval '2 hours'), "
                        "('xechr_test', 1, 100, 1, 't', "
                        "now() - interval '3 days')");
            if (hr == NULL || PQresultStatus(hr) != PGRES_COMMAND_OK) {
                fprintf(stderr, "db_test: cannot seed shares_xechr_test: %s\n",
                        hr != NULL ? PQresultErrorMessage(hr) : "no result");
                rc |= 1;
            }
            PQclear(hr);
            PQfinish(hc);

            /* 1h: only the fresh share; 6h/1d: plus the 2h-old one; 7d:
             * everything. available is the age of the 3-day-old row. */
            if (sp_db_shares_diff_windows(db, "xechr_test", windows, 4, sums,
                                          &available) != 0) {
                fprintf(stderr, "db_test: long-window query failed\n");
                rc |= 1;
            } else if (sums[0] < 9.999999 || sums[0] > 10.000001 ||
                       sums[1] < 13.999999 || sums[1] > 14.000001 ||
                       sums[2] < 13.999999 || sums[2] > 14.000001 ||
                       sums[3] < 113.999999 || sums[3] > 114.000001 ||
                       available < 259190.0 || available > 259210.0) {
                fprintf(stderr,
                        "db_test: long-window sums mismatch "
                        "(1h=%g 6h=%g 1d=%g 7d=%g available=%g)\n",
                        sums[0], sums[1], sums[2], sums[3], available);
                rc |= 1;
            }
            /* Error paths: missing table, invalid identifier, no handle,
             * zero windows. */
            if (sp_db_shares_diff_windows(db, "xec_absent_test", windows, 4,
                                          sums, &available) != -1) {
                fprintf(stderr, "db_test: missing shares table not handled\n");
                rc |= 1;
            }
            if (sp_db_shares_diff_windows(db, "bad-pool", windows, 4, sums,
                                          &available) != -1 ||
                sp_db_shares_diff_windows(NULL, "xechr_test", windows, 4, sums,
                                          &available) != -1 ||
                sp_db_shares_diff_windows(db, "xechr_test", windows, 0, sums,
                                          &available) != -1) {
                fprintf(stderr, "db_test: long-window arguments not validated\n");
                rc |= 1;
            }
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
