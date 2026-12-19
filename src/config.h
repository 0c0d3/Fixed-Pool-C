#ifndef SP_CONFIG_H
#define SP_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "crypto.h"
#include "log.h"

#define SP_MAX_COINS 16
#define SP_MAX_NODES 8
#define SP_MAX_DB_CONNECTIONS 1000
#define SP_MAX_CB1 1024
#define SP_MAX_CB2 1024
#define SP_MAX_ADDR 256
#define SP_MAX_ID 64
#define SP_MAX_HOST 256
#define SP_MAX_PATH 512
#define SP_MAX_WORKER 128

struct sp_test_template {
    int enabled;
    char job_id[SP_MAX_ID];
    char prevhash[65];
    char coinb1[SP_MAX_CB1 * 2 + 1];
    char coinb2[SP_MAX_CB2 * 2 + 1];
    uint32_t version;
    uint32_t nbits;
    uint32_t ntime;
    uint64_t height;
    char merkle[SP_MAX_MERKLE][65];
    size_t merkle_count;
};

struct sp_node {
    char id[SP_MAX_ID];
    char host[SP_MAX_HOST];
    uint16_t port;
    char user[128];
    char password[256];
    int priority;
    int weight;
    int tls_verify;
    int zmq_enabled;
    char zmq_endpoint[SP_MAX_HOST];
};

struct sp_tls_config {
    char cert_file[SP_MAX_PATH];
    char key_file[SP_MAX_PATH];
    char min_version[16];
};

struct sp_coin {
    char symbol[16];
    char pool_id[SP_MAX_ID];
    int enabled;
    char address[SP_MAX_ADDR];
    char explorer_url[SP_MAX_PATH]; /* dashboard link; default per coin */
    char coinbase_text[128];
    char coinbase_script_hex[513]; /* optional output-script override */
    /* Optional pool fee: fee_percent (0 <= p < 100) of the reward left after
     * mandatory outputs is paid to a separate fee_address coinbase output. */
    char fee_address[SP_MAX_ADDR];
    double fee_percent;
    uint16_t stratum_port;
    uint16_t stratum_tls_port;
    uint16_t stratum_v2_port; /* SV2 listener port (Noise NX) */
    int extranonce2_size;
    struct sp_tls_config tls;
    double initial_difficulty;
    int allow_miner_override;
    int vardiff_enabled;
    double vardiff_min;
    double vardiff_max;
    int vardiff_target_time;
    int vardiff_retarget_time;
    int max_connections;
    int max_connections_per_ip;
    int conn_timeout_s;
    int rate_limit; /* inbound messages/s per session */
    int io_threads; /* epoll loops for plain Stratum V1 (SO_REUSEPORT) */
    int job_rebroadcast_s;
    int version_rolling;
    uint32_t version_mask;
    int banning_enabled;
    int ban_duration_s;
    int invalid_shares_threshold;
    struct sp_node nodes[SP_MAX_NODES];
    size_t node_count;
    struct sp_test_template test_template;
};

struct sp_db_config {
    int enabled;
    char host[SP_MAX_HOST];
    uint16_t port;
    char user[128];
    char password[256];
    char database[128];
    char sslmode[32];
    char sslrootcert[SP_MAX_PATH];
    int statement_timeout_ms;
    int max_connections;
    /* Async batched write path (C extension; Spiral's Go pool writes
     * synchronously). `async` defaults to 1; the three sizing knobs are
     * clamped by sp_db_open when left at 0. */
    int async;
    int queue_size;
    int batch_size;
    int batch_ms;
};

struct sp_global {
    enum sp_log_level log_level;
    int log_format_json;
    int api_enabled;
    uint16_t api_port;
    char api_bind[SP_MAX_HOST];
    char api_token[128];
    char api_cors_origin[SP_MAX_HOST];
    char dashboard_dir[SP_MAX_PATH];
    char stratum_v2_key_dir[SP_MAX_PATH];
    char block_spool_dir[SP_MAX_PATH]; /* pending block persistence; empty = auto */
};

struct sp_config {
    int version;
    struct sp_global global;
    struct sp_db_config db;
    struct sp_coin coins[SP_MAX_COINS];
    size_t coin_count;
};

void sp_config_init(struct sp_config *cfg);

/* One enabled XEC coin with an easy static test template (no node needed).
 * Used by the fuzz harness and unit tests. */
void sp_config_test_defaults(struct sp_config *cfg);

/* Parse a YAML config file (subset of the Spiral config schema). Unknown keys
 * are ignored for compatibility with the full Go config; known values are
 * validated strictly. Returns 0 on success, -1 on error (err filled). */
int sp_config_load(struct sp_config *cfg, const char *path, char *err, size_t errcap);

/* Validate an already-populated config. Returns 0 on success. */
int sp_config_validate(struct sp_config *cfg, char *err, size_t errcap);

/* Zeroise secrets (RPC/DB passwords, API token) before freeing the config. */
void sp_config_wipe_secrets(struct sp_config *cfg);

/* Parse a Go-style duration ("600s", "5m", "1h", plain seconds). */
int sp_parse_duration(const char *s, int *out_seconds);

#endif /* SP_CONFIG_H */
