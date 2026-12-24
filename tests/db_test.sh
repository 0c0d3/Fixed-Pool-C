#!/bin/sh
# Exercise src/db.c against a throwaway PostgreSQL cluster in /tmp.
# Never touches the production database.
set -eu

DBTEST=${1:-./build/db_test}
PGBIN=$(ls -d /usr/lib/postgresql/*/bin 2>/dev/null | head -1 || true)
if [ -z "$PGBIN" ] || [ ! -x "$PGBIN/initdb" ]; then
    echo "SKIP db test: initdb not found"
    exit 0
fi
PSQL=$(command -v psql || true)
if [ -z "$PSQL" ]; then
    echo "SKIP db test: psql not found"
    exit 0
fi

ROOT=$(mktemp -d /tmp/opencode/sp-pg-XXXXXX)
PORT=$((15432 + ($$ % 500)))
run_db() {
    # DBTEST_WRAP is word-split on purpose: make tsan passes
    # "setarch $(uname -m) -R" to disable ASLR for ThreadSanitizer.
    if [ -n "${DBTEST_WRAP:-}" ]; then
        # shellcheck disable=SC2086
        $DBTEST_WRAP "$@"
    else
        "$@"
    fi
}
cleanup() {
    "$PGBIN/pg_ctl" -D "$ROOT/data" -m immediate stop >/dev/null 2>&1 || true
    rm -rf "$ROOT"
}
trap cleanup EXIT INT TERM

"$PGBIN/initdb" -D "$ROOT/data" -U sp_test --auth=trust >"$ROOT/initdb.log" 2>&1
"$PGBIN/pg_ctl" -D "$ROOT/data" -l "$ROOT/pg.log" \
    -o "-p $PORT -k $ROOT -c listen_addresses=127.0.0.1 -c timezone=Etc/GMT+3" start >/dev/null

i=0
while [ $i -lt 100 ]; do
    if "$PGBIN/pg_isready" -h 127.0.0.1 -p "$PORT" >/dev/null 2>&1; then
        break
    fi
    i=$((i + 1))
    sleep 0.1
done
if [ $i -ge 100 ]; then
    echo "FAIL db test: cluster did not start"
    cat "$ROOT/pg.log" || true
    exit 1
fi

"$PGBIN/createdb" -h 127.0.0.1 -p "$PORT" -U sp_test spiral_test

"$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -v ON_ERROR_STOP=1 -q <<'SQL'
CREATE TABLE shares_xec_test (
    id                  BIGSERIAL PRIMARY KEY,
    poolid              VARCHAR(64) NOT NULL,
    blockheight         BIGINT NOT NULL,
    difficulty          DOUBLE PRECISION NOT NULL,
    actual_difficulty   DOUBLE PRECISION NOT NULL DEFAULT 0,
    networkdifficulty   DOUBLE PRECISION NOT NULL,
    miner               VARCHAR(256) NOT NULL,
    worker              VARCHAR(256),
    useragent           VARCHAR(256),
    ipaddress           VARCHAR(64),
    source              VARCHAR(64),
    coin                VARCHAR(10) NOT NULL DEFAULT 'XEC',
    created             TIMESTAMP NOT NULL DEFAULT NOW()
);
CREATE TABLE shares_xec2_test (LIKE shares_xec_test INCLUDING ALL);
CREATE TABLE shares_xec_thr_test (LIKE shares_xec_test INCLUDING ALL);
CREATE TABLE shares_xec2_thr_test (LIKE shares_xec2_test INCLUDING ALL);
-- Own table for the long-window hashrate test: the exact row counts that
-- this harness asserts for shares_*_test must not move.
CREATE TABLE shares_xechr_test (LIKE shares_xec_test INCLUDING ALL);
CREATE TABLE blocks_xec_test (
    id                          BIGSERIAL PRIMARY KEY,
    poolid                      VARCHAR(64) NOT NULL,
    blockheight                 BIGINT NOT NULL,
    networkdifficulty           DOUBLE PRECISION NOT NULL,
    status                      VARCHAR(32) NOT NULL DEFAULT 'pending',
    type                        VARCHAR(32),
    confirmationprogress        DOUBLE PRECISION DEFAULT 0,
    effort                      DOUBLE PRECISION,
    transactionconfirmationdata TEXT,
    miner                       VARCHAR(256) NOT NULL,
    reward                      DECIMAL(28,12),
    source                      VARCHAR(64),
    hash                        VARCHAR(128),
    coin                        VARCHAR(10) NOT NULL DEFAULT 'XEC',
    created                     TIMESTAMP NOT NULL DEFAULT NOW(),
    -- C-owned forensic additions (deploy/sql/block-forensics.sql)
    spc_prevhash                VARCHAR(64),
    spc_ntime                   BIGINT,
    spc_template_id             VARCHAR(64),
    spc_found_at                TIMESTAMPTZ,
    spc_submit_started          TIMESTAMPTZ,
    spc_submit_finished         TIMESTAMPTZ,
    spc_submit_result           TEXT,
    spc_submit_error            TEXT,
    spc_submit_attempts         INTEGER,
    spc_submitted_node          VARCHAR(64)
);
CREATE TABLE blocks_xec_nocoin_test (LIKE blocks_xec_test INCLUDING ALL);
ALTER TABLE blocks_xec_nocoin_test DROP COLUMN coin;
CREATE TABLE miners (
    id              BIGSERIAL PRIMARY KEY,
    poolid          VARCHAR(64) NOT NULL,
    address         VARCHAR(256) NOT NULL,
    created         TIMESTAMP NOT NULL DEFAULT NOW(),
    lastactivity    TIMESTAMP,
    UNIQUE(poolid, address)
);
CREATE TABLE poolstats (
    id                   BIGSERIAL PRIMARY KEY,
    poolid               VARCHAR(64) NOT NULL,
    connectedminers      INTEGER NOT NULL DEFAULT 0,
    poolhashrate         DOUBLE PRECISION NOT NULL DEFAULT 0,
    sharespersecond      DOUBLE PRECISION NOT NULL DEFAULT 0,
    networkhashrate      DOUBLE PRECISION,
    networkdifficulty    DOUBLE PRECISION,
    lastnetworkblocktime TIMESTAMP,
    blockheight          BIGINT,
    connectedpeers       INTEGER,
    created              TIMESTAMP NOT NULL DEFAULT NOW()
);
SQL

# The additive migration must be idempotent and must not disturb anything else.
MIGRATION=$(cd "$(dirname "$0")/.." && pwd)/deploy/sql/block-forensics.sql
"$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -v ON_ERROR_STOP=1 -q \
    -f "$MIGRATION"
"$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -v ON_ERROR_STOP=1 -q \
    -f "$MIGRATION"
# Keep blocks_xec_nocoin_test at the plain Go schema to exercise the pool's
# fallback path when the migration has not been applied.
"$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -v ON_ERROR_STOP=1 -q <<'SQL'
DO $$
DECLARE c text;
BEGIN
    FOR c IN SELECT column_name FROM information_schema.columns
             WHERE table_name = 'blocks_xec_nocoin_test' AND column_name LIKE 'spc\_%'
    LOOP
        EXECUTE format('ALTER TABLE blocks_xec_nocoin_test DROP COLUMN %I', c);
    END LOOP;
END $$;
SQL

run_db "$DBTEST" 127.0.0.1 "$PORT" sp_test spiral_test disable 0 2

# Second run over the Unix socket (host is a directory path; libpq is native).
run_db "$DBTEST" "$ROOT" "$PORT" sp_test spiral_test disable 0 2

# Throughput comparison: one synchronous INSERT per share vs the batched
# async writer. Both runs persist the same number of shares.
run_db "$DBTEST" 127.0.0.1 "$PORT" sp_test spiral_test disable 0 1000
run_db "$DBTEST" 127.0.0.1 "$PORT" sp_test spiral_test disable 1 1000

# Multi-producer stress with a concurrent sp_db_flush (all 4000 ops must land).
DBTEST_THREADS=8
export DBTEST_THREADS
run_db "$DBTEST" 127.0.0.1 "$PORT" sp_test spiral_test disable 1 4000
unset DBTEST_THREADS

SHARES=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM shares_xec_test")
SHARES2=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM shares_xec2_test")
BLOCKS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM blocks_xec_test")
MINERS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM miners")
STATS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM poolstats")
PEERS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM poolstats WHERE connectedpeers = 3")
WORKERS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(DISTINCT worker) FROM shares_xec_test")
THR=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM shares_xec_thr_test")
THR2=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM shares_xec2_thr_test")
BAD=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM shares_xec2_test WHERE worker = 'bad??'")
NOCOIN=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM blocks_xec_nocoin_test")

# The async run leaves 50 shares queued on purpose: sp_db_close drains them,
# so a mismatch here means the shutdown flush is broken. The async run also
# splits shares between two pools to exercise per-pool batch grouping.
if [ "$SHARES" != "1529" ] || [ "$SHARES2" != "530" ] || [ "$BLOCKS" != "5" ] || \
   [ "$MINERS" != "1" ] || [ "$STATS" != "5" ] || [ "$PEERS" != "$STATS" ] || \
   [ "$WORKERS" != "2" ] || \
   [ "$THR" != "2000" ] || [ "$THR2" != "2000" ] || [ "$BAD" != "5" ] || \
   [ "$NOCOIN" != "10" ]; then
    echo "FAIL db test: rows shares=$SHARES shares2=$SHARES2 blocks=$BLOCKS miners=$MINERS stats=$STATS peers=$PEERS workers=$WORKERS thr=$THR/$THR2 bad_utf8=$BAD nocoin=$NOCOIN"
    exit 1
fi

# Slow but alive database: the shares INSERT waits 6 s on a table lock with a
# 10 s statement timeout. sp_db_flush must observe the progress and wait, not
# abandon the batch after its old fixed 5 s watchdog. The same run probes the
# missing coin column of the blocks table exactly once (cached after the
# first failure); the probe is visible as a server-side ERROR statement.
BEFORE=$(wc -l < "$ROOT/pg.log")
run_db "$DBTEST" 127.0.0.1 "$PORT" sp_test spiral_test disable 1 2 10000 6000 \
    >"$ROOT/slowlock.log" 2>&1
PROBES=$(tail -n +"$((BEFORE + 1))" "$ROOT/pg.log" | \
    grep -c 'STATEMENT:.*INSERT INTO blocks_xec_nocoin_test' || true)
if [ "$PROBES" != "1" ]; then
    echo "FAIL db test: coin-column probes=$PROBES (expected 1, cache not honored)"
    exit 1
fi
echo "db test: OK TCP+Unix socket+async (shares=$SHARES shares2=$SHARES2 blocks=$BLOCKS miners=$MINERS poolstats=$STATS stress=$((THR + THR2)))"
