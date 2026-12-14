#!/usr/bin/env bash
# Database write-compatibility harness for spiral-pool-c.
#
#   sudo bash tests/db_compat_test.sh                  # production DB, real DGB node
#   bash tests/db_compat_test.sh --local               # throwaway PostgreSQL, no node
#
# Production mode (default, needs sudo because /opt/spiralpool-test/config-prod.yaml
# is root-only):
#   1. reads host/port/user/password from the production config into a 0600 file
#      (never printed),
#   2. creates an ISOLATED test database (spiral_c_compat_<stamp>) on the same
#      server and applies the DDL taken from Spiral's Go migrator,
#   3. starts the C pool for DGB with the real node but the database pointed at
#      the test database (verified before start),
#   4. mines N shares, runs the EXACT dashboard SQL from /tmp/serve_coin_ui.py,
#   5. compares the expected schema with the production schema READ-ONLY,
#   6. drops the test database (unless --keep).
#
# Local mode needs no root and no node: it starts an ephemeral PostgreSQL in
# /tmp and uses the C test_template, then runs the same UI checks.
#
# Options:
#   --local              ephemeral local PostgreSQL + static template
#   --keep               keep workdir and test database
#   --variant v1|v2|both schema variants (default: v2 prod, both local)
#   --shares N           shares to mine (default 3)
#   --no-poolstats       skip the 60s poolstats wait
#   --poolstats-wait S   seconds to wait for the C 60s poolstats write (default 75)
#   --rows-wait S        seconds to poll for the C share rows (default 90)

set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(cd "$SCRIPT_DIR/.." && pwd)
HELPER=$SCRIPT_DIR/db_compat.py
BIN=${SP_DB_COMPAT_BIN:-$PROJECT_DIR/build/spiral-pool}
PROD_CONFIG=${SP_DB_COMPAT_CONFIG:-/opt/spiralpool-test/config-prod.yaml}
UI_SOURCE=${SP_DB_COMPAT_UI_SOURCE:-/tmp/serve_coin_ui.py}
COIN=${SP_DB_COMPAT_COIN:-DGB}
MODE=prod
KEEP=0
VARIANT=auto
SHARES=3
POOLSTATS_WAIT=75
ROWS_WAIT=90

usage() {
    sed -n '2,34p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --local) MODE=local ;;
        --prod) MODE=prod ;;
        --keep) KEEP=1 ;;
        --variant) VARIANT=${2:-}; shift ;;
        --shares) SHARES=${2:-}; shift ;;
        --no-poolstats) POOLSTATS_WAIT=0 ;;
        --poolstats-wait) POOLSTATS_WAIT=${2:-}; shift ;;
        --rows-wait) ROWS_WAIT=${2:-}; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage; exit 2 ;;
    esac
    shift
done

case "$VARIANT" in
    auto)
        if [ "$MODE" = local ]; then VARIANT=both; else VARIANT=v2; fi
        ;;
    v1|v2|both) ;;
    *) echo "invalid --variant '$VARIANT'" >&2; exit 2 ;;
esac
case "$SHARES" in
    ''|*[!0-9]*) echo "invalid --shares '$SHARES'" >&2; exit 2 ;;
esac
case "$POOLSTATS_WAIT" in
    ''|*[!0-9]*) echo "invalid --poolstats-wait '$POOLSTATS_WAIT'" >&2; exit 2 ;;
esac
case "$ROWS_WAIT" in
    ''|*[!0-9]*) echo "invalid --rows-wait '$ROWS_WAIT'" >&2; exit 2 ;;
esac

if [ ! -f "$HELPER" ]; then
    echo "ERROR: helper $HELPER not found" >&2
    exit 2
fi
if [ ! -x "$BIN" ]; then
    echo "ERROR: pool binary '$BIN' not found; run make first" >&2
    exit 2
fi

if [ "$MODE" = prod ]; then
    if [ "$(id -u)" -ne 0 ] && [ "${SP_DB_COMPAT_ALLOW_NONROOT:-0}" != "1" ]; then
        echo "ERROR: production mode must run as root (sudo) to read $PROD_CONFIG" >&2
        echo "       use --local for the no-root ephemeral test" >&2
        exit 2
    fi
elif [ "$(id -u)" -eq 0 ]; then
    echo "ERROR: --local must run as a normal user (initdb refuses to run as root)" >&2
    exit 2
fi

umask 077
STAMP=$(date +%Y%m%d-%H%M%S)
WORKDIR=$(mktemp -d "${TMPDIR:-/tmp}/spiral-db-compat-$STAMP-XXXXXX") || exit 1
EVIDENCE_DIR=$PROJECT_DIR/evidence/db-compat
mkdir -p "$EVIDENCE_DIR" 2>/dev/null || {
    EVIDENCE_DIR=$WORKDIR/evidence
    mkdir -p "$EVIDENCE_DIR"
}
LOG=$EVIDENCE_DIR/db-compat-$STAMP.log
SECRETS=$WORKDIR/redact.txt
: > "$SECRETS"
chmod 600 "$SECRETS"

# Redact secrets from everything written to stdout/the evidence log.
cat > "$WORKDIR/redact.py" <<'PY'
import sys
# The secrets file grows while the harness runs (wallet, RPC creds are only
# known after the production config is parsed), so re-read it per line.
for line in sys.stdin:
    try:
        secrets = [l.rstrip("\n") for l in open(sys.argv[1], encoding="utf-8",
                                                errors="replace") if l.strip()]
    except OSError:
        secrets = []
    for secret in sorted(secrets, key=len, reverse=True):
        line = line.replace(secret, "<redacted>")
    sys.stdout.write(line)
    sys.stdout.flush()
PY
redact_stream() {
    python3 "$WORKDIR/redact.py" "$SECRETS"
}
exec > >(redact_stream | tee -a "$LOG") 2>&1

PASS=0
FAIL=0
SKIP=0
mark_pass() { PASS=$((PASS + 1)); echo "PASS $*"; }
mark_fail() { FAIL=$((FAIL + 1)); echo "FAIL $*"; }
mark_skip() { SKIP=$((SKIP + 1)); echo "SKIP $*"; }
run_step() {
    local name=$1
    shift
    if "$@"; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        echo "FAIL $name"
    fi
}

POOL_PID=""
TEST_DB=""
DROPPED_DB=0
PGDATA=""
PGPORT=""
POOL_ID=""
ENV_FILE=""
DB_TARGET=""

stop_pool() {
    if [ -n "$POOL_PID" ] && kill -0 "$POOL_PID" 2>/dev/null; then
        kill -TERM "$POOL_PID" 2>/dev/null || true
        for _ in $(seq 1 100); do
            kill -0 "$POOL_PID" 2>/dev/null || break
            sleep 0.1
        done
        kill -KILL "$POOL_PID" 2>/dev/null || true
        wait "$POOL_PID" 2>/dev/null || true
    fi
    POOL_PID=""
}

stop_local_pg() {
    if [ -n "$PGDATA" ] && [ -d "$PGDATA" ]; then
        "$PG_BIN/pg_ctl" -D "$PGDATA" -m immediate stop >/dev/null 2>&1 || true
    fi
    PGDATA=""
}

drop_test_db() {
    if [ "$MODE" = prod ] && [ -n "$TEST_DB" ] && [ "$DROPPED_DB" = 0 ]; then
        DROPPED_DB=1
        if ! python3 "$HELPER" db-drop --env-file "$WORKDIR/prod.env" \
                --dbname "$TEST_DB"; then
            echo "WARN could not drop test database $TEST_DB (drop it manually)"
        fi
    fi
}

# On failure, keep the pool/client logs (redacted) in evidence/ for diagnosis.
publish_artifacts() {
    [ "$FAIL" -eq 0 ] && return 0
    local f name out
    for f in "$WORKDIR"/pool.log "$WORKDIR"/client*.out; do
        [ -f "$f" ] || continue
        name=$(basename "$f")
        out=$EVIDENCE_DIR/${name%.*}-$STAMP.log
        if python3 "$WORKDIR/redact.py" "$SECRETS" < "$f" > "$out" 2>/dev/null; then
            chmod 600 "$out" 2>/dev/null || true
            echo "artifact (redacted) kept at: $out"
        fi
    done
}

cleanup() {
    stop_pool
    if [ "$KEEP" != 1 ]; then
        drop_test_db
    elif [ -n "$TEST_DB" ]; then
        echo "kept test database: $TEST_DB"
    fi
    publish_artifacts
    stop_local_pg
    if [ "$KEEP" = 1 ]; then
        echo "kept workdir: $WORKDIR"
    else
        rm -rf "$WORKDIR"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

pick_port() {
    python3 - "$1" <<'PY'
import socket, sys
want = int(sys.argv[1])
s = socket.socket()
try:
    s.bind(("0.0.0.0", want))
    print(want)
except OSError:
    s.bind(("0.0.0.0", 0))
    print(s.getsockname()[1])
finally:
    s.close()
PY
}

wait_port() {
    python3 - "$1" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
for _ in range(150):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=0.2)
        s.close()
        sys.exit(0)
    except OSError:
        time.sleep(0.1)
sys.exit(1)
PY
}

start_pool() { # config
    "$BIN" -config "$1" > "$WORKDIR/pool.log" 2>&1 &
    POOL_PID=$!
    if ! wait_port "$STRATUM_PORT" || ! kill -0 "$POOL_PID" 2>/dev/null; then
        echo "--- pool log (key lines) ---"
        grep -E "error|warn|listening|database" "$WORKDIR/pool.log" 2>/dev/null | head -20
        return 1
    fi
    if ! grep -q "connection(s) ready" "$WORKDIR/pool.log" 2>/dev/null; then
        echo "--- pool log (database lines) ---"
        grep -E "database|error|warn" "$WORKDIR/pool.log" 2>/dev/null | head -20
        echo "database was not opened by the C pool"
        return 1
    fi
    return 0
}

client_run() { # worker password outfile extra args...
    local worker=$1 password=$2 outfile=$3
    shift 3
    SP_DB_COMPAT_WORKER=$worker python3 "$HELPER" client \
        --host 127.0.0.1 --port "$STRATUM_PORT" --api-port "$API_PORT" \
        --pool-id "$POOL_ID" --password "$password" \
        --shares "$SHARES" "$@" > "$outfile" 2>&1
    local rc=$?
    sed -n 's/^client:.*/&/p' "$outfile"
    return $rc
}

# Mine shares and validate them through the dashboard SQL. Reads the accepted
# shares from the client log even when mining fails, so the DB check runs on
# whatever actually reached the pool.
mine_and_check() { # label worker password want_block wait_stats expect_block
    local label=$1 worker=$2 password=$3 want_block=$4 wait_stats=$5
    local expect_block=$6
    local out=$WORKDIR/client-$label.out
    local extra=()
    [ "$want_block" = 1 ] && extra=(--want-block)

    if client_run "$worker" "$password" "$out" "${extra[@]}"; then
        mark_pass "mine $SHARES share(s) ($label)"
    else
        mark_fail "mine $SHARES share(s) ($label)"
        echo "--- client output ($label) ---"
        sed -n '1,60p' "$out"
    fi

    local accepted diff_sum max_diff height
    accepted=$(grep -c '^client: share .* accepted' "$out" 2>/dev/null || true)
    accepted=${accepted:-0}
    diff_sum=$(sed -n 's/^client: share .* diff=\([0-9.eE+-]*\).*/\1/p' "$out" |
        awk '{s+=$1} END {printf "%.12g", s+0}')
    max_diff=$(sed -n 's/^client: share .* diff=\([0-9.eE+-]*\).*/\1/p' "$out" |
        awk 'BEGIN{m=0} {if($1>m)m=$1} END {printf "%.12g", m}')
    height=$(sed -n 's/^client: height=\([0-9][0-9]*\).*/\1/p' "$out" | tail -1)
    if [ "$accepted" -eq 0 ]; then
        mark_fail "no accepted share to check in the database ($label)"
        return
    fi
    local height_args=()
    [ -n "$height" ] && height_args=(--expect-height "$height")
    local block_args=()
    [ "$expect_block" = 1 ] && block_args=(--expect-block)
    run_step "dashboard SQL contract ($label)" \
        python3 "$HELPER" ui-check --env-file "$ENV_FILE" --dbname "$DB_TARGET" \
        --pool-id "$POOL_ID" --ui-source "$UI_SOURCE" \
        --expect-shares "$accepted" --expect-diff "$max_diff" \
        --expect-diff-sum "$diff_sum" --wait-rows "$ROWS_WAIT" \
        --wait-poolstats "$wait_stats" "${block_args[@]}" "${height_args[@]}"
}

start_local_pg() {
    PG_BIN=$(ls -d /usr/lib/postgresql/*/bin 2>/dev/null | head -1 || true)
    if [ -z "$PG_BIN" ] || [ ! -x "$PG_BIN/initdb" ]; then
        echo "ERROR: initdb not found (postgresql server package missing)"
        return 1
    fi
    PGDATA=$WORKDIR/pgdata
    rm -rf "$PGDATA"
    PGPORT=$((15432 + ($$ % 500)))
    "$PG_BIN/initdb" -D "$PGDATA" -U sp_test --auth=trust \
        > "$WORKDIR/initdb.log" 2>&1 || {
        echo "ERROR: initdb failed (see $WORKDIR/initdb.log)"
        return 1
    }
    "$PG_BIN/pg_ctl" -D "$PGDATA" -l "$WORKDIR/pg.log" \
        -o "-p $PGPORT -k $WORKDIR -c listen_addresses=127.0.0.1" \
        start >/dev/null 2>&1 || {
        echo "ERROR: pg_ctl start failed"
        cat "$WORKDIR/pg.log" 2>/dev/null | tail -5
        return 1
    }
    for _ in $(seq 1 100); do
        "$PG_BIN/pg_isready" -h 127.0.0.1 -p "$PGPORT" >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    echo "ERROR: PostgreSQL did not become ready"
    return 1
}

write_local_env() { # dbname
    cat > "$WORKDIR/local.env" <<EOF
SP_DB_HOST=127.0.0.1
SP_DB_PORT=$PGPORT
SP_DB_USER=sp_test
SP_DB_PASSWORD=''
SP_DB_NAME=$1
SP_DB_SSLMODE=disable
SP_POOL_ID=dgb_test
EOF
}

# ---------------------------------------------------------------------------
# Production flow
# ---------------------------------------------------------------------------
run_prod() {
    if [ ! -r "$PROD_CONFIG" ]; then
        mark_fail "prod config readable ($PROD_CONFIG; root only)"
        return
    fi
    if ! run_step "read production DB settings (redacted)" \
            python3 "$HELPER" read-prod --config "$PROD_CONFIG" --coin "$COIN" \
            --env-out "$WORKDIR/prod.env"; then
        return
    fi
    # shellcheck disable=SC1091
    . "$WORKDIR/prod.env"
    printf '%s\n' "$SP_DB_PASSWORD" >> "$SECRETS"
    if [ -n "${SP_DB_SSLROOTCERT:-}" ]; then
        export PGSSLROOTCERT=$SP_DB_SSLROOTCERT
    fi
    POOL_ID=${SP_POOL_ID:-dgb_mainnet}
    ENV_FILE=$WORKDIR/prod.env

    TEST_DB="spiral_c_compat_$(printf '%s' "$STAMP" | tr -cd '0-9')"
    DB_TARGET=$TEST_DB
    local test_variant=$VARIANT
    [ "$test_variant" = both ] && test_variant=v2
    run_step "create isolated test database $TEST_DB" \
        python3 "$HELPER" db-create --env-file "$WORKDIR/prod.env" --dbname "$TEST_DB"
    run_step "apply Go DDL ($test_variant) to test database" \
        python3 "$HELPER" apply-ddl --env-file "$WORKDIR/prod.env" \
        --dbname "$TEST_DB" --pool-id "$POOL_ID" --coin "$COIN" --variant "$test_variant"
    run_step "schema check of test database" \
        python3 "$HELPER" schema-diff --env-file "$WORKDIR/prod.env" \
        --dbname "$TEST_DB" --pool-id "$POOL_ID" --coin "$COIN" --variant "$test_variant"
    run_step "production schema (read-only)" \
        python3 "$HELPER" schema-diff --env-file "$WORKDIR/prod.env" \
        --dbname "$SP_DB_NAME" --pool-id "$POOL_ID" --coin "$COIN" --variant v2

    STRATUM_PORT=$(pick_port 4335)
    API_PORT=$(pick_port 48091)
    if ! run_step "prepare DGB node config" \
            python3 "$SCRIPT_DIR/real_node_config.py" \
            --config "$PROD_CONFIG" --coin "$COIN" \
            --stratum-port "$STRATUM_PORT" --api-port "$API_PORT" \
            --dashboard-dir "$PROJECT_DIR/dashboard" \
            --out "$WORKDIR/pool-base.yaml" \
            --env-out "$WORKDIR/prepare.env"; then
        return
    fi
    # shellcheck disable=SC1091
    . "$WORKDIR/prepare.env"
    if [ "$POOL_ID" != "$SP_POOL_ID" ]; then
        mark_fail "pool_id mismatch: UI/Pool config '$SP_POOL_ID' vs node harness '$POOL_ID'"
        return
    fi
    {
        sed -n 's/^    address: "\(.*\)"$/\1/p' "$WORKDIR/pool-base.yaml"
        sed -n '/nodes:/,$ s/^ *user: "\(.*\)"$/\1/p' "$WORKDIR/pool-base.yaml"
        sed -n '/nodes:/,$ s/^ *password: "\(.*\)"$/\1/p' "$WORKDIR/pool-base.yaml"
    } >> "$SECRETS"
    WALLET=$(sed -n 's/^    address: "\(.*\)"$/\1/p' "$WORKDIR/pool-base.yaml" | head -1)

    MAXCONN=${SP_PROD_MAX_CONNECTIONS:-4}
    [ "$MAXCONN" -ge 1 ] 2>/dev/null || MAXCONN=4
    # The parser accepts up to 1000 (Spiral's production value); the harness
    # only opens 64 connections to avoid stressing the production server.
    [ "$MAXCONN" -le 64 ] || MAXCONN=64
    run_step "patch C config (database -> test DB)" \
        python3 "$HELPER" patch-config --input "$WORKDIR/pool-base.yaml" \
        --output "$WORKDIR/pool.yaml" --env-file "$WORKDIR/prod.env" \
        --dbname "$TEST_DB" --max-connections "$MAXCONN"
    # Hard guard: never start the C pool against the production database.
    if python3 "$HELPER" check-config-db --config "$WORKDIR/pool.yaml" \
            --dbname "$TEST_DB"; then
        mark_pass "pool config targets the isolated test database"
    else
        mark_fail "pool config targets the isolated test database"
        return
    fi

    if ! run_step "start C pool (real node, test DB)" start_pool "$WORKDIR/pool.yaml"; then
        return
    fi
    mine_and_check "prod" "$WALLET.dbcompat" "${SP_MINER_PASSWORD:-x;d=0.001}" \
        0 "$POOLSTATS_WAIT" 0
    stop_pool
}

# ---------------------------------------------------------------------------
# Local flow (ephemeral PostgreSQL, C test_template, no node)
# ---------------------------------------------------------------------------
run_local_variant() { # variant
    local variant=$1
    local db="spiral_compat_${variant}"
    local wait_stats=0
    [ "$variant" = v2 ] && wait_stats=$POOLSTATS_WAIT
    POOL_ID=dgb_test
    ENV_FILE=$WORKDIR/local.env
    DB_TARGET=$db

    echo "=== local variant $variant ==="
    if ! start_local_pg; then
        mark_fail "local PostgreSQL ($variant)"
        return
    fi
    write_local_env "$db"
    run_step "create local test database ($variant)" \
        python3 "$HELPER" db-create --env-file "$WORKDIR/local.env" --dbname "$db"
    run_step "apply Go DDL ($variant)" \
        python3 "$HELPER" apply-ddl --env-file "$WORKDIR/local.env" \
        --dbname "$db" --pool-id dgb_test --coin DGB --variant "$variant"
    run_step "schema check ($variant)" \
        python3 "$HELPER" schema-diff --env-file "$WORKDIR/local.env" \
        --dbname "$db" --pool-id dgb_test --coin DGB --variant "$variant"

    STRATUM_PORT=$(pick_port 13333)
    API_PORT=$(pick_port 18090)
    # v2: Go-style sslMode + implicit enable (production shape).
    # v1: legacy sslmode + explicit enabled: true (backwards compatibility).
    local db_args=(--ssl-key sslMode)
    if [ "$variant" = v1 ]; then
        db_args=(--ssl-key sslmode --with-enabled)
    fi
    run_step "write C config ($variant)" \
        python3 "$HELPER" test-config --out "$WORKDIR/pool-$variant.yaml" \
        --stratum-port "$STRATUM_PORT" --api-port "$API_PORT" \
        --pool-id dgb_test --env-file "$WORKDIR/local.env" "${db_args[@]}"
    if run_step "start C pool with DB ($variant)" \
            start_pool "$WORKDIR/pool-$variant.yaml"; then
        mine_and_check "$variant" "DTestWallet.rig-$variant" "x" 1 "$wait_stats" 1
        stop_pool
    fi
    stop_pool
    stop_local_pg
    PGDATA=""
}

run_local() {
    if [ ! -r "$UI_SOURCE" ]; then
        mark_fail "dashboard SQL source $UI_SOURCE not found (set SP_DB_COMPAT_UI_SOURCE)"
        return
    fi
    local variants
    if [ "$VARIANT" = both ]; then variants="v2 v1"; else variants=$VARIANT; fi
    for variant in $variants; do
        run_local_variant "$variant"
    done
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
echo "=== spiral-pool-c DB compatibility ($MODE) ==="
echo "binary=$BIN ui_source=$UI_SOURCE"
if [ "$MODE" = prod ]; then
    run_prod
else
    run_local
fi

echo
echo "===== summary ====="
echo "PASS=$PASS FAIL=$FAIL SKIP=$SKIP"
echo "evidence log: $LOG"
if [ "$FAIL" -ne 0 ]; then
    echo "RESULT: FAIL"
    sleep 0.2
    exit 1
fi
echo "RESULT: PASS"
sleep 0.2
exit 0
