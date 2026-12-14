#!/usr/bin/env bash
# Validate the C pool against ONE real coin node.
#
#   sudo bash tests/real_node_test.sh DGB
#
# Must run as root: the Spiral production config (read-only) is root-only.
# It never touches the production pool, its services, tables or database.
# Credentials are never printed; temp files are 0600/0700 and removed.

set -u

COIN=${1:-}
if [ -z "$COIN" ]; then
    echo "usage: $0 <DGB|BTC|BCH|XEC>"
    exit 2
fi
COIN=$(printf '%s' "$COIN" | tr '[:lower:]' '[:upper:]')
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(cd "$SCRIPT_DIR/.." && pwd)

PROD_CONFIG=${SP_REAL_CONFIG:-/opt/spiralpool-test/config-prod.yaml}
BIN=${SP_REAL_BIN:-$PROJECT_DIR/build/spiral-pool}
DASH=${SP_REAL_DASHBOARD_DIR:-$PROJECT_DIR/dashboard}
CLIENT_TIMEOUT=${SP_REAL_CLIENT_TIMEOUT:-300}

if [ "$(id -u)" -ne 0 ] && [ "${SP_REAL_ALLOW_NONROOT:-0}" != "1" ]; then
    echo "ERROR: this harness must run as root (sudo) to read $PROD_CONFIG"
    echo "       (SP_REAL_ALLOW_NONROOT=1 exists only for local mock testing)"
    exit 2
fi
if [ ! -r "$PROD_CONFIG" ]; then
    echo "ERROR: cannot read production config '$PROD_CONFIG' (root only; use sudo)"
    exit 2
fi
if [ ! -x "$BIN" ]; then
    echo "ERROR: pool binary '$BIN' not found; run make first"
    exit 2
fi

case "$COIN" in
    DGB) PREF_STRATUM=4335; PREF_API=48091 ;;
    BTC) PREF_STRATUM=4334; PREF_API=48092 ;;
    BCH) PREF_STRATUM=4333; PREF_API=48093 ;;
    XEC) PREF_STRATUM=4336; PREF_API=48094 ;;
    *) echo "ERROR: unknown coin '$COIN' (expected DGB, BTC, BCH or XEC)"; exit 2 ;;
esac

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
STRATUM_PORT=${SP_REAL_STRATUM_PORT:-$(pick_port "$PREF_STRATUM")}
API_PORT=${SP_REAL_API_PORT:-$(pick_port "$PREF_API")}
if [ "$STRATUM_PORT" != "$PREF_STRATUM" ]; then
    echo "note: preferred stratum port $PREF_STRATUM busy, using $STRATUM_PORT"
fi

umask 077
WORKDIR=$(mktemp -d "/tmp/spiral-real-${COIN}-XXXXXX") || exit 1
POOL_PID=""
SECRETS_FILE="$WORKDIR/redact.txt"

redact() {
    python3 -c '
import sys
try:
    secrets = [l.rstrip("\n") for l in open(sys.argv[1], encoding="utf-8", errors="replace")
               if l.strip()]
except OSError:
    secrets = []
data = sys.stdin.read()
for s in secrets:
    data = data.replace(s, "<redacted>")
sys.stdout.write(data)
' "$SECRETS_FILE"
}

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

cleanup() {
    stop_pool
    if [ "${SP_REAL_KEEP:-0}" = "1" ]; then
        echo "kept workdir: $WORKDIR"
    else
        rm -rf "$WORKDIR"
    fi
}
trap cleanup EXIT INT TERM

echo "=== $COIN ==="
echo "workdir=$WORKDIR stratum_port=$STRATUM_PORT api_port=$API_PORT"

if ! python3 "$SCRIPT_DIR/real_node_config.py" \
        --config "$PROD_CONFIG" --coin "$COIN" \
        --stratum-port "$STRATUM_PORT" --api-port "$API_PORT" \
        --dashboard-dir "$DASH" \
        --out "$WORKDIR/pool.yaml" --env-out "$WORKDIR/prepare.env" \
        > "$WORKDIR/prepare.log" 2>&1; then
    cat "$WORKDIR/prepare.log" 2>/dev/null | redact | head -10
    RESULT="RESULT coin=$COIN status=FAIL reason=prepare_failed"
    echo "$RESULT"
    [ -n "${SP_REAL_SUMMARY_FILE:-}" ] && echo "$RESULT" >> "$SP_REAL_SUMMARY_FILE"
    exit 1
fi
cat "$WORKDIR/prepare.log"
# shellcheck disable=SC1091
. "$WORKDIR/prepare.env"

# Secrets used only for redaction; never printed.
{
    sed -n 's/^    address: "\(.*\)"$/\1/p' "$WORKDIR/pool.yaml"
    sed -n '/nodes:/,$ s/^ *user: "\(.*\)"$/\1/p' "$WORKDIR/pool.yaml"
    sed -n '/nodes:/,$ s/^ *password: "\(.*\)"$/\1/p' "$WORKDIR/pool.yaml"
} > "$SECRETS_FILE"
chmod 600 "$SECRETS_FILE" 2>/dev/null || true

"$BIN" -config "$WORKDIR/pool.yaml" > "$WORKDIR/pool.log" 2>&1 &
POOL_PID=$!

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

if ! wait_port "$STRATUM_PORT" || ! kill -0 "$POOL_PID" 2>/dev/null; then
    echo "--- pool log ---"
    grep -E "error|warn|listening|template|RPC" "$WORKDIR/pool.log" 2>/dev/null | head -10 | redact
    RESULT="RESULT coin=$COIN status=FAIL reason=pool_did_not_listen"
    echo "$RESULT"
    [ -n "${SP_REAL_SUMMARY_FILE:-}" ] && echo "$RESULT" >> "$SP_REAL_SUMMARY_FILE"
    exit 1
fi

if [ -z "${SP_MINER_PASSWORD:-}" ]; then
    SP_MINER_PASSWORD='x;d=0.001'
fi
export SP_MINER_PASSWORD

timeout "$CLIENT_TIMEOUT" python3 "$SCRIPT_DIR/real_node_client.py" \
    --host 127.0.0.1 --port "$STRATUM_PORT" \
    --pool-config "$WORKDIR/pool.yaml" --pool-id "$POOL_ID" \
    --api-port "$API_PORT" > "$WORKDIR/client.log" 2>&1
CLIENT_RC=$?

stop_pool

grep '^client:' "$WORKDIR/client.log" 2>/dev/null | redact
if [ "$CLIENT_RC" -ne 0 ]; then
    grep -v '^client:' "$WORKDIR/client.log" 2>/dev/null | head -5 | redact
fi
echo "--- pool log (key lines) ---"
grep -E "stratum listening|share accepted|block submit|template|RPC|error|warn" \
    "$WORKDIR/pool.log" 2>/dev/null | head -20 | redact

if [ "$CLIENT_RC" -eq 0 ]; then
    RESULT="RESULT coin=$COIN status=PASS reason=share_accepted_height_verified"
else
    REASON=$(grep -m1 'client: FAIL' "$WORKDIR/client.log" 2>/dev/null | sed 's/^client: FAIL //')
    [ -n "$REASON" ] || REASON="client_exit_$CLIENT_RC"
    RESULT="RESULT coin=$COIN status=FAIL reason=$(printf '%s' "$REASON" | tr ' ' '_' | tr -cd 'A-Za-z0-9_.:=-')"
fi
echo "$RESULT"
[ -n "${SP_REAL_SUMMARY_FILE:-}" ] && echo "$RESULT" >> "$SP_REAL_SUMMARY_FILE"

[ "$CLIENT_RC" -eq 0 ]
