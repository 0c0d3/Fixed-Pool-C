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
cleanup() {
    "$PGBIN/pg_ctl" -D "$ROOT/data" -m immediate stop >/dev/null 2>&1 || true
    rm -rf "$ROOT"
}
trap cleanup EXIT INT TERM

"$PGBIN/initdb" -D "$ROOT/data" -U sp_test --auth=trust >"$ROOT/initdb.log" 2>&1
"$PGBIN/pg_ctl" -D "$ROOT/data" -l "$ROOT/pg.log" \
    -o "-p $PORT -k $ROOT -c listen_addresses=127.0.0.1" start >/dev/null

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
    created                     TIMESTAMP NOT NULL DEFAULT NOW()
);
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

"$DBTEST" 127.0.0.1 "$PORT" sp_test spiral_test disable

# Second run over the Unix socket (host is a directory path; libpq is native).
"$DBTEST" "$ROOT" "$PORT" sp_test spiral_test disable

SHARES=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM shares_xec_test")
BLOCKS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM blocks_xec_test")
MINERS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM miners")
STATS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(*) FROM poolstats")
WORKERS=$("$PSQL" -h 127.0.0.1 -p "$PORT" -U sp_test -d spiral_test -Atc \
    "SELECT count(DISTINCT worker) FROM shares_xec_test")

if [ "$SHARES" != "4" ] || [ "$BLOCKS" != "2" ] || [ "$MINERS" != "1" ] || \
   [ "$STATS" != "2" ] || [ "$WORKERS" != "2" ]; then
    echo "FAIL db test: rows shares=$SHARES blocks=$BLOCKS miners=$MINERS stats=$STATS workers=$WORKERS"
    exit 1
fi
echo "db test: OK TCP+Unix socket (shares=$SHARES blocks=$BLOCKS miners=$MINERS poolstats=$STATS)"
