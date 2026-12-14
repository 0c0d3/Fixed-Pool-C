#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "db.h"
#include "log.h"

int main(int argc, char **argv)
{
    struct sp_db_config cfg;
    struct sp_logger log;
    struct sp_db *db = NULL;
    char err[256];
    int rc = 0;
    int opened;

    if (argc != 5 && argc != 6) {
        fprintf(stderr, "usage: db_test <host> <port> <user> <database> [sslmode]\n");
        return 2;
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = 1;
    snprintf(cfg.host, sizeof(cfg.host), "%s", argv[1]);
    cfg.port = (uint16_t)atoi(argv[2]);
    snprintf(cfg.user, sizeof(cfg.user), "%s", argv[3]);
    snprintf(cfg.database, sizeof(cfg.database), "%s", argv[4]);
    snprintf(cfg.sslmode, sizeof(cfg.sslmode), "%s", argc == 6 ? argv[5] : "disable");
    cfg.statement_timeout_ms = 5000;
    cfg.max_connections = 2;

    if (sp_logger_init(&log, SP_LOG_INFO, 0) != 0) {
        return 2;
    }
    opened = sp_db_open(&db, &cfg, &log, err, sizeof(err));
    if (opened != 1) {
        fprintf(stderr, "db open failed: %s\n", err);
        sp_logger_destroy(&log);
        return 1;
    }
    rc |= sp_db_record_share(db, "xec_test", "XEC", 100, 1.5, 2.5, 0.0000000004,
                             "miner1", "worker1", "test/1.0", "127.0.0.1", "stratum",
                             "00ff");
    rc |= sp_db_record_share(db, "xec_test", "XEC", 101, 2.5, 3.5, 0.0000000004,
                             "miner1", "worker2", "test/1.0", "127.0.0.1", "stratum",
                             "00fe");
    rc |= sp_db_record_block(db, "xec_test", "XEC", 100, 0.0000000004, "miner1",
                             "pending", 12.5, "ab");
    rc |= sp_db_upsert_miner(db, "xec_test", "miner1");
    rc |= sp_db_upsert_miner(db, "xec_test", "miner1");
    rc |= sp_db_record_poolstats(db, "xec_test", 1, 1000.0, 0.5, 0.0000000004, 100);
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
