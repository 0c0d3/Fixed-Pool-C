#!/bin/sh
# Functional tests for deploy/production.sh without root, systemd or a real
# database: fake systemctl/journalctl/psql/curl, temp configs, temp install
# path. Covers the happy path, idempotency, manual rollback, a failure at each
# stage (DB, fee helper, ZMQ helper, node restart, pool restart, unit active,
# verification, API) and that no config secret reaches the output.
#
#   sh tests/production_test.sh ./build/spiral-pool
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN=$(cd "$(dirname "${1:-./build/spiral-pool}")" && pwd)/$(basename "${1:-./build/spiral-pool}")
FIX=$ROOT/tests/deploy_fixtures
[ -x "$BIN" ] || { echo "FAIL production test: $BIN not built"; exit 1; }
command -v python3 >/dev/null || { echo "SKIP production test: python3 missing"; exit 0; }

TMP=$(mktemp -d /tmp/opencode/sp-production-test-XXXXXX)
trap 'rm -rf "$TMP"' EXIT INT TERM
FAILS=0
fail() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
pass() { echo "PASS $*"; }

bash -n "$ROOT/deploy/production.sh" || { echo "FAIL bash -n"; exit 1; }
python3 -c 'import sys; compile(open(sys.argv[1]).read(), sys.argv[1], "exec")' \
    "$ROOT/deploy/db_config.py" || { echo "FAIL python syntax"; exit 1; }
pass "script syntax (bash -n, python compile)"

CASE=
OLD_BINARY="old installed binary sentinel"
new_case() {
    CASE=$TMP/$1
    mkdir -p "$CASE/bin" "$CASE/backups" "$CASE/install"
    cp "$FIX/production-pool.yaml" "$CASE/pool.yaml"
    cp "$FIX/digibyte.conf" "$CASE/digibyte.conf"
    printf '%s\n' "$OLD_BINARY" > "$CASE/install/spiral-pool-c"
    chmod 755 "$CASE/install/spiral-pool-c"
    cp "$CASE/pool.yaml" "$CASE/pool.orig"
    cp "$CASE/digibyte.conf" "$CASE/node.orig"
    : > "$CASE/systemctl.log"
    : > "$CASE/psql.log"
    : > "$CASE/curl.log"
    : > "$CASE/out.log"
    : > "$CASE/height"
    : > "$CASE/journal.log"
    echo "1000 zmq: subscribed to hashblock on tcp://127.0.0.1:28332" >> "$CASE/journal.log"
    rm -f "$CASE/db.marker"

    cat > "$CASE/bin/systemctl" <<'EOF'
#!/bin/sh
echo "$*" >> "$SYSTEMCTL_LOG"
case "$*" in
    *"${FAIL_ACTIVE_MATCH:-__none__}"*) [ "$1" = is-active ] && exit 1 ;;
esac
case "$1" in
    is-active) exit 0 ;;
    show)
        case "$*" in *LoadState*) echo loaded ;; esac
        exit 0
        ;;
    restart)
        case "$2" in
            "$POOL_SERVICE")
                [ "${FAIL_POOL_RESTART:-0}" = 1 ] && exit 1
                echo "$(date +%s) running (1 pool(s))" >> "$JOURNAL_FILE"
                if [ "${POOL_RESTART_EMITS_SUB:-1}" = 1 ]; then
                    echo "$(date +%s) zmq: subscribed to hashblock on $ZMQ_ENDPOINT" >> "$JOURNAL_FILE"
                fi
                ;;
            "$NODE_SERVICE")
                [ "${FAIL_NODE_RESTART:-0}" = 1 ] && exit 1
                ;;
        esac
        exit 0
        ;;
esac
exit 0
EOF
    cat > "$CASE/bin/journalctl" <<'EOF'
#!/bin/sh
since=0
while [ $# -gt 0 ]; do
    case "$1" in
        --since) since=${2#@}; shift ;;
    esac
    shift
done
while read -r epoch rest; do
    [ -n "$epoch" ] || continue
    if [ "$epoch" -ge "$since" ]; then
        printf '%s\n' "$rest"
    fi
done < "$JOURNAL_FILE"
EOF
    cat > "$CASE/bin/psql" <<'EOF'
#!/bin/sh
echo "psql $*" >> "$PSQL_LOG"
echo "env PGHOST=$PGHOST PGUSER=$PGUSER PGDATABASE=$PGDATABASE PGPASSWORD_SET=${PGPASSWORD:+yes}" >> "$PSQL_LOG"
[ "${FAIL_PSQL:-0}" = 1 ] && exit 1
for arg in "$@"; do
    case "$arg" in
        *block-forensics.sql) touch "$DB_MARKER"; exit 0 ;;
    esac
done
# Model one un-migrated blocks_* table until the SQL has run.
if [ -e "$DB_MARKER" ]; then echo 0; else echo 1; fi
exit 0
EOF
    cat > "$CASE/bin/curl" <<'EOF'
#!/bin/sh
echo "$*" >> "$CURL_LOG"
out=""
fmt=""
while [ $# -gt 0 ]; do
    case "$1" in
        -o) out=$2; shift ;;
        -w) fmt=$2; shift ;;
    esac
    shift
done
n=$(cat "$CURL_COUNTER" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$CURL_COUNTER"
[ -n "${CURL_OK_BODY:-}" ] || CURL_OK_BODY='{"status":"ok"}'
[ -n "${CURL_FAIL_BODY:-}" ] || CURL_FAIL_BODY='{"status":"degraded","reasons":["rpc_down:dgb_test"]}'
if [ "$n" -le "${CURL_FAIL_TIMES:-0}" ]; then
    code=${CURL_FAIL_CODE:-503}
    body=$CURL_FAIL_BODY
else
    code=200
    body=$CURL_OK_BODY
fi
[ -n "$out" ] && printf '%s\n' "$body" > "$out"
[ -n "$fmt" ] && printf '%s' "$code"
exit 0
EOF
    cat > "$CASE/bin/digibyte-cli" <<'EOF'
#!/bin/sh
n=$(cat "$NODE_COUNTER" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$NODE_COUNTER"
if [ "$n" -lt "${NODE_READY_AFTER:-1}" ]; then
    echo "error: Loading block index... DigiDollar supply verification" >&2
    exit 1
fi
echo '{"chain":"main","blocks":1000}'
exit 0
EOF
    chmod +x "$CASE/bin/systemctl" "$CASE/bin/journalctl" "$CASE/bin/psql" \
        "$CASE/bin/curl" "$CASE/bin/digibyte-cli"

    echo 0 > "$CASE/node.counter"
    echo 0 > "$CASE/curl.counter"
    export SYSTEMCTL_LOG="$CASE/systemctl.log" JOURNAL_FILE="$CASE/journal.log"
    export PSQL_LOG="$CASE/psql.log" CURL_LOG="$CASE/curl.log"
    export NODE_COUNTER="$CASE/node.counter" CURL_COUNTER="$CASE/curl.counter"
    export DB_MARKER="$CASE/db.marker" HEIGHT_FILE="$CASE/height"
    export ZMQ_ENDPOINT=tcp://127.0.0.1:28332
    export POOL_SERVICE=spiral-pool-c@dgb.service
    export NODE_SERVICE=digibyted-dgb.service
    export SP_PROD_TEST_MODE=1 SP_FEE_TEST_MODE=1 SP_ZMQ_TEST_MODE=1
}

run_apply() {
    PATH="$CASE/bin:$PATH" bash "$ROOT/deploy/production.sh" apply \
        --pool-config "$CASE/pool.yaml" --node-conf "$CASE/digibyte.conf" \
        --install-path "$CASE/install/spiral-pool-c" --binary "$BIN" \
        --backup-dir "$CASE/backups" --api-url http://127.0.0.1:18092/health \
        --no-probe --wait 5 "$@" >> "$CASE/out.log" 2>&1
}

run_apply_nourl() {
    PATH="$CASE/bin:$PATH" bash "$ROOT/deploy/production.sh" apply \
        --pool-config "$CASE/pool.yaml" --node-conf "$CASE/digibyte.conf" \
        --install-path "$CASE/install/spiral-pool-c" --binary "$BIN" \
        --backup-dir "$CASE/backups" --no-probe --wait 5 "$@" >> "$CASE/out.log" 2>&1
}

run_apply_bg() {
    PATH="$CASE/bin:$PATH" bash "$ROOT/deploy/production.sh" apply \
        --pool-config "$CASE/pool.yaml" --node-conf "$CASE/digibyte.conf" \
        --install-path "$CASE/install/spiral-pool-c" --binary "$BIN" \
        --backup-dir "$CASE/backups" --api-url http://127.0.0.1:18092/health \
        --no-probe --wait 5 "$@" >> "$CASE/out.log" 2>&1 &
    BG_PID=$!
}

wait_for_grep() { # file pattern
    i=0
    while [ "$i" -lt 150 ]; do
        if grep -q "$2" "$1" 2>/dev/null; then
            return 0
        fi
        sleep 0.1
        i=$((i + 1))
    done
    return 1
}

run_rollback() {
    PATH="$CASE/bin:$PATH" bash "$ROOT/deploy/production.sh" rollback "$1" \
        --wait 5 >> "$CASE/out.log" 2>&1
}

restart_count() {
    grep -c "restart $1" "$CASE/systemctl.log" 2>/dev/null || true
}

latest_backup() {
    ls -1d "$CASE/backups"/*/ 2>/dev/null | sort -V | tail -1
}

expect_rolled_back() { # label
    [ "$(restart_count "$POOL_SERVICE")" -ge 1 ] ||
        fail "$1: rollback did not restart the pool"
    cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" ||
        fail "$1: pool config was not restored"
    cmp -s "$CASE/digibyte.conf" "$CASE/node.orig" ||
        fail "$1: node config was not restored"
    [ "$(cat "$CASE/install/spiral-pool-c")" = "$OLD_BINARY" ] ||
        fail "$1: installed binary was not restored"
    grep -q "rolled back" "$CASE/out.log" ||
        fail "$1: no rollback message"
}

check_no_secrets() { # label
    for secret in SUPER_SECRET_POOL_PASSWORD DB_SECRET_SENTINEL NODE_SECRET; do
        if grep -q "$secret" "$CASE/out.log" "$CASE/systemctl.log" \
                "$CASE/psql.log" "$CASE/curl.log" 2>/dev/null; then
            fail "$1: secret $secret leaked to output"
        fi
    done
}

# --- happy path -----------------------------------------------------------
new_case happy
if run_apply; then
    pass "apply succeeds against the fake environment"
else
    fail "apply failed on the happy path"
fi
cmp -s "$BIN" "$CASE/install/spiral-pool-c" ||
    fail "new binary was not installed"
grep -q "block-forensics.sql" "$CASE/psql.log" ||
    fail "DB migration was not applied"
grep -q "PGPASSWORD_SET=yes" "$CASE/psql.log" ||
    fail "DB password was not passed to psql"
grep -q "env PGHOST=127.0.0.1 PGUSER=spuser PGDATABASE=spiral_test" "$CASE/psql.log" ||
    fail "DB settings were not taken from the pool config"
BK=$(latest_backup)
[ -f "$BK/binary" ] && [ -f "$BK/pool.yaml" ] && [ -f "$BK/node.conf" ] ||
    fail "backup is incomplete"
[ "$(stat -c %a "$BK")" = "700" ] || fail "backup dir is not 0700"
[ "$(stat -c %a "$BK/pool.yaml")" = "600" ] || fail "backup config is not 0600"
[ "$(stat -c %a "$BK/meta.env")" = "600" ] || fail "meta.env is not 0600"
[ "$(stat -c %a "$BK/binary")" = "700" ] || fail "backup binary is not 0700"
grep -q "restart $POOL_SERVICE" "$CASE/systemctl.log" ||
    fail "pool was not restarted"
grep -q "restart $NODE_SERVICE" "$CASE/systemctl.log" ||
    fail "node was not restarted when its config changed"
check_no_secrets happy
pass "apply installs, migrates, edits, restarts and backs up"

# --- idempotency ----------------------------------------------------------
BEFORE=$(grep -c '^restart ' "$CASE/systemctl.log" || true)
if run_apply; then :; else fail "second apply failed"; fi
AFTER=$(grep -c '^restart ' "$CASE/systemctl.log" || true)
[ "$AFTER" -eq "$BEFORE" ] ||
    fail "second apply restarted a unit"
grep -q "already up to date" "$CASE/out.log" ||
    fail "second apply did not report that it was up to date"
pass "second apply is a no-op"

# --- manual rollback ------------------------------------------------------
run_rollback "$BK"
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" ||
    fail "rollback did not restore the pool config"
cmp -s "$CASE/digibyte.conf" "$CASE/node.orig" ||
    fail "rollback did not restore the node config"
[ "$(cat "$CASE/install/spiral-pool-c")" = "$OLD_BINARY" ] ||
    fail "rollback did not restore the binary"
grep -q "restart $POOL_SERVICE" "$CASE/systemctl.log" ||
    fail "rollback did not restart the pool"
pass "rollback restores configs and binary"

# --- failure at each stage triggers the full rollback ----------------------
new_case dbfail
export FAIL_PSQL=1
if run_apply; then fail "DB failure did not fail the apply"; fi
unset FAIL_PSQL
expect_rolled_back dbfail
check_no_secrets dbfail
pass "DB migration failure rolls back"

new_case feefail
if run_apply --fee-percent 150; then fail "invalid fee did not fail"; fi
expect_rolled_back feefail
check_no_secrets feefail
pass "fee helper failure rolls back"

new_case zmqfail
if run_apply --endpoint udp://127.0.0.1:28332; then fail "invalid endpoint did not fail"; fi
expect_rolled_back zmqfail
check_no_secrets zmqfail
pass "ZMQ helper failure rolls back"

new_case noderestart
export FAIL_NODE_RESTART=1
if run_apply; then fail "node restart failure did not fail"; fi
unset FAIL_NODE_RESTART
expect_rolled_back noderestart
grep -q "restart $NODE_SERVICE" "$CASE/systemctl.log" ||
    fail "noderestart: rollback did not touch the node unit"
pass "node restart failure rolls back and recovers the node"

new_case poolrestart
export FAIL_POOL_RESTART=1
if run_apply; then fail "pool restart failure did not fail"; fi
unset FAIL_POOL_RESTART
expect_rolled_back poolrestart
pass "pool restart failure rolls back"

new_case unitinactive
export FAIL_ACTIVE_MATCH="$POOL_SERVICE"
if run_apply --wait 2; then fail "inactive unit did not fail"; fi
unset FAIL_ACTIVE_MATCH
expect_rolled_back unitinactive
pass "unit not becoming active rolls back"

new_case verifyfail
export POOL_RESTART_EMITS_SUB=0
if run_apply --wait 3; then fail "missing subscription did not fail"; fi
unset POOL_RESTART_EMITS_SUB
expect_rolled_back verifyfail
pass "ZMQ verification failure rolls back"

new_case nodewarmup
export NODE_READY_AFTER=3
if run_apply --node-rpc-timeout 60; then
    pass "node warmup is waited out, not treated as failure"
else
    fail "node warmup aborted the apply"
fi
unset NODE_READY_AFTER
grep -q "warming up" "$CASE/out.log" ||
    fail "nodewarmup: no progress message while waiting"
grep -q "node RPC is ready" "$CASE/out.log" ||
    fail "nodewarmup: node readiness was not logged"
NODE_LINE=$(grep -n "restart $NODE_SERVICE" "$CASE/systemctl.log" | head -1 | cut -d: -f1)
POOL_LINE=$(grep -n "restart $POOL_SERVICE" "$CASE/systemctl.log" | head -1 | cut -d: -f1)
[ -n "$NODE_LINE" ] && [ -n "$POOL_LINE" ] && [ "$NODE_LINE" -lt "$POOL_LINE" ] ||
    fail "nodewarmup: pool was restarted before the node was ready"

new_case apiwarmup
export CURL_FAIL_TIMES=2
if run_apply --api-timeout 30; then
    pass "API warmup is retried, not treated as failure"
else
    fail "API warmup aborted the apply"
fi
unset CURL_FAIL_TIMES
grep -q "not ready yet" "$CASE/out.log" ||
    fail "apiwarmup: no progress message while waiting"

new_case nodetimeout
export NODE_READY_AFTER=999
if run_apply --node-rpc-timeout 3; then fail "node warmup timeout did not fail"; fi
unset NODE_READY_AFTER
expect_rolled_back nodetimeout
pass "node RPC timeout rolls back"

new_case apifail
export CURL_FAIL_TIMES=999
if run_apply --api-timeout 3; then fail "API failure did not fail"; fi
unset CURL_FAIL_TIMES
expect_rolled_back apifail
pass "API verification failure rolls back"

# --- derived API URL (no --api-url) ---------------------------------------
new_case derived
if run_apply_nourl; then :; else fail "derived API URL apply failed"; fi
grep -q 'http://127.0.0.1:18092/health' "$CASE/curl.log" ||
    fail "derived API URL was not used"
pass "API URL is derived from the config"

# --- IPv6 api_bind_address is bracketed ------------------------------------
new_case ipv6
sed -i 's/api_bind_address: 127.0.0.1/api_bind_address: "::1"/' "$CASE/pool.yaml"
if run_apply_nourl; then :; else fail "IPv6 bind apply failed"; fi
grep -q 'http://\[::1\]:18092/health' "$CASE/curl.log" ||
    fail "IPv6 API URL was not bracketed"
pass "IPv6 API bind address produces a valid URL"

# --- a degraded sibling pool does not fail the deployment ------------------
new_case sibling
export CURL_FAIL_TIMES=1
export CURL_FAIL_BODY='{"status":"degraded","reasons":["rpc_down:sibling_pool"]}'
if run_apply_nourl; then
    pass "503 caused by a sibling pool is accepted"
else
    fail "503 caused by a sibling pool rolled back a healthy deployment"
fi
unset CURL_FAIL_TIMES CURL_FAIL_BODY
grep -q "degraded for other pools only" "$CASE/out.log" ||
    fail "sibling degradation was not reported"

# --- install_atomic failure is a real failure (P2) -------------------------
new_case installfail
chmod 500 "$CASE/install"
if run_apply; then fail "unwritable install dir did not fail"; fi
chmod 700 "$CASE/install"
expect_rolled_back installfail
pass "binary install failure triggers the rollback"

# --- concurrent applies are serialised (P5) ------------------------------
new_case lock
flock -x "$CASE/backups/.lock" -c "touch '$CASE/locked'; sleep 3" &
LOCK_PID=$!
i=0
while [ ! -e "$CASE/locked" ] && [ "$i" -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
if run_apply; then fail "concurrent apply was not rejected"; fi
grep -q "another deployment is running" "$CASE/out.log" ||
    fail "concurrent apply did not report the lock"
wait "$LOCK_PID" || true
pass "concurrent applies are rejected by the lock"

# --- SIGTERM during warmup rolls back (P1) --------------------------------
new_case sigterm
export NODE_READY_AFTER=999
run_apply_bg --node-rpc-timeout 5
if ! wait_for_grep "$CASE/out.log" "warming up"; then
    fail "signal test never reached the node warmup"
fi
kill -TERM "$BG_PID" 2>/dev/null || true
if wait "$BG_PID"; then
    fail "SIGTERM did not abort the apply"
fi
grep -q "interrupted by SIGTERM" "$CASE/out.log" ||
    fail "SIGTERM was not reported"
expect_rolled_back sigterm
[ ! -e "$CASE/backups/.pending" ] ||
    fail "SIGTERM rollback left the pending marker"
unset NODE_READY_AFTER
pass "SIGTERM during warmup rolls back"

# --- SIGKILL leaves a marker, the next apply restarts ---------------------
new_case sigkill
export NODE_READY_AFTER=999
run_apply_bg --node-rpc-timeout 60
if ! wait_for_grep "$CASE/out.log" "warming up"; then
    fail "SIGKILL test never reached the node warmup"
fi
kill -KILL "$BG_PID" 2>/dev/null || true
wait "$BG_PID" 2>/dev/null || true
[ -e "$CASE/backups/.pending" ] ||
    fail "SIGKILL did not leave a pending restart marker"
# A killed parent can leave a short-lived child (sleep/RPC) holding the
# inherited lock fd; wait for it to drain like an operator would.
i=0
while [ "$i" -lt 100 ]; do
    if flock -n "$CASE/backups/.lock" true 2>/dev/null; then
        break
    fi
    sleep 0.1
    i=$((i + 1))
done
export NODE_READY_AFTER=1
BEFORE=$(grep -c "restart $POOL_SERVICE" "$CASE/systemctl.log" || true)
run_apply
AFTER=$(grep -c "restart $POOL_SERVICE" "$CASE/systemctl.log" || true)
[ "$AFTER" -gt "$BEFORE" ] ||
    fail "re-apply after SIGKILL did not restart the pool"
grep -q "pending restart" "$CASE/out.log" ||
    fail "re-apply did not report the pending restart"
grep -q "already up to date" "$CASE/out.log" &&
    fail "re-apply after SIGKILL claimed it was up to date"
unset NODE_READY_AFTER
pass "SIGKILL leaves a pending marker and the next apply restarts"

# --- rollback when no binary existed before -------------------------------
new_case nobinary
rm -f "$CASE/install/spiral-pool-c"
run_apply
BK=$(latest_backup)
run_rollback "$BK"
[ ! -e "$CASE/install/spiral-pool-c" ] ||
    fail "newly installed binary was not removed by rollback"
pass "rollback removes a binary that did not exist before"

# --- rollback keeps the pending marker while the pool is down (Q1) -------
new_case q1
export FAIL_POOL_RESTART=1
if run_apply; then fail "pool restart failure did not fail"; fi
unset FAIL_POOL_RESTART
[ -e "$CASE/backups/.pending" ] ||
    fail "q1: no pending marker after the failed apply"
BK=$(latest_backup)
export FAIL_ACTIVE_MATCH="$POOL_SERVICE"
run_rollback "$BK"
unset FAIL_ACTIVE_MATCH
[ -e "$CASE/backups/.pending" ] ||
    fail "q1: rollback cleared the marker while the pool was down"
grep -q "keeping the pending-restart marker" "$CASE/out.log" ||
    fail "q1: no warning about keeping the marker"
pass "rollback keeps the pending marker when the pool is down"

# --- health parser fails closed for an unknown pool id (Q4) --------------
printf '{"status":"degraded","reasons":["rpc_down:dgb_test"]}' > "$TMP/health.json"
if python3 "$ROOT/deploy/health_check.py" "$TMP/health.json" "" >/dev/null; then
    fail "q4: empty pool id was accepted"
fi
if python3 "$ROOT/deploy/health_check.py" "$TMP/health.json" "dgb_test" >/dev/null; then
    fail "q4: this pool's reason was accepted"
fi
if ! python3 "$ROOT/deploy/health_check.py" "$TMP/health.json" "other_pool" >/dev/null; then
    fail "q4: sibling-only reason was rejected"
fi
printf '{"status":"degraded","reasons":["db_down"]}' > "$TMP/health.json"
if python3 "$ROOT/deploy/health_check.py" "$TMP/health.json" "other_pool" >/dev/null; then
    fail "q4: db_down was accepted"
fi
printf '{"status":"ok"}' > "$TMP/health.json"
if python3 "$ROOT/deploy/health_check.py" "$TMP/health.json" "other_pool" >/dev/null; then
    fail "q4: a body without reasons was accepted"
fi
pass "health parser fails closed for empty/unknown pool ids"

if [ "$FAILS" -ne 0 ]; then
    echo "production tests: $FAILS failure(s)"
    exit 1
fi
echo "production tests: all passed"
