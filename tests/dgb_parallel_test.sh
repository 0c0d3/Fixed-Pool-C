#!/usr/bin/env bash
# Start the C pool in PARALLEL with the production Go pool for DGB.
#
#   sudo bash tests/dgb_parallel_test.sh
#   sudo bash tests/dgb_parallel_stop.sh
#
# Read-only on /opt/spiralpool-test/config-prod.yaml. It never signals,
# restarts or reconfigures the Go pool, and the generated C config has the
# database DISABLED, so nothing is written to the production tables.

set -u

COIN=DGB
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(cd "$SCRIPT_DIR/.." && pwd)

CONFIG=${SP_DGB_CONFIG:-/opt/spiralpool-test/config-prod.yaml}
BIN=${SP_DGB_BIN:-$PROJECT_DIR/build/spiral-pool}
STRATUM_PORT=${SP_DGB_STRATUM_PORT:-4335}
TLS_PORT=${SP_DGB_TLS_PORT:-4345}
V2_PORT=${SP_DGB_V2_PORT:-6435}
API_PORT=${SP_DGB_API_PORT:-48095}
TLS_CERT=${SP_DGB_TLS_CERT:-/etc/ssl/spiral-stratum.crt}
TLS_KEY=${SP_DGB_TLS_KEY:-/etc/ssl/spiral-stratum.key}
LOG=${SP_DGB_LOG:-/var/log/spiral-c-dgb.log}
PUBKEY_TOOL=${SP_DGB_PUBKEY_TOOL:-$PROJECT_DIR/build/sv2_pubkey}
STATE=${SP_DGB_STATE:-/tmp/spiral-c-dgb.state}
PROD_PORTS=${SP_DGB_PROD_PORTS:-"3335 6335 3445"}
MINER_DIFF=${SP_DGB_MINER_DIFF:-100000}
SKIP_PROD=${SP_DGB_SKIP_PROD_CHECK:-0}

if [ "$(id -u)" -ne 0 ] && [ "${SP_DGB_ALLOW_NONROOT:-0}" != "1" ]; then
    echo "ERROR: this script must run as root (sudo): it reads the root-only config"
    echo "       and writes the pool log. (SP_DGB_ALLOW_NONROOT=1 is for local mock tests.)"
    exit 2
fi
if [ ! -r "$CONFIG" ]; then
    echo "ERROR: cannot read '$CONFIG' (root only; use sudo)"
    exit 2
fi
if [ ! -x "$BIN" ]; then
    echo "ERROR: '$BIN' not found; run make first"
    exit 2
fi
if [ "${SP_DGB_TLS_PORT:-0}" != "0" ] && { [ ! -r "$TLS_CERT" ] || [ ! -r "$TLS_KEY" ]; }; then
    echo "ERROR: TLS cert/key not readable: $TLS_CERT / $TLS_KEY"
    exit 2
fi
if [ -f "$STATE" ]; then
    # shellcheck disable=SC1090
    . "$STATE" 2>/dev/null || true
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        echo "ERROR: already running (pid $PID). Stop it first:"
        echo "       sudo bash tests/dgb_parallel_stop.sh"
        exit 1
    fi
    rm -f "$STATE"
fi

port_free() {
    python3 - "$1" <<'PY'
import socket, sys
s = socket.socket()
try:
    s.bind(("0.0.0.0", int(sys.argv[1])))
except OSError:
    sys.exit(1)
finally:
    s.close()
sys.exit(0)
PY
}

for p in "$STRATUM_PORT" "$TLS_PORT" "$V2_PORT" "$API_PORT"; do
    if ! port_free "$p"; then
        echo "ERROR: port $p is already in use (is the Go pool or another test running?)"
        exit 1
    fi
done

snapshot_prod() {
    local out=$1
    if [ "$SKIP_PROD" = "1" ]; then
        echo "skipped" > "$out"
        return
    fi
    {
        echo "# ss -ltnp for production ports: $PROD_PORTS"
        ss -ltnp 2>/dev/null | grep -E ":( $(echo "$PROD_PORTS" | tr ' ' '|') )\\b" \
            | sed -E 's/^[[:space:]]+//' | sort
    } > "$out" 2>/dev/null || true
}

umask 077
WORKDIR=$(mktemp -d /tmp/spiral-c-dgb-XXXXXX) || exit 1
POOL_PID=""
FINISHED=0

redact() {
    python3 -c '
import sys
try:
    secrets=[l.rstrip("\n") for l in open(sys.argv[1], encoding="utf-8", errors="replace") if l.strip()]
except OSError:
    secrets=[]
d=sys.stdin.read()
for s in secrets: d=d.replace(s,"<redacted>")
sys.stdout.write(d)
' "$WORKDIR/redact.txt"
}

cleanup_on_fail() {
    if [ "$FINISHED" -eq 1 ]; then
        return
    fi
    if [ -n "$POOL_PID" ] && kill -0 "$POOL_PID" 2>/dev/null; then
        kill -TERM "$POOL_PID" 2>/dev/null || true
        wait "$POOL_PID" 2>/dev/null || true
    fi
    rm -rf "$WORKDIR"
}
trap cleanup_on_fail EXIT

snapshot_prod "$WORKDIR/prod-before.txt"

if ! python3 "$SCRIPT_DIR/real_node_config.py" \
        --config "$CONFIG" --coin "$COIN" \
        --stratum-port "$STRATUM_PORT" --tls-port "$TLS_PORT" \
        --v2-port "$V2_PORT" --v2-key-dir "$WORKDIR/sv2-keys" \
        --tls-cert "$TLS_CERT" --tls-key "$TLS_KEY" \
        --api-port "$API_PORT" --dashboard-dir "$PROJECT_DIR/dashboard" \
        --log-level info \
        --out "$WORKDIR/pool.yaml" --env-out "$WORKDIR/prepare.env" \
        > "$WORKDIR/prepare.log" 2>&1; then
    cat "$WORKDIR/prepare.log" | head -10
    echo "ERROR: could not prepare the temporary config"
    exit 1
fi
cat "$WORKDIR/prepare.log"
# shellcheck disable=SC1091
. "$WORKDIR/prepare.env"   # COIN/POOL_ID/NODE/HEIGHT (non-secret)

{
    sed -n 's/^    address: "\(.*\)"$/\1/p' "$WORKDIR/pool.yaml"
    sed -n '/nodes:/,$ s/^ *user: "\(.*\)"$/\1/p' "$WORKDIR/pool.yaml"
    sed -n '/nodes:/,$ s/^ *password: "\(.*\)"$/\1/p' "$WORKDIR/pool.yaml"
} > "$WORKDIR/redact.txt"
chmod 600 "$WORKDIR/redact.txt"

mkdir -p "$(dirname "$LOG")" 2>/dev/null || true
touch "$LOG" || { echo "ERROR: cannot write log '$LOG'"; exit 1; }
chmod 600 "$LOG"

nohup "$BIN" -config "$WORKDIR/pool.yaml" >> "$LOG" 2>&1 &
POOL_PID=$!
echo "$POOL_PID" > "$WORKDIR/pid"

wait_port() {
    python3 - "$1" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
for _ in range(200):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=0.2)
        s.close()
        sys.exit(0)
    except OSError:
        time.sleep(0.1)
sys.exit(1)
PY
}

OK=1
if ! wait_port "$STRATUM_PORT"; then
    echo "ERROR: stratum port $STRATUM_PORT did not listen"
    OK=0
fi
if [ "$TLS_PORT" != "0" ] && ! wait_port "$TLS_PORT"; then
    echo "ERROR: TLS port $TLS_PORT did not listen"
    OK=0
fi
if [ "$V2_PORT" != "0" ] && ! wait_port "$V2_PORT"; then
    echo "ERROR: Stratum V2 port $V2_PORT did not listen"
    OK=0
fi
if [ "$OK" -ne 0 ] && ! kill -0 "$POOL_PID" 2>/dev/null; then
    echo "ERROR: C pool exited during startup"
    OK=0
fi
if [ "$OK" -eq 0 ]; then
    echo "--- C pool log (last lines) ---"
    tail -20 "$LOG" | redact
    exit 1
fi

snapshot_prod "$WORKDIR/prod-after.txt"
if [ "$SKIP_PROD" != "1" ] && ! diff -q "$WORKDIR/prod-before.txt" \
        "$WORKDIR/prod-after.txt" >/dev/null 2>&1; then
    echo "ERROR: production pool listeners changed while starting the C pool!"
    diff -u "$WORKDIR/prod-before.txt" "$WORKDIR/prod-after.txt" || true
    echo "Aborting and stopping the C pool. The Go pool was NOT touched by this script."
    exit 1
fi

{
    printf 'WORKDIR=%q\n' "$WORKDIR"
    printf 'PID=%q\n' "$POOL_PID"
    printf 'BIN=%q\n' "$BIN"
    printf 'LOG=%q\n' "$LOG"
    printf 'POOL_CONFIG=%q\n' "$WORKDIR/pool.yaml"
    printf 'STRATUM_PORT=%q\n' "$STRATUM_PORT"
    printf 'TLS_PORT=%q\n' "$TLS_PORT"
    printf 'V2_PORT=%q\n' "$V2_PORT"
    printf 'API_PORT=%q\n' "$API_PORT"
    printf 'POOL_ID=%q\n' "${POOL_ID:-}"
    printf 'PROD_PORTS=%q\n' "$PROD_PORTS"
} > "$STATE"
chmod 600 "$STATE"

LAN_IP=$(hostname -I 2>/dev/null | awk '{print $1}')
[ -n "$LAN_IP" ] || LAN_IP=127.0.0.1
WALLET=$(sed -n 's/^    address: "\(.*\)"$/\1/p' "$WORKDIR/pool.yaml")

# Derive the x-only authority pubkey for the published V2 URL form. Only the
# public half is printed; authority.key itself never is.
AUTHORITY_KEY_FILE="$WORKDIR/sv2-keys/authority.key"
V2_AUTHORITY=""
if [ -x "$PUBKEY_TOOL" ] && [ -r "$AUTHORITY_KEY_FILE" ]; then
    V2_AUTHORITY=$("$PUBKEY_TOOL" "$AUTHORITY_KEY_FILE" 2>/dev/null || true)
fi
if [ -n "$V2_AUTHORITY" ]; then
    V2_PUBKEY_HINT="Authority pubkey derivada de $AUTHORITY_KEY_FILE (la clave privada no se imprime)."
else
    V2_AUTHORITY="<authority-pubkey-hex>"
    V2_PUBKEY_HINT="No se pudo derivar la pubkey. Obtenéla con: $PUBKEY_TOOL $AUTHORITY_KEY_FILE"
fi

FINISHED=1
trap - EXIT

cat <<EOF

==================================================================
 DGB parallel test RUNNING (C pool pid $POOL_PID)
==================================================================
 Miner (Stratum V1 TCP):  stratum+tcp://$LAN_IP:$STRATUM_PORT
 Miner (Stratum V1 TLS):  stratum+ssl://$LAN_IP:$TLS_PORT
 Miner (Stratum V2):      stratum2+tcp://$LAN_IP:$V2_PORT/$V2_AUTHORITY
 User:                   $WALLET.worker
 Password:               x;d=$MINER_DIFF

 $V2_PUBKEY_HINT

 TLS: este listener C usa $TLS_CERT, que suele ser AUTOFIRMADO; muchos mineros
 lo rechazan al verificar el certificado. Para pruebas locales usá V1
 $STRATUM_PORT o V2 $V2_PORT; TLS solo si el minero ignora la verificación.
 El TLS confiable es el de producción (stunnel + Let's Encrypt).

 Los tres listeners (V1 $STRATUM_PORT, TLS $TLS_PORT, V2 $V2_PORT) corren en
 este proceso C; el puerto 6335 de producción no se toca.

 Production Go pool ports ($PROD_PORTS) were snapshotted and are untouched:
 $(sed -n '2,4p' "$WORKDIR/prod-before.txt" | sed 's/^/   /')
 Database is DISABLED in the C config: no writes to production tables.

 C pool log (mode 600):   $LOG
 Stop and clean up:      sudo bash tests/dgb_parallel_stop.sh
==================================================================
EOF
