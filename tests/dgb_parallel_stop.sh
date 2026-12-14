#!/usr/bin/env bash
# Stop and clean up the parallel DGB C pool started by dgb_parallel_test.sh.
#
#   sudo bash tests/dgb_parallel_stop.sh
#
# Only signals the PID recorded by the start script (verified against the C
# binary path); the production Go pool is never touched.

set -u

STATE=${SP_DGB_STATE:-/tmp/spiral-c-dgb.state}
KEEP_LOG=${SP_DGB_KEEP_LOG:-0}

if [ "$(id -u)" -ne 0 ] && [ "${SP_DGB_ALLOW_NONROOT:-0}" != "1" ]; then
    echo "ERROR: run with sudo"
    exit 2
fi
if [ ! -f "$STATE" ]; then
    echo "not running: no state file ($STATE)"
    exit 0
fi

# shellcheck disable=SC1090
. "$STATE"
WORKDIR=${WORKDIR:-}
PID=${PID:-}
BIN=${BIN:-}
LOG=${LOG:-}
POOL_CONFIG=${POOL_CONFIG:-}
PROD_PORTS=${PROD_PORTS:-}
STRATUM_PORT=${STRATUM_PORT:-4335}
TLS_PORT=${TLS_PORT:-4345}
V2_PORT=${V2_PORT:-6435}

if [ -z "$PID" ]; then
    echo "ERROR: invalid state file"
    exit 1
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

if kill -0 "$PID" 2>/dev/null; then
    CMD=$(tr '\0' ' ' < "/proc/$PID/cmdline" 2>/dev/null || true)
    case "$CMD" in
        *"$BIN"*) ;;
        *)
            echo "REFUSING to signal pid $PID: command line does not match $BIN"
            echo "cmdline: $(printf '%s' "$CMD" | cut -c1-120)"
            exit 1
            ;;
    esac
    echo "stopping C pool pid $PID ..."
    kill -TERM "$PID" 2>/dev/null || true
    for _ in $(seq 1 200); do
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.1
    done
    if kill -0 "$PID" 2>/dev/null; then
        echo "pid $PID did not exit, sending SIGKILL"
        kill -KILL "$PID" 2>/dev/null || true
    fi
else
    echo "pid $PID is not running (stale state)"
fi

for p in "$STRATUM_PORT" "$TLS_PORT" "$V2_PORT"; do
    if ! port_free "$p" 2>/dev/null; then
        echo "WARN: port $p still busy after stop"
    fi
done

if [ -n "$WORKDIR" ] && [ -f "$WORKDIR/prod-before.txt" ] && \
   ! grep -q '^skipped' "$WORKDIR/prod-before.txt"; then
    {
        echo "# ss -ltnp for production ports: $PROD_PORTS"
        ss -ltnp 2>/dev/null | grep -E ":($(echo "$PROD_PORTS" | tr ' ' '|'))( |$)" \
            | sed -E 's/^[[:space:]]+//' | sort
    } > "$WORKDIR/prod-stop.txt" 2>/dev/null || true
    if ! diff -q "$WORKDIR/prod-before.txt" "$WORKDIR/prod-stop.txt" >/dev/null 2>&1; then
        echo "ERROR: production pool listeners differ from the pre-test snapshot!"
        diff -u "$WORKDIR/prod-before.txt" "$WORKDIR/prod-stop.txt" || true
        echo "The C script never signals the Go pool; investigate the production pool."
    else
        echo "production Go pool listeners unchanged ($PROD_PORTS)"
    fi
elif [ -n "$WORKDIR" ]; then
    echo "production snapshot: skipped (local/mock mode)"
fi

if [ -n "$LOG" ] && [ -f "$LOG" ]; then
    COUNT=$(grep -c "share accepted" "$LOG" 2>/dev/null || true)
    echo "shares accepted by the C pool: ${COUNT:-0}"
    if [ -n "$POOL_CONFIG" ] && [ -f "$POOL_CONFIG" ]; then
        SECRETS="$WORKDIR/redact-stop.txt"
        {
            sed -n 's/^    address: "\(.*\)"$/\1/p' "$POOL_CONFIG" 2>/dev/null
            sed -n '/nodes:/,$ s/^ *user: "\(.*\)"$/\1/p' "$POOL_CONFIG" 2>/dev/null
            sed -n '/nodes:/,$ s/^ *password: "\(.*\)"$/\1/p' "$POOL_CONFIG" 2>/dev/null
        } > "$SECRETS" 2>/dev/null || true
        grep "share accepted" "$LOG" 2>/dev/null | tail -5 | \
            python3 -c '
import sys
try:
    secrets=[l.rstrip("\n") for l in open(sys.argv[1], encoding="utf-8", errors="replace") if l.strip()]
except OSError:
    secrets=[]
d=sys.stdin.read()
for s in secrets: d=d.replace(s,"<redacted>")
sys.stdout.write(d)
' "$SECRETS"
    fi
fi

if [ -n "$WORKDIR" ]; then
    rm -rf "$WORKDIR"
fi
rm -f "$STATE"

if [ -n "$LOG" ] && [ -f "$LOG" ]; then
    if [ "$KEEP_LOG" = "1" ]; then
        chmod 600 "$LOG" 2>/dev/null || true
        echo "log kept (mode 600): $LOG"
    else
        rm -f "$LOG"
        echo "log removed (SP_DGB_KEEP_LOG=1 to keep it)"
    fi
fi
echo "cleanup done"
